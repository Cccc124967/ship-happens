//go:build linux

// Package clipboard stores the shared text entries of one account. Entries are
// small strings every logged-in device of the account can read and copy; they
// are deliberately not files, never touch the disk and never consume quota.
package clipboard

import (
	"context"
	"database/sql"
	"encoding/base64"
	"errors"
	"fmt"
	"strconv"
	"strings"
	"time"

	"transit/internal/storage"
	"transit/internal/store"
)

// MaxBytes caps one entry. The HTTP layer reports the same number to clients.
const MaxBytes = 8 << 10

const (
	RetentionTemporary  = "temporary"
	RetentionPersistent = "persistent"
)

var allowedTemporaryDurations = map[string]int64{
	"24h":  24 * 3600,
	"168h": 168 * 3600,
	"720h": 720 * 3600,
}

var (
	ErrNotFound = errors.New("clipboard entry not found")
	ErrInput    = errors.New("invalid clipboard entry")
)

// Entry is one shared string as the client sees it.
type Entry struct {
	ID        string `json:"id"`
	Content   string `json:"content"`
	CreatedAt int64  `json:"created_at"`
	ExpiresAt *int64 `json:"expires_at,omitempty"`
}

// Service reads and writes the entries of one account at a time.
type Service struct {
	db  *store.Store
	now func() time.Time
}

func New(db *store.Store) *Service { return &Service{db: db, now: time.Now} }

// Create stores one permanent entry (legacy compatible) and returns it.
func (s *Service) Create(ctx context.Context, ownerID int64, content string) (Entry, error) {
	return s.CreateWithRetention(ctx, ownerID, content, "", "")
}

// CreateWithRetention stores one permanent or timed clipboard entry.
// Temporary entries must supply expiresIn in {"24h","168h","720h"}.
// Persistent and legacy (omitted retention) entries must omit expiresIn.
func (s *Service) CreateWithRetention(ctx context.Context, ownerID int64, content, retention, expiresIn string) (Entry, error) {
	if ownerID <= 0 {
		return Entry{}, ErrInput
	}
	if strings.TrimSpace(content) == "" {
		return Entry{}, fmt.Errorf("%w: content is required", ErrInput)
	}
	if len(content) > MaxBytes {
		return Entry{}, fmt.Errorf("%w: content is longer than %d bytes", ErrInput, MaxBytes)
	}
	if strings.ContainsRune(content, 0) {
		return Entry{}, fmt.Errorf("%w: content contains a NUL byte", ErrInput)
	}

	retention = strings.TrimSpace(retention)
	expiresIn = strings.TrimSpace(expiresIn)

	var ttlSeconds int64
	switch retention {
	case "", RetentionPersistent:
		if expiresIn != "" {
			return Entry{}, fmt.Errorf("%w: persistent clipboard entries do not take expires_in", ErrInput)
		}
	case RetentionTemporary:
		secs, ok := allowedTemporaryDurations[expiresIn]
		if !ok {
			return Entry{}, fmt.Errorf("%w: expires_in must be 24h, 168h, or 720h", ErrInput)
		}
		ttlSeconds = secs
	default:
		return Entry{}, fmt.Errorf("%w: retention must be temporary or persistent", ErrInput)
	}

	id, err := storage.NewID()
	if err != nil {
		return Entry{}, err
	}
	now := s.now().Unix()
	var (
		expiresAt    *int64
		expiresParam any
	)
	if ttlSeconds > 0 {
		v := now + ttlSeconds
		expiresAt = &v
		expiresParam = v
	}
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.ExecContext(ctx,
			"INSERT INTO clipboard_entries(id, owner_id, content, created_at, expires_at) VALUES(?,?,?,?,?)",
			id, ownerID, content, now, expiresParam)
		return err
	})
	if err != nil {
		return Entry{}, err
	}
	return Entry{ID: id, Content: content, CreatedAt: now, ExpiresAt: expiresAt}, nil
}

// List returns one page of the newest non-expired entries first.
// Expired entries are filtered out before cursor pagination.
func (s *Service) List(ctx context.Context, ownerID int64, cursor string, limit int) ([]Entry, string, error) {
	if limit < 1 || limit > 100 {
		limit = 50
	}
	now := s.now().Unix()
	query := `SELECT id, content, created_at, expires_at, rowid
		FROM clipboard_entries
		WHERE owner_id = ? AND (expires_at IS NULL OR expires_at > ?)`
	args := []any{ownerID, now}
	if cursor != "" {
		createdAt, row, err := decodeCursor(cursor)
		if err != nil {
			return nil, "", fmt.Errorf("%w: invalid cursor", ErrInput)
		}
		query += " AND (created_at < ? OR (created_at = ? AND rowid < ?))"
		args = append(args, createdAt, createdAt, row)
	}
	query += " ORDER BY created_at DESC, rowid DESC LIMIT ?"
	args = append(args, limit+1)

	rows, err := s.db.Reader().QueryContext(ctx, query, args...)
	if err != nil {
		return nil, "", err
	}
	defer rows.Close()

	items := make([]Entry, 0, limit)
	rowsIDs := make([]int64, 0, limit+1)
	for rows.Next() {
		var (
			item      Entry
			expiresAt sql.NullInt64
			row       int64
		)
		if err := rows.Scan(&item.ID, &item.Content, &item.CreatedAt, &expiresAt, &row); err != nil {
			return nil, "", err
		}
		if expiresAt.Valid {
			v := expiresAt.Int64
			item.ExpiresAt = &v
		}
		items = append(items, item)
		rowsIDs = append(rowsIDs, row)
	}
	if err := rows.Err(); err != nil {
		return nil, "", err
	}
	if len(items) <= limit {
		return items, "", nil
	}
	return items[:limit], encodeCursor(items[limit-1].CreatedAt, rowsIDs[limit-1]), nil
}

// Delete removes one active (non-expired) entry owned by the account.
// Entries that have already expired are treated as nonexistent (ErrNotFound)
// and purged immediately so their plaintext does not linger.
func (s *Service) Delete(ctx context.Context, ownerID int64, id string) error {
	if !storage.ValidID(id) {
		return ErrNotFound
	}
	now := s.now().Unix()
	var foundActive bool
	err := s.db.Write(ctx, func(tx *sql.Tx) error {
		result, err := tx.ExecContext(ctx,
			"DELETE FROM clipboard_entries WHERE id = ? AND owner_id = ? AND (expires_at IS NULL OR expires_at > ?)",
			id, ownerID, now)
		if err != nil {
			return err
		}
		affected, err := result.RowsAffected()
		if err != nil {
			return err
		}
		if affected > 0 {
			foundActive = true
			return nil
		}
		// Purge expired plaintext and commit so it does not linger, while still returning ErrNotFound.
		_, err = tx.ExecContext(ctx,
			"DELETE FROM clipboard_entries WHERE id = ? AND owner_id = ? AND expires_at IS NOT NULL AND expires_at <= ?",
			id, ownerID, now)
		return err
	})
	if err != nil {
		return err
	}
	if !foundActive {
		return ErrNotFound
	}
	return nil
}

func encodeCursor(createdAt, row int64) string {
	return base64.RawURLEncoding.EncodeToString([]byte(strconv.FormatInt(createdAt, 10) + "|" + strconv.FormatInt(row, 10)))
}

func decodeCursor(raw string) (int64, int64, error) {
	decoded, err := base64.RawURLEncoding.DecodeString(raw)
	if err != nil {
		return 0, 0, err
	}
	createdText, rowText, ok := strings.Cut(string(decoded), "|")
	if !ok {
		return 0, 0, errors.New("malformed cursor")
	}
	createdAt, err := strconv.ParseInt(createdText, 10, 64)
	if err != nil {
		return 0, 0, err
	}
	row, err := strconv.ParseInt(rowText, 10, 64)
	if err != nil || row <= 0 {
		return 0, 0, errors.New("malformed cursor")
	}
	return createdAt, row, nil
}
