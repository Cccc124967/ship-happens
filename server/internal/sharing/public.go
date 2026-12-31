//go:build linux

package sharing

import (
	"context"
	"database/sql"
	"encoding/base64"
	"encoding/hex"
	"errors"
	"fmt"
	"log"
	"os"
	"strconv"
	"strings"
	"time"

	"transit/internal/config"
	"transit/internal/filetype"
	"transit/internal/storage"
	"transit/internal/store"
)

// Entry is one public timeline item.
type Entry struct {
	ID          string `json:"id"`
	Name        string `json:"name"`
	Size        int64  `json:"size"`
	SHA256      string `json:"sha256"`
	ContentType string `json:"content_type"`
	Kind        string `json:"kind"`
	Risk        string `json:"risk,omitempty"`
	Owner       string `json:"owner"`
	Anonymous   bool   `json:"anonymous,omitempty"`
	PublishedAt int64  `json:"published_at"`
	ExpiresAt   *int64 `json:"expires_at"`
	UpdatedAt   int64  `json:"updated_at"`
	Downloads   int64  `json:"downloads"`
}

const (
	defaultPublicPage = 30
	maxPublicPage     = 100
)

const publicQuery = `
	SELECT f.id, f.name, f.size, f.sha256, f.content_type, f.kind, f.risk, u.username, p.anonymous, p.published_at, f.expires_at, f.updated_at,
	       (SELECT COUNT(*) FROM transfers t
	          WHERE t.file_id = f.id AND t.kind = 'public' AND t.at >= ?) AS downloads
	FROM public_posts p
	JOIN files f ON f.id = p.file_id
	JOIN users u ON u.id = f.owner_id
	WHERE (f.expires_at IS NULL OR f.expires_at > ?) AND u.status = 'active'`

// Public serves the public area: a single shared timeline where anyone with an
// account can read and download, but only the owner can publish or unpublish.
type Public struct {
	cfg  config.Config
	db   *store.Store
	disk *storage.Store
	now  func() time.Time
}

func NewPublic(cfg config.Config, db *store.Store, disk *storage.Store) *Public {
	return &Public{cfg: cfg, db: db, disk: disk, now: time.Now}
}

// List returns the timeline newest first.
func (p *Public) List(ctx context.Context, cursor string, limit int) ([]Entry, string, error) {
	return p.ListFiltered(ctx, cursor, limit, "")
}

// ListFiltered returns the timeline newest first, optionally filtered by kinds.
func (p *Public) ListFiltered(ctx context.Context, cursor string, limit int, kindFilter string) ([]Entry, string, error) {
	kinds, err := filetype.ParseKinds(kindFilter)
	if err != nil {
		return nil, "", fmt.Errorf("%w: %v", ErrInput, err)
	}
	kindsKey := strings.Join(kinds, ",")
	if limit <= 0 || limit > maxPublicPage {
		limit = defaultPublicPage
	}
	cutoff := p.now().Add(-p.cfg.Log.TransfersRetention.Duration).Unix()
	now := p.now().Unix()

	query := publicQuery
	args := []any{cutoff, now}
	if len(kinds) > 0 {
		placeholders := make([]string, len(kinds))
		for i, k := range kinds {
			placeholders[i] = "?"
			args = append(args, k)
		}
		query += " AND f.kind IN (" + strings.Join(placeholders, ",") + ")"
	}
	if cursor != "" {
		at, id, err := decodePublicCursor(cursor, kindsKey)
		if err != nil {
			return nil, "", ErrInput
		}
		query += " AND (p.published_at < ? OR (p.published_at = ? AND f.id < ?))"
		args = append(args, at, at, id)
	}
	query += " ORDER BY p.published_at DESC, f.id DESC LIMIT ?"
	args = append(args, limit+1)

	rows, err := p.db.Reader().QueryContext(ctx, query, args...)
	if err != nil {
		return nil, "", err
	}
	defer rows.Close()

	items := make([]Entry, 0, limit+1)
	for rows.Next() {
		item, err := scanEntry(rows)
		if err != nil {
			return nil, "", err
		}
		items = append(items, item)
	}
	if err := rows.Err(); err != nil {
		return nil, "", err
	}

	next := ""
	if len(items) > limit {
		items = items[:limit]
		last := items[len(items)-1]
		next = encodePublicCursor(last.PublishedAt, last.ID, kindsKey)
	}
	return items, next, nil
}

func encodePublicCursor(at int64, id, kindsKey string) string {
	if kindsKey == "" {
		return encodeCursor(at, id)
	}
	return base64.RawURLEncoding.EncodeToString([]byte("k=" + kindsKey + "\x01" + strconv.FormatInt(at, 10) + "|" + id))
}

func decodePublicCursor(raw, kindsKey string) (int64, string, error) {
	if kindsKey == "" {
		return decodeCursor(raw)
	}
	decoded, err := base64.RawURLEncoding.DecodeString(raw)
	if err != nil {
		return 0, "", err
	}
	rest, ok := strings.CutPrefix(string(decoded), "k="+kindsKey+"\x01")
	if !ok {
		return 0, "", errors.New("cursor kind mismatch")
	}
	atText, id, ok := strings.Cut(rest, "|")
	at, err := strconv.ParseInt(atText, 10, 64)
	if !ok || err != nil || !storage.ValidID(id) {
		return 0, "", errors.New("malformed cursor")
	}
	return at, id, nil
}

// Publish puts a file on the timeline with owner attribution. Publishing twice keeps the first time.
func (p *Public) Publish(ctx context.Context, ownerID int64, fileID string) (Entry, error) {
	return p.publish(ctx, ownerID, fileID, false)
}

// PublishAnonymous puts a file on the timeline without exposing the owner's username.
// Publishing an already-published file preserves its original published_at while switching anonymity.
func (p *Public) PublishAnonymous(ctx context.Context, ownerID int64, fileID string) (Entry, error) {
	return p.publish(ctx, ownerID, fileID, true)
}

func (p *Public) publish(ctx context.Context, ownerID int64, fileID string, anonymous bool) (Entry, error) {
	if !storage.ValidID(fileID) {
		return Entry{}, ErrNotFound
	}
	now := p.now().Unix()
	anonFlag := 0
	if anonymous {
		anonFlag = 1
	}
	var publishedAt int64
	err := p.db.Write(ctx, func(tx *sql.Tx) error {
		var (
			name        string
			size        int64
			digest      []byte
			contentType string
			expires     sql.NullInt64
		)
		err := tx.QueryRowContext(ctx,
			"SELECT name, size, sha256, content_type, expires_at FROM files WHERE id = ? AND owner_id = ?",
			fileID, ownerID).Scan(&name, &size, &digest, &contentType, &expires)
		if errors.Is(err, sql.ErrNoRows) {
			return ErrNotFound
		}
		if err != nil {
			return err
		}
		if expires.Valid && expires.Int64 <= now {
			return ErrExpired
		}
		if _, err := tx.ExecContext(ctx,
			"INSERT INTO public_posts(file_id, published_at, anonymous) VALUES(?, ?, ?) ON CONFLICT(file_id) DO UPDATE SET anonymous = excluded.anonymous",
			fileID, now, anonFlag); err != nil {
			return err
		}
		return tx.QueryRowContext(ctx,
			"SELECT published_at FROM public_posts WHERE file_id = ?", fileID).Scan(&publishedAt)
	})
	if err != nil {
		return Entry{}, err
	}
	return p.Get(ctx, fileID)
}

// Unpublish removes the file from the timeline.
func (p *Public) Unpublish(ctx context.Context, ownerID int64, fileID string) error {
	if !storage.ValidID(fileID) {
		return ErrNotFound
	}
	return p.db.Write(ctx, func(tx *sql.Tx) error {
		result, err := tx.ExecContext(ctx, `
			DELETE FROM public_posts
			WHERE file_id = ? AND file_id IN (SELECT id FROM files WHERE owner_id = ?)`,
			fileID, ownerID)
		if err != nil {
			return err
		}
		affected, err := result.RowsAffected()
		if err != nil {
			return err
		}
		if affected == 0 {
			return ErrNotFound
		}
		return nil
	})
}

// Get resolves a published file.
func (p *Public) Get(ctx context.Context, fileID string) (Entry, error) {
	if !storage.ValidID(fileID) {
		return Entry{}, ErrNotFound
	}
	cutoff := p.now().Add(-p.cfg.Log.TransfersRetention.Duration).Unix()
	row := p.db.Reader().QueryRowContext(ctx, publicQuery+" AND f.id = ?", cutoff, p.now().Unix(), fileID)
	item, err := scanEntry(row)
	if errors.Is(err, sql.ErrNoRows) {
		return Entry{}, ErrNotFound
	}
	return item, err
}

// Open resolves a published file to its bytes.
func (p *Public) Open(ctx context.Context, fileID string) (Entry, *os.File, error) {
	item, err := p.Get(ctx, fileID)
	if err != nil {
		return Entry{}, nil, err
	}
	handle, err := p.disk.Open(item.ID)
	if errors.Is(err, storage.ErrNotFound) {
		return Entry{}, nil, ErrGone
	}
	if err != nil {
		return Entry{}, nil, err
	}
	return item, handle, nil
}

// RecordDownload appends a public transfer row and increments lifetime stats.
func (p *Public) RecordDownload(ctx context.Context, userID int64, ip, ipKey string, item Entry, actual int64, elapsed time.Duration) {
	p.RecordDownloadHit(ctx, userID, ip, ipKey, item, actual, elapsed, true)
}

// RecordDownloadHit appends a public transfer row and updates account lifetime stats.
func (p *Public) RecordDownloadHit(ctx context.Context, userID int64, ip, ipKey string, item Entry, actual int64, elapsed time.Duration, countHit bool) {
	err := p.db.Write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.ExecContext(ctx, `INSERT INTO transfers(at, user_id, ip, ip_key, kind, file_id, file_name, declared, actual, duration_ms, result)
			VALUES(?,?,?,?, 'public', ?,?,?,?,?, 'done')`,
			p.now().Unix(), userID, ip, ipKey, item.ID, item.Name, item.Size, actual, elapsed.Milliseconds()); err != nil {
			return err
		}
		var inc int64
		if countHit {
			inc = 1
		}
		_, err := tx.ExecContext(ctx,
			"UPDATE users SET download_count = download_count + ?, download_bytes = download_bytes + ? WHERE id = ?",
			inc, actual, userID)
		return err
	})
	if err != nil {
		log.Printf("record public download for %s: %v", item.ID, err)
	}
}

type scanner interface {
	Scan(dest ...any) error
}

func scanEntry(row scanner) (Entry, error) {
	var (
		item      Entry
		digest    []byte
		expires   sql.NullInt64
		anonymous int
	)
	err := row.Scan(&item.ID, &item.Name, &item.Size, &digest, &item.ContentType, &item.Kind, &item.Risk, &item.Owner,
		&anonymous, &item.PublishedAt, &expires, &item.UpdatedAt, &item.Downloads)
	if err != nil {
		return Entry{}, err
	}
	item.SHA256 = hex.EncodeToString(digest)
	item.Anonymous = anonymous != 0
	if item.Anonymous {
		// Redact publisher identity at the scan boundary so callers never leak it.
		item.Owner = ""
	}
	if expires.Valid {
		value := expires.Int64
		item.ExpiresAt = &value
	}
	return item, nil
}
