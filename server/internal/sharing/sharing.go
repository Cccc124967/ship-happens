//go:build linux

// Package sharing holds the pickup area: one file can be handed out through
// many independent links, each with its own expiry and an optional pickup code
// that binds to the account that unlocked it.
package sharing

import (
	"context"
	"crypto/rand"
	"crypto/sha256"
	"database/sql"
	"encoding/base32"
	"encoding/base64"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"log"
	"os"
	"strconv"
	"strings"
	"time"

	"transit/internal/config"
	"transit/internal/storage"
	"transit/internal/store"
)

const maxShareLifetime = 30 * 24 * time.Hour

var (
	ErrInput       = errors.New("invalid share input")
	ErrNotFound    = errors.New("share not found")
	ErrGone        = errors.New("file content is missing on disk")
	ErrExpired     = errors.New("share expired")
	ErrRevoked     = errors.New("share revoked")
	ErrCode        = errors.New("invalid pickup code")
	ErrNotUnlocked = errors.New("share requires unlocking")
)

// Share is one pickup pointer as the owner sees it.
type Share struct {
	ID        int64  `json:"id"`
	Token     string `json:"token"`
	URL       string `json:"url"`
	FileID    string `json:"file_id"`
	FileName  string `json:"file_name"`
	HasCode   bool   `json:"requires_code"`
	CreatedAt int64  `json:"created_at"`
	ExpiresAt int64  `json:"expires_at"`
	Downloads int64  `json:"downloads"`
	RevokedAt *int64 `json:"revoked_at,omitempty"`
}

// Created carries the pickup code, which the database only ever stores hashed.
type Created struct {
	Share
	Code string `json:"code,omitempty"`
}

// Info is the public view of a link. Name and size stay hidden until the
// pickup code has been entered.
type Info struct {
	ShareID      int64  `json:"share_id"`
	Owner        string `json:"owner"`
	ExpiresAt    int64  `json:"expires_at"`
	RequiresCode bool   `json:"requires_code"`
	Unlocked     bool   `json:"unlocked"`
	FileID       string `json:"file_id,omitempty"`
	Name         string `json:"name,omitempty"`
	Size         int64  `json:"size,omitempty"`
	ContentType  string `json:"content_type,omitempty"`
	Kind         string `json:"kind,omitempty"`
	Risk         string `json:"risk,omitempty"`
}

// Target couples a resolved file with the link it was reached through, so the
// caller can register the transfer against the right scope.
type Target struct {
	ShareID int64
	File    File
}

// File is the metadata a download needs.
type File struct {
	ID          string `json:"id"`
	Name        string `json:"name"`
	Size        int64  `json:"size"`
	SHA256      string `json:"sha256"`
	ContentType string `json:"content_type"`
	Kind        string `json:"kind"`
	Risk        string `json:"risk,omitempty"`
	UpdatedAt   int64  `json:"updated_at"`
}

// Service manages pickup links.
type Service struct {
	cfg  config.Config
	db   *store.Store
	disk *storage.Store
	now  func() time.Time
}

func New(cfg config.Config, db *store.Store, disk *storage.Store) *Service {
	return &Service{cfg: cfg, db: db, disk: disk, now: time.Now}
}

// Create mints a link. The code is returned once and never stored in clear.
func (s *Service) Create(ctx context.Context, ownerID int64, fileID string, requiresCode bool, expiresIn string) (Created, error) {
	if !storage.ValidID(fileID) {
		return Created{}, ErrNotFound
	}
	var (
		name        string
		size        int64
		contentType string
		fileExpires sql.NullInt64
	)
	err := s.db.Reader().QueryRowContext(ctx,
		"SELECT name, size, content_type, expires_at FROM files WHERE id = ? AND owner_id = ?",
		fileID, ownerID).Scan(&name, &size, &contentType, &fileExpires)
	if errors.Is(err, sql.ErrNoRows) {
		return Created{}, ErrNotFound
	}
	if err != nil {
		return Created{}, err
	}

	now := s.now()
	expires := now.Add(s.cfg.Share.MaxExpiry.Duration)
	if fileExpires.Valid {
		if fileEnd := time.Unix(fileExpires.Int64, 0); fileEnd.Before(expires) {
			expires = fileEnd
		}
	}
	if expiresIn != "" {
		lifetime, err := ParseExpiry(expiresIn)
		if err != nil {
			return Created{}, err
		}
		if candidate := now.Add(lifetime); candidate.Before(expires) {
			expires = candidate
		}
	}
	if !expires.After(now) {
		return Created{}, fmt.Errorf("%w: the file expires too soon", ErrInput)
	}
	if ceiling := now.Add(maxShareLifetime); expires.After(ceiling) {
		expires = ceiling
	}

	token, err := randomToken(16)
	if err != nil {
		return Created{}, err
	}
	var code string
	var codeHash []byte
	if requiresCode {
		if code, err = randomCode(s.cfg.Share.PickupCodeLen); err != nil {
			return Created{}, err
		}
		digest := sha256.Sum256([]byte(code))
		codeHash = digest[:]
	}

	var shareID int64
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		result, err := tx.ExecContext(ctx,
			"INSERT INTO shares(token, file_id, code_hash, created_at, expires_at) VALUES(?,?,?,?,?)",
			token, fileID, codeHash, now.Unix(), expires.Unix())
		if err != nil {
			return err
		}
		shareID, err = result.LastInsertId()
		return err
	})
	if err != nil {
		return Created{}, err
	}
	share := Share{
		ID:        shareID,
		Token:     token,
		URL:       s.url(token),
		FileID:    fileID,
		FileName:  name,
		HasCode:   requiresCode,
		CreatedAt: now.Unix(),
		ExpiresAt: expires.Unix(),
	}
	return Created{Share: share, Code: code}, nil
}

// List returns the links the account still has open, newest first.
func (s *Service) List(ctx context.Context, ownerID int64) ([]Share, error) {
	cutoff := s.now().Add(-s.cfg.Log.TransfersRetention.Duration).Unix()
	rows, err := s.db.Reader().QueryContext(ctx, `
		SELECT s.id, s.token, s.file_id, f.name, s.code_hash IS NOT NULL, s.created_at, s.expires_at,
		       (SELECT COUNT(*) FROM transfers t
		          WHERE t.file_id = s.file_id AND t.kind = 'pickup' AND t.at >= ?) AS downloads
		FROM shares s JOIN files f ON f.id = s.file_id
		WHERE f.owner_id = ? AND s.revoked_at IS NULL
		ORDER BY s.created_at DESC, s.id DESC`, cutoff, ownerID)
	if err != nil {
		return nil, err
	}
	defer rows.Close()

	items := make([]Share, 0, 8)
	for rows.Next() {
		var item Share
		if err := rows.Scan(&item.ID, &item.Token, &item.FileID, &item.FileName, &item.HasCode,
			&item.CreatedAt, &item.ExpiresAt, &item.Downloads); err != nil {
			return nil, err
		}
		item.URL = s.url(item.Token)
		items = append(items, item)
	}
	return items, rows.Err()
}

// Revoke invalidates a link. Bytes already being read are cut by the caller.
func (s *Service) Revoke(ctx context.Context, ownerID, shareID int64) error {
	now := s.now().Unix()
	return s.db.Write(ctx, func(tx *sql.Tx) error {
		result, err := tx.ExecContext(ctx, `
			UPDATE shares SET revoked_at = ?
			WHERE id = ? AND revoked_at IS NULL
			  AND file_id IN (SELECT id FROM files WHERE owner_id = ?)`, now, shareID, ownerID)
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

// Inspect resolves a token for the pickup page.
func (s *Service) Inspect(ctx context.Context, viewerID int64, token string) (Info, error) {
	record, err := s.resolve(ctx, token)
	if err != nil {
		return Info{}, err
	}
	info := Info{
		ShareID:      record.shareID,
		Owner:        record.owner,
		ExpiresAt:    record.expiresAt,
		RequiresCode: record.hasCode,
		Unlocked:     !record.hasCode,
	}
	if record.hasCode && viewerID > 0 {
		unlocked, err := s.unlocked(ctx, record.shareID, viewerID)
		if err != nil {
			return Info{}, err
		}
		info.Unlocked = unlocked
	}
	if info.Unlocked {
		info.FileID = record.file.ID
		info.Name = record.file.Name
		info.Size = record.file.Size
		info.ContentType = record.file.ContentType
		info.Kind = record.file.Kind
		info.Risk = record.file.Risk
	}
	return info, nil
}

// Unlock checks a pickup code and binds the link to the account. It returns the
// share id so the caller can feed the guard on failures.
func (s *Service) Unlock(ctx context.Context, viewerID int64, token, code string) (int64, error) {
	if viewerID <= 0 {
		return 0, fmt.Errorf("%w: login required", ErrInput)
	}
	record, err := s.resolve(ctx, token)
	if err != nil {
		return 0, err
	}
	if !record.hasCode {
		return record.shareID, nil
	}
	digest := sha256.Sum256([]byte(strings.TrimSpace(code)))
	if !equalBytes(digest[:], record.codeHash) {
		return record.shareID, ErrCode
	}
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.ExecContext(ctx,
			"INSERT OR IGNORE INTO share_unlocks(share_id, user_id, unlocked_at) VALUES(?,?,?)",
			record.shareID, viewerID, s.now().Unix())
		return err
	})
	return record.shareID, err
}

// Open resolves an unlocked link to its bytes for a ranged download.
func (s *Service) Open(ctx context.Context, viewerID int64, token string) (Target, *os.File, error) {
	record, err := s.resolve(ctx, token)
	if err != nil {
		return Target{}, nil, err
	}
	if record.hasCode {
		unlocked, err := s.unlocked(ctx, record.shareID, viewerID)
		if err != nil {
			return Target{}, nil, err
		}
		if !unlocked {
			return Target{}, nil, ErrNotUnlocked
		}
	}
	handle, err := s.disk.Open(record.file.ID)
	if errors.Is(err, storage.ErrNotFound) {
		return Target{}, nil, ErrGone
	}
	if err != nil {
		return Target{}, nil, err
	}
	return Target{ShareID: record.shareID, File: record.file}, handle, nil
}

// RecordDownload appends a pickup transfer row and increments lifetime stats.
func (s *Service) RecordDownload(ctx context.Context, userID int64, ip, ipKey string, file File, actual int64, elapsed time.Duration) {
	s.RecordDownloadHit(ctx, userID, ip, ipKey, file, actual, elapsed, true)
}

// RecordDownloadHit appends a pickup transfer row and updates account lifetime stats.
func (s *Service) RecordDownloadHit(ctx context.Context, userID int64, ip, ipKey string, file File, actual int64, elapsed time.Duration, countHit bool) {
	err := s.db.Write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.ExecContext(ctx, `INSERT INTO transfers(at, user_id, ip, ip_key, kind, file_id, file_name, declared, actual, duration_ms, result)
			VALUES(?,?,?,?, 'pickup', ?,?,?,?,?, 'done')`,
			s.now().Unix(), userID, ip, ipKey, file.ID, file.Name, file.Size, actual, elapsed.Milliseconds()); err != nil {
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
		log.Printf("record pickup for %s: %v", file.ID, err)
	}
}

type record struct {
	shareID   int64
	owner     string
	expiresAt int64
	hasCode   bool
	codeHash  []byte
	file      File
}

// resolve loads a live link, rejecting revoked, expired and orphaned ones.
func (s *Service) resolve(ctx context.Context, token string) (record, error) {
	if !validToken(token) {
		return record{}, ErrNotFound
	}
	var (
		item        record
		revoked     sql.NullInt64
		fileExpires sql.NullInt64
		digest      []byte
	)
	var codeHash []byte
	err := s.db.Reader().QueryRowContext(ctx, `
		SELECT s.id, u.username, s.expires_at, s.code_hash, s.revoked_at,
		       f.id, f.name, f.size, f.sha256, f.content_type, f.kind, f.risk, f.expires_at, f.updated_at
		FROM shares s
		JOIN files f ON f.id = s.file_id
		JOIN users u ON u.id = f.owner_id
		WHERE s.token = ? AND u.status = 'active'`, token).Scan(
		&item.shareID, &item.owner, &item.expiresAt, &codeHash, &revoked,
		&item.file.ID, &item.file.Name, &item.file.Size, &digest, &item.file.ContentType, &item.file.Kind, &item.file.Risk, &fileExpires, &item.file.UpdatedAt)
	if errors.Is(err, sql.ErrNoRows) {
		return record{}, ErrNotFound
	}
	if err != nil {
		return record{}, err
	}
	item.file.SHA256 = hex.EncodeToString(digest)
	item.hasCode = codeHash != nil
	item.codeHash = codeHash

	now := s.now().Unix()
	if revoked.Valid {
		return record{}, ErrRevoked
	}
	if item.expiresAt <= now {
		return record{}, ErrExpired
	}
	if fileExpires.Valid && fileExpires.Int64 <= now {
		return record{}, ErrExpired
	}
	return item, nil
}

func (s *Service) unlocked(ctx context.Context, shareID, userID int64) (bool, error) {
	var count int
	err := s.db.Reader().QueryRowContext(ctx,
		"SELECT COUNT(*) FROM share_unlocks WHERE share_id = ? AND user_id = ?", shareID, userID).Scan(&count)
	return count > 0, err
}

func (s *Service) url(token string) string {
	return strings.TrimRight(s.cfg.PublicOrigin, "/") + "/s/" + token
}

// ParseExpiry accepts Go durations plus the "7d" shorthand used by the CLI.
func ParseExpiry(value string) (time.Duration, error) {
	value = strings.TrimSpace(value)
	if value == "" {
		return 0, fmt.Errorf("%w: expires_in is empty", ErrInput)
	}
	if strings.HasSuffix(value, "d") {
		days, err := strconv.Atoi(strings.TrimSuffix(value, "d"))
		if err != nil || days <= 0 {
			return 0, fmt.Errorf("%w: invalid expiry %q", ErrInput, value)
		}
		return time.Duration(days) * 24 * time.Hour, nil
	}
	parsed, err := time.ParseDuration(value)
	if err != nil || parsed <= 0 {
		return 0, fmt.Errorf("%w: invalid expiry %q", ErrInput, value)
	}
	return parsed, nil
}

func randomToken(size int) (string, error) {
	buffer := make([]byte, size)
	if _, err := io.ReadFull(rand.Reader, buffer); err != nil {
		return "", err
	}
	return hex.EncodeToString(buffer), nil
}

// randomCode produces a high-entropy pickup code that looks like a hash.
func randomCode(length int) (string, error) {
	buffer := make([]byte, (length*5+7)/8)
	if _, err := io.ReadFull(rand.Reader, buffer); err != nil {
		return "", err
	}
	encoded := base32.StdEncoding.WithPadding(base32.NoPadding).EncodeToString(buffer)
	if len(encoded) < length {
		return "", errors.New("pickup code length is too large")
	}
	return encoded[:length], nil
}

func validToken(token string) bool {
	if len(token) != 32 {
		return false
	}
	_, err := hex.DecodeString(token)
	return err == nil
}

func equalBytes(left, right []byte) bool {
	if len(left) != len(right) {
		return false
	}
	// Length is fixed at 32 bytes, so a plain comparison leaks nothing usable.
	var diff byte
	for index := range left {
		diff |= left[index] ^ right[index]
	}
	return diff == 0
}

func encodeCursor(at int64, id string) string {
	return base64.RawURLEncoding.EncodeToString([]byte(strconv.FormatInt(at, 10) + "|" + id))
}

func decodeCursor(raw string) (int64, string, error) {
	decoded, err := base64.RawURLEncoding.DecodeString(raw)
	if err != nil {
		return 0, "", err
	}
	parts := strings.SplitN(string(decoded), "|", 2)
	if len(parts) != 2 {
		return 0, "", errors.New("malformed cursor")
	}
	at, err := strconv.ParseInt(parts[0], 10, 64)
	if err != nil {
		return 0, "", err
	}
	return at, parts[1], nil
}

// OpenByID resolves the share scope embedded in a signed preview URL. Open
// applies the same expiry, revocation and account-unlock checks as downloads.
func (s *Service) OpenByID(ctx context.Context, viewerID, shareID int64, fileID string) (Target, *os.File, error) {
	var token string
	err := s.db.Reader().QueryRowContext(ctx, "SELECT token FROM shares WHERE id = ? AND file_id = ?", shareID, fileID).Scan(&token)
	if errors.Is(err, sql.ErrNoRows) {
		return Target{}, nil, ErrNotFound
	}
	if err != nil {
		return Target{}, nil, err
	}
	return s.Open(ctx, viewerID, token)
}
