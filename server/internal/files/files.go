//go:build linux

// Package files serves the private area: listing, detail, rename, retention
// switching, deletion and ranged downloads of finalized files.
package files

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
	"transit/internal/folders"
	"transit/internal/storage"
	"transit/internal/store"
)

// Retention modes reported to clients.
const (
	RetentionTemporary  = "temporary"
	RetentionPersistent = "persistent"
)

const (
	sortDate = "date"
	sortType = "type"
)

var (
	ErrInput    = errors.New("invalid file input")
	ErrNotFound = errors.New("file not found")
	ErrGone     = errors.New("file content is missing on disk")
)

// File is the client-visible metadata of one stored file.
type File struct {
	ID                     string `json:"id"`
	Name                   string `json:"name"`
	FolderID               string `json:"folder_id,omitempty"`
	Size                   int64  `json:"size"`
	SHA256                 string `json:"sha256"`
	ContentType            string `json:"content_type"`
	Kind                   string `json:"kind"`
	Risk                   string `json:"risk,omitempty"`
	Retention              string `json:"retention"`
	ExpiresAt              *int64 `json:"expires_at,omitempty"`
	UploadRetentionSeconds *int64 `json:"upload_retention_seconds,omitempty"`
	CreatedAt              int64  `json:"created_at"`
	UpdatedAt              int64  `json:"updated_at"`
	Downloads              int64  `json:"downloads"`
	Public                 bool   `json:"public"`
	PublicAnonymous        bool   `json:"public_anonymous,omitempty"`
	Shares                 int    `json:"shares"`
}

// Service answers private-area queries for one account at a time.
type Service struct {
	cfg  config.Config
	db   *store.Store
	disk *storage.Store
	now  func() time.Time
}

func New(cfg config.Config, db *store.Store, disk *storage.Store) *Service {
	return &Service{cfg: cfg, db: db, disk: disk, now: time.Now}
}

const listQuery = `
SELECT f.id, f.name, f.size, f.sha256, f.content_type, f.kind, f.risk, f.expires_at, f.upload_retention_seconds, f.created_at, f.updated_at, coalesce(f.folder_id, ''),
       EXISTS(SELECT 1 FROM public_posts p WHERE p.file_id = f.id) AS public,
       EXISTS(SELECT 1 FROM public_posts p WHERE p.file_id = f.id AND p.anonymous = 1) AS public_anonymous,
       (SELECT COUNT(*) FROM shares sh WHERE sh.file_id = f.id AND sh.revoked_at IS NULL) AS shares,
       (SELECT COUNT(*) FROM transfers t
          WHERE t.file_id = f.id AND t.kind IN ('download','public','pickup') AND t.at >= ?) AS downloads
FROM files f
WHERE f.owner_id = ? AND (? = 1 OR f.expires_at IS NULL OR f.expires_at > ?)`

// List returns one page of the owner's files in the selected order. The
// default date order retains the existing cursor format.
func (s *Service) List(ctx context.Context, ownerID int64, cursor string, limit int, order, scope string) ([]File, string, error) {
	return s.ListFiltered(ctx, ownerID, cursor, limit, order, scope, "")
}

// ListFiltered returns one page of the owner's files optionally narrowed by a
// comma-separated list of canonical file kinds.
func (s *Service) ListFiltered(ctx context.Context, ownerID int64, cursor string, limit int, order, scope, kindFilter string) ([]File, string, error) {
	if order == "" {
		order = sortDate
	}
	if order != sortDate && order != sortType {
		return nil, "", fmt.Errorf("%w: sort must be date or type", ErrInput)
	}
	kinds, err := filetype.ParseKinds(kindFilter)
	if err != nil {
		return nil, "", fmt.Errorf("%w: %v", ErrInput, err)
	}
	kindsKey := strings.Join(kinds, ",")
	if limit < 1 || limit > 100 {
		limit = 50
	}
	cutoff := s.now().Add(-s.cfg.Log.TransfersRetention.Duration).Unix()
	now := s.now().Unix()
	query := listQuery
	args := []any{cutoff, ownerID, 0, now}
	switch scope {
	case "":
		// The original endpoint lists all files when no scope was supplied.
	case folders.Root:
		query += " AND f.folder_id IS NULL"
	default:
		if err := folders.Require(ctx, s.db.Reader(), ownerID, scope); err != nil {
			return nil, "", err
		}
		query += " AND f.folder_id = ?"
		args = append(args, scope)
	}
	if len(kinds) > 0 {
		placeholders := make([]string, len(kinds))
		for i, k := range kinds {
			placeholders[i] = "?"
			args = append(args, k)
		}
		query += " AND f.kind IN (" + strings.Join(placeholders, ",") + ")"
	}
	if cursor != "" {
		after, err := decodeCursor(cursor, order, scope, kindsKey)
		if err != nil {
			return nil, "", fmt.Errorf("%w: invalid cursor for %s order", ErrInput, order)
		}
		const afterDate = "(f.created_at < ? OR (f.created_at = ? AND f.id < ?))"
		if order == sortType {
			query += " AND (f.content_type > ? OR (f.content_type = ? AND " + afterDate + "))"
			args = append(args, after.ContentType, after.ContentType)
		} else {
			query += " AND " + afterDate
		}
		args = append(args, after.CreatedAt, after.CreatedAt, after.ID)
	}
	query += " ORDER BY "
	if order == sortType {
		query += "f.content_type ASC, "
	}
	query += "f.created_at DESC, f.id DESC LIMIT ?"
	args = append(args, limit+1)

	rows, err := s.db.Reader().QueryContext(ctx, query, args...)
	if err != nil {
		return nil, "", err
	}
	defer rows.Close()

	items := make([]File, 0, limit)
	for rows.Next() {
		item, err := scanFile(rows)
		if err != nil {
			return nil, "", err
		}
		items = append(items, item)
	}
	if err := rows.Err(); err != nil {
		return nil, "", err
	}
	if len(items) <= limit {
		return items, "", nil
	}
	last := items[limit-1]
	return items[:limit], encodeCursor(last, order, scope, kindsKey), nil
}

// Get returns one file owned by the account.
func (s *Service) Get(ctx context.Context, ownerID int64, id string) (File, error) {
	if !storage.ValidID(id) {
		return File{}, ErrNotFound
	}
	cutoff := s.now().Add(-s.cfg.Log.TransfersRetention.Duration).Unix()
	row := s.db.Reader().QueryRowContext(ctx, listQuery+" AND f.id = ?", cutoff, ownerID, 0, s.now().Unix(), id)
	item, err := scanFile(row)
	if errors.Is(err, sql.ErrNoRows) {
		return File{}, ErrNotFound
	}
	return item, err
}

// GetAny returns a file even when its retention has expired. Only preview
// signing uses this; callers must re-check the expiry before exposing bytes.
func (s *Service) GetAny(ctx context.Context, ownerID int64, id string) (File, error) {
	if !storage.ValidID(id) {
		return File{}, ErrNotFound
	}
	cutoff := s.now().Add(-s.cfg.Log.TransfersRetention.Duration).Unix()
	row := s.db.Reader().QueryRowContext(ctx, listQuery+" AND f.id = ?", cutoff, ownerID, 1, s.now().Unix(), id)
	item, err := scanFile(row)
	if errors.Is(err, sql.ErrNoRows) {
		return File{}, ErrNotFound
	}
	return item, err
}

// Update renames a file and/or switches its retention policy.
func (s *Service) Update(ctx context.Context, ownerID int64, id string, name, retention *string) (File, error) {
	if !storage.ValidID(id) {
		return File{}, ErrNotFound
	}
	if name == nil && retention == nil {
		return File{}, fmt.Errorf("%w: nothing to update", ErrInput)
	}
	if name != nil {
		cleaned, err := cleanName(*name)
		if err != nil {
			return File{}, err
		}
		name = &cleaned
	}
	now := s.now().Unix()
	err := s.db.Write(ctx, func(tx *sql.Tx) error {
		var (
			probe       int64
			contentType string
		)
		if err := tx.QueryRowContext(ctx, "SELECT size, content_type FROM files WHERE id = ? AND owner_id = ? AND (expires_at IS NULL OR expires_at > ?)", id, ownerID, now).Scan(&probe, &contentType); err != nil {
			return err
		}
		if name != nil {
			kind, risk := filetype.ClassifyWithRisk(*name, contentType)
			if _, err := tx.ExecContext(ctx, "UPDATE files SET name = ?, kind = ?, risk = ?, updated_at = ? WHERE id = ?", *name, kind, risk, now, id); err != nil {
				return err
			}
			if risk != "" {
				_, _ = tx.ExecContext(ctx, "DELETE FROM file_media WHERE file_id = ?", id)
			}
		}
		if retention != nil {
			switch *retention {
			case RetentionPersistent:
				if _, err := tx.ExecContext(ctx, "UPDATE files SET expires_at = NULL, updated_at = ? WHERE id = ?", now, id); err != nil {
					return err
				}
			case RetentionTemporary:
				expires := now + int64(s.cfg.Retention.Default.Duration/time.Second)
				if _, err := tx.ExecContext(ctx, "UPDATE files SET expires_at = ?, updated_at = ? WHERE id = ?", expires, now, id); err != nil {
					return err
				}
			default:
				return fmt.Errorf("%w: retention must be %q or %q", ErrInput, RetentionTemporary, RetentionPersistent)
			}
		}
		return nil
	})
	if errors.Is(err, sql.ErrNoRows) {
		return File{}, ErrNotFound
	}
	if err != nil {
		return File{}, err
	}
	updated, err := s.Get(ctx, ownerID, id)
	if err == nil && updated.Risk != "" {
		_ = s.disk.RemoveThumb(id)
	}
	return updated, err
}

// Delete removes the metadata immediately, releases quota and enqueues the
// bytes for the maintenance garbage collector.
func (s *Service) Delete(ctx context.Context, ownerID int64, id string) error {
	if !storage.ValidID(id) {
		return ErrNotFound
	}
	now := s.now().Unix()
	err := s.db.Write(ctx, func(tx *sql.Tx) error {
		var size int64
		if err := tx.QueryRowContext(ctx, "SELECT size FROM files WHERE id = ? AND owner_id = ?", id, ownerID).Scan(&size); err != nil {
			return err
		}
		if _, err := tx.ExecContext(ctx, `INSERT INTO deletion_queue(file_id, enqueued_at, reason) VALUES(?,?, 'user delete')
			ON CONFLICT(file_id) DO UPDATE SET enqueued_at = excluded.enqueued_at`, id, now); err != nil {
			return err
		}
		if _, err := tx.ExecContext(ctx, "DELETE FROM files WHERE id = ?", id); err != nil {
			return err
		}
		_, err := tx.ExecContext(ctx, "UPDATE users SET used_bytes = max(0, used_bytes - ?) WHERE id = ?", size, ownerID)
		return err
	})
	if errors.Is(err, sql.ErrNoRows) {
		return ErrNotFound
	}
	if err == nil {
		if thumbErr := s.disk.RemoveThumb(id); thumbErr != nil {
			log.Printf("remove thumbnail %s: %v", id, thumbErr)
		}
	}
	return err
}

// Open resolves a file and its bytes for a ranged download. The caller owns the
// returned handle.
func (s *Service) Open(ctx context.Context, ownerID int64, id string) (File, *os.File, error) {
	item, err := s.Get(ctx, ownerID, id)
	if err != nil {
		return File{}, nil, err
	}
	handle, err := s.disk.Open(id)
	if errors.Is(err, storage.ErrNotFound) {
		return File{}, nil, ErrGone
	}
	if err != nil {
		return File{}, nil, err
	}
	return item, handle, nil
}

// OpenAny is Open without the expiry filter. It is only for the preview path,
// which re-checks the expiry and returns 410 instead of 404.
func (s *Service) OpenAny(ctx context.Context, ownerID int64, id string) (File, *os.File, error) {
	item, err := s.GetAny(ctx, ownerID, id)
	if err != nil {
		return File{}, nil, err
	}
	handle, err := s.disk.Open(id)
	if errors.Is(err, storage.ErrNotFound) {
		return File{}, nil, ErrGone
	}
	if err != nil {
		return File{}, nil, err
	}
	return item, handle, nil
}

// RecordDownload appends a transfer row and increments lifetime download stats.
func (s *Service) RecordDownload(ctx context.Context, userID int64, ip, ipKey string, item File, actual int64, elapsed time.Duration) {
	s.RecordDownloadHit(ctx, userID, ip, ipKey, item, actual, elapsed, true)
}

// RecordDownloadHit appends a transfer row and updates account lifetime stats.
// When countHit is false (e.g., mid-file Range seek), only download_bytes increases.
func (s *Service) RecordDownloadHit(ctx context.Context, userID int64, ip, ipKey string, item File, actual int64, elapsed time.Duration, countHit bool) {
	err := s.db.Write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.ExecContext(ctx, `INSERT INTO transfers(at, user_id, ip, ip_key, kind, file_id, file_name, declared, actual, duration_ms, result)
			VALUES(?,?,?,?, 'download', ?,?,?,?,?, 'done')`,
			s.now().Unix(), userID, ip, ipKey, item.ID, item.Name, item.Size, actual, elapsed.Milliseconds()); err != nil {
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
		log.Printf("record download for %s: %v", item.ID, err)
	}
}

// DownloadCount counts transfer rows in the retention window.
func (s *Service) DownloadCount(ctx context.Context, id string) (int64, error) {
	cutoff := s.now().Add(-s.cfg.Log.TransfersRetention.Duration).Unix()
	var total int64
	err := s.db.Reader().QueryRowContext(ctx, `SELECT COUNT(*) FROM transfers
		WHERE file_id = ? AND kind IN ('download','public','pickup') AND at >= ?`, id, cutoff).Scan(&total)
	return total, err
}

func scanFile(row interface {
	Scan(dest ...any) error
}) (File, error) {
	var (
		item            File
		digest          []byte
		expires         sql.NullInt64
		uploadRetention sql.NullInt64
		public          int
		publicAnonymous int
	)
	if err := row.Scan(&item.ID, &item.Name, &item.Size, &digest, &item.ContentType, &item.Kind, &item.Risk, &expires, &uploadRetention,
		&item.CreatedAt, &item.UpdatedAt, &item.FolderID, &public, &publicAnonymous, &item.Shares, &item.Downloads); err != nil {
		return File{}, err
	}
	item.SHA256 = hex.EncodeToString(digest)
	item.Public = public != 0
	item.PublicAnonymous = item.Public && publicAnonymous != 0
	item.Retention = RetentionPersistent
	if expires.Valid {
		value := expires.Int64
		item.ExpiresAt = &value
		item.Retention = RetentionTemporary
	}
	if uploadRetention.Valid {
		value := uploadRetention.Int64
		item.UploadRetentionSeconds = &value
	}
	return item, nil
}

func encodeCursor(item File, order, scope, kindsKey string) string {
	value := strconv.FormatInt(item.CreatedAt, 10) + "|" + item.ID
	if order == sortType {
		value += "|" + item.ContentType
	}
	if scope != "" {
		value = scope + "\x00" + value
	}
	if kindsKey != "" {
		value = "k=" + kindsKey + "\x01" + value
	}
	return base64.RawURLEncoding.EncodeToString([]byte(value))
}

func decodeCursor(raw, order, scope, kindsKey string) (File, error) {
	decoded, err := base64.RawURLEncoding.DecodeString(raw)
	if err != nil {
		return File{}, err
	}
	value := string(decoded)
	if kindsKey != "" {
		var ok bool
		value, ok = strings.CutPrefix(value, "k="+kindsKey+"\x01")
		if !ok {
			return File{}, errors.New("cursor does not match kind filter")
		}
	}
	if scope != "" {
		var ok bool
		value, ok = strings.CutPrefix(value, scope+"\x00")
		if !ok {
			return File{}, errors.New("cursor does not match the folder")
		}
	}
	parts := strings.SplitN(value, "|", 3)
	expected := 2
	if order == sortType {
		expected = 3
	}
	if len(parts) != expected || !storage.ValidID(parts[1]) {
		return File{}, errors.New("malformed cursor")
	}
	createdAt, err := strconv.ParseInt(parts[0], 10, 64)
	if err != nil {
		return File{}, err
	}
	key := File{CreatedAt: createdAt, ID: parts[1]}
	if order == sortType {
		key.ContentType = parts[2]
	}
	return key, nil
}

func cleanName(name string) (string, error) {
	name = strings.TrimSpace(name)
	if name == "" {
		return "", fmt.Errorf("%w: name is required", ErrInput)
	}
	if len(name) > 255 {
		return "", fmt.Errorf("%w: name is longer than 255 bytes", ErrInput)
	}
	for _, character := range name {
		if character < 0x20 || character == 0x7f {
			return "", fmt.Errorf("%w: name contains control characters", ErrInput)
		}
	}
	return name, nil
}
