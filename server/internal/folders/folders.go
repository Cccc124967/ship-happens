// Package folders stores the private directory tree; file bytes are still
// addressed by their existing storage IDs.
package folders

import (
	"context"
	"database/sql"
	"encoding/base64"
	"errors"
	"fmt"
	"slices"
	"strings"
	"time"
	"unicode"

	"transit/internal/storage"
	"transit/internal/store"
)

const (
	Root     = "root"
	maxDepth = 64
	maxBatch = 100
)

var (
	ErrNotFound = errors.New("folder not found")
	ErrInput    = errors.New("invalid folder input")
)

type Folder struct {
	ID        string `json:"id"`
	Name      string `json:"name"`
	ParentID  string `json:"parent_id,omitempty"`
	CreatedAt int64  `json:"created_at"`
}

type Page struct {
	Items       []Folder `json:"items"`
	Breadcrumbs []Folder `json:"breadcrumbs"`
	NextCursor  *string  `json:"next_cursor"`
}

type Service struct {
	db *store.Store
}

func New(db *store.Store) *Service { return &Service{db: db} }

type rowQuerier interface {
	QueryRowContext(context.Context, string, ...any) *sql.Row
}

const folderColumns = "id, name, coalesce(parent_id, ''), created_at"

func scan(row interface{ Scan(...any) error }) (Folder, error) {
	var f Folder
	err := row.Scan(&f.ID, &f.Name, &f.ParentID, &f.CreatedAt)
	return f, err
}

func get(ctx context.Context, q rowQuerier, ownerID int64, id string) (Folder, error) {
	if !storage.ValidID(id) {
		return Folder{}, fmt.Errorf("%w: invalid folder ID", ErrInput)
	}
	f, err := scan(q.QueryRowContext(ctx, "SELECT "+folderColumns+" FROM folders WHERE owner_id=? AND id=?", ownerID, id))
	if errors.Is(err, sql.ErrNoRows) {
		return Folder{}, ErrNotFound
	}
	return f, err
}

// Require validates the destination before creating a resumable upload, or
// verifies the scope of a private file listing.
func Require(ctx context.Context, q rowQuerier, ownerID int64, id string) error {
	if id == "" || id == Root {
		return nil
	}
	_, err := get(ctx, q, ownerID, id)
	return err
}

func crumbs(ctx context.Context, q rowQuerier, ownerID int64, id string) ([]Folder, error) {
	chain := []Folder{}
	for id != "" && id != Root {
		if len(chain) == maxDepth {
			return nil, fmt.Errorf("%w: directory nesting exceeds %d levels", ErrInput, maxDepth)
		}
		f, err := get(ctx, q, ownerID, id)
		if err != nil {
			return nil, err
		}
		chain = append(chain, f)
		id = f.ParentID
	}
	slices.Reverse(chain)
	return chain, nil
}

// List returns one level of the owner's tree and the path to that level.
func (s *Service) List(ctx context.Context, ownerID int64, parent, cursor string, limit int) (Page, error) {
	if parent == Root {
		parent = ""
	}
	if limit < 1 || limit > 100 {
		return Page{}, fmt.Errorf("%w: limit must be between 1 and 100", ErrInput)
	}
	path, err := crumbs(ctx, s.db.Reader(), ownerID, parent)
	if err != nil {
		return Page{}, err
	}
	after := ""
	if cursor != "" {
		payload, err := base64.RawURLEncoding.DecodeString(cursor)
		scope, name, ok := strings.Cut(string(payload), "\x00")
		if err != nil || !ok || scope != parent || !validName(name) {
			return Page{}, fmt.Errorf("%w: invalid folder cursor", ErrInput)
		}
		after = name
	}
	rows, err := s.db.Reader().QueryContext(ctx, "SELECT "+folderColumns+
		" FROM folders WHERE owner_id=? AND coalesce(parent_id, '')=? AND name>? ORDER BY name LIMIT ?",
		ownerID, parent, after, limit+1)
	if err != nil {
		return Page{}, err
	}
	defer rows.Close()
	page := Page{Items: make([]Folder, 0, limit), Breadcrumbs: path}
	for rows.Next() {
		f, err := scan(rows)
		if err != nil {
			return Page{}, err
		}
		page.Items = append(page.Items, f)
	}
	if err := rows.Err(); err != nil {
		return Page{}, err
	}
	if len(page.Items) > limit {
		value := base64.RawURLEncoding.EncodeToString([]byte(parent + "\x00" + page.Items[limit-1].Name))
		page.Items = page.Items[:limit]
		page.NextCursor = &value
	}
	return page, nil
}

// CreatePaths ensures all requested paths in one transaction. Paths with the
// same parent and name reuse the same directory, so retrying is idempotent.
// The returned leaves are in the same order as the submitted paths.
func (s *Service) CreatePaths(ctx context.Context, ownerID int64, parent string, paths [][]string) ([]Folder, error) {
	if parent == Root {
		parent = ""
	}
	if len(paths) == 0 || len(paths) > maxBatch {
		return nil, fmt.Errorf("%w: supply 1 to %d paths", ErrInput, maxBatch)
	}
	for _, path := range paths {
		if len(path) == 0 || len(path) > maxDepth {
			return nil, fmt.Errorf("%w: paths must have 1 to %d components", ErrInput, maxDepth)
		}
		for _, name := range path {
			if !validName(name) {
				return nil, fmt.Errorf("%w: invalid folder name", ErrInput)
			}
		}
	}

	items := make([]Folder, 0, len(paths))
	err := s.db.Write(ctx, func(tx *sql.Tx) error {
		ancestors, err := crumbs(ctx, tx, ownerID, parent)
		if err != nil {
			return err
		}
		known := make(map[string]Folder)
		now := time.Now().Unix()
		for _, path := range paths {
			if len(ancestors)+len(path) > maxDepth {
				return fmt.Errorf("%w: directory nesting exceeds %d levels", ErrInput, maxDepth)
			}
			current := Folder{ID: parent}
			for _, name := range path {
				key := current.ID + "\x00" + name
				if found, ok := known[key]; ok {
					current = found
					continue
				}
				f, err := ensure(ctx, tx, ownerID, current.ID, name, now)
				if err != nil {
					return err
				}
				known[key] = f
				current = f
			}
			items = append(items, current)
		}
		return nil
	})
	if err != nil {
		return nil, err
	}
	return items, nil
}

func ensure(ctx context.Context, tx *sql.Tx, ownerID int64, parent, name string, now int64) (Folder, error) {
	f, err := scan(tx.QueryRowContext(ctx, "SELECT "+folderColumns+
		" FROM folders WHERE owner_id=? AND coalesce(parent_id, '')=? AND name=?", ownerID, parent, name))
	if !errors.Is(err, sql.ErrNoRows) {
		return f, err
	}
	id, err := storage.NewID()
	if err != nil {
		return Folder{}, err
	}
	_, err = tx.ExecContext(ctx, "INSERT INTO folders(id,owner_id,parent_id,name,created_at) VALUES(?,?,NULLIF(?,''),?,?)",
		id, ownerID, parent, name, now)
	return Folder{ID: id, Name: name, ParentID: parent, CreatedAt: now}, err
}

func validName(name string) bool {
	return strings.TrimSpace(name) != "" && len(name) <= 255 && name != "." && name != ".." &&
		!strings.ContainsAny(name, "/\\") && strings.IndexFunc(name, unicode.IsControl) < 0
}
