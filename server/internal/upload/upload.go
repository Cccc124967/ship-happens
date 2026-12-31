//go:build linux

// Package upload implements the tus-compatible resumable upload state machine.
// It owns quota reservation, part files and the transition into a finalized
// file record; HTTP framing lives in internal/httpapi.
package upload

import (
	"bufio"
	"bytes"
	"context"
	"crypto/sha256"
	"database/sql"
	"encoding/binary"
	"errors"
	"fmt"
	"io"
	"log"
	"net/http"
	"os"
	"strings"
	"sync"
	"time"

	"transit/internal/config"
	"transit/internal/filetype"
	"transit/internal/folders"
	"transit/internal/guard"
	"transit/internal/storage"
	"transit/internal/store"
)

// Retention modes accepted by Create.
const (
	RetentionTemporary  = "temporary"
	RetentionPersistent = "persistent"
)

var (
	ErrInput    = errors.New("invalid upload input")
	ErrNotFound = errors.New("upload not found")
	ErrQuota    = errors.New("quota exceeded")
	ErrSpace    = errors.New("not enough free disk space")
	ErrTooLarge = errors.New("file is larger than the maximum size")
	ErrOffset   = errors.New("upload offset does not match")
)

// CreateRequest is the body of POST /api/v1/uploads.
type CreateRequest struct {
	Name      string `json:"name"`
	Size      int64  `json:"size"`
	Retention string `json:"retention,omitempty"`
	ExpiresIn string `json:"expires_in,omitempty"`
	FolderID  string `json:"folder_id,omitempty"`
}

// Upload is the client-visible state of an upload session.
type Upload struct {
	ID                     string `json:"id"`
	Name                   string `json:"name"`
	Size                   int64  `json:"size"`
	Received               int64  `json:"received"`
	ExpiresAt              *int64 `json:"expires_at,omitempty"`
	UploadRetentionSeconds *int64 `json:"upload_retention_seconds,omitempty"`
	FolderID               string `json:"folder_id,omitempty"`
}

// Result reports the state after a PATCH.
type Result struct {
	Upload
	Completed bool   `json:"completed"`
	FileID    string `json:"file_id,omitempty"`
}

type lockEntry struct {
	mutex      sync.Mutex
	references int
}

// Service coordinates upload sessions for all accounts.
type Service struct {
	cfg   config.Config
	db    *store.Store
	files *storage.Store
	now   func() time.Time

	mu    sync.Mutex
	locks map[string]*lockEntry
}

func New(cfg config.Config, db *store.Store, files *storage.Store) *Service {
	return &Service{cfg: cfg, db: db, files: files, now: time.Now, locks: make(map[string]*lockEntry)}
}

// Create reserves quota, records the session and creates its part file.
func (s *Service) Create(ctx context.Context, ownerID int64, request CreateRequest) (Upload, error) {
	if request.FolderID == folders.Root {
		request.FolderID = ""
	}
	name, err := cleanName(request.Name)
	if err != nil {
		return Upload{}, err
	}
	if request.Size <= 0 {
		return Upload{}, fmt.Errorf("%w: size must be positive", ErrInput)
	}
	if limit := int64(s.cfg.Transfer.MaxFileSize); request.Size > limit {
		return Upload{}, fmt.Errorf("%w: %d bytes exceeds the %d byte limit", ErrTooLarge, request.Size, limit)
	}
	expiresAt, retentionSeconds, err := s.expiry(request)
	if err != nil {
		return Upload{}, err
	}
	free, err := s.files.FreeSpace()
	if err != nil {
		return Upload{}, err
	}
	reserve := uint64(s.cfg.Quota.MinFreeDisk)
	if free < uint64(request.Size)+reserve {
		return Upload{}, fmt.Errorf("%w: free space is below the configured reserve", ErrSpace)
	}

	uploadID, err := storage.NewID()
	if err != nil {
		return Upload{}, err
	}
	part, err := s.files.CreateUpload(uploadID)
	if err != nil {
		return Upload{}, err
	}
	if err := part.Close(); err != nil {
		s.files.RemoveUpload(uploadID)
		return Upload{}, err
	}

	now := s.now().Unix()
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		if err := folders.Require(ctx, tx, ownerID, request.FolderID); err != nil {
			return err
		}
		if err := guard.CheckUpload(ctx, tx, ownerID, s.cfg.Transfer.UploadConcurrency, s.now().Add(-s.cfg.Transfer.IdleUploadTimeout.Duration).Unix()); err != nil {
			return err
		}
		result, err := tx.ExecContext(ctx, `UPDATE users SET used_bytes = used_bytes + ?
			WHERE id = ? AND used_bytes + ? <= quota_bytes`, request.Size, ownerID, request.Size)
		if err != nil {
			return err
		}
		rows, err := result.RowsAffected()
		if err != nil {
			return err
		}
		if rows != 1 {
			var probe int64
			if err := tx.QueryRowContext(ctx, "SELECT id FROM users WHERE id = ?", ownerID).Scan(&probe); errors.Is(err, sql.ErrNoRows) {
				return ErrNotFound
			}
			return ErrQuota
		}
		_, err = tx.ExecContext(ctx, `INSERT INTO uploads(id, owner_id, name, declared_size, received, created_at, last_active, expires_at, upload_retention_seconds, folder_id)
			VALUES(?,?,?,?,0,?,?,?,?,NULLIF(?,''))`, uploadID, ownerID, name, request.Size, now, now, nullable(expiresAt), retentionSeconds, request.FolderID)
		return err
	})
	if err != nil {
		s.files.RemoveUpload(uploadID)
		return Upload{}, err
	}
	retCopy := retentionSeconds
	return Upload{ID: uploadID, Name: name, Size: request.Size, Received: 0, ExpiresAt: expiresAt, UploadRetentionSeconds: &retCopy, FolderID: request.FolderID}, nil
}

// Get reports the current offset, reconciling the database with the part file
// if the process died between the two writes.
func (s *Service) Get(ctx context.Context, ownerID int64, uploadID string) (Upload, error) {
	if !storage.ValidID(uploadID) {
		return Upload{}, ErrNotFound
	}
	release := s.acquire(uploadID)
	defer release()
	return s.reconcile(ctx, ownerID, uploadID)
}

// reconcile runs under the upload lock shared by HEAD, PATCH and DELETE.
func (s *Service) reconcile(ctx context.Context, ownerID int64, uploadID string) (Upload, error) {
	current, err := s.read(ctx, ownerID, uploadID)
	if err != nil {
		return Upload{}, err
	}
	info, err := s.files.StatUpload(uploadID)
	if errors.Is(err, storage.ErrNotFound) {
		// The part file vanished; the reservation cannot be honoured.
		_ = s.abort(ctx, ownerID, uploadID)
		return Upload{}, ErrNotFound
	}
	if err != nil {
		return Upload{}, err
	}
	if info.Size() < current.Received {
		current.Received = info.Size()
		if err := s.db.Write(ctx, func(tx *sql.Tx) error {
			_, err := tx.ExecContext(ctx, "UPDATE uploads SET received = ? WHERE id = ?", current.Received, uploadID)
			return err
		}); err != nil {
			return Upload{}, err
		}
	}
	if info.Size() > current.Received {
		// The part file holds bytes that were never committed: a PATCH wrote them
		// and then the process died before the offset update. Trim them so the
		// committed offset stays the single source of truth; otherwise finalize
		// would rename a file longer than the declared size.
		path, err := s.files.UploadPath(uploadID)
		if err != nil {
			return Upload{}, err
		}
		if err := os.Truncate(path, current.Received); err != nil {
			return Upload{}, err
		}
	}
	return current, nil
}

// Write appends data at offset and finalizes the file once it is complete.
func (s *Service) Write(ctx context.Context, ownerID int64, uploadID string, offset int64, body io.Reader) (Result, error) {
	if !storage.ValidID(uploadID) {
		return Result{}, ErrNotFound
	}
	release := s.acquire(uploadID)
	defer release()

	current, err := s.reconcile(ctx, ownerID, uploadID)
	if err != nil {
		return Result{}, err
	}
	if offset != current.Received {
		return Result{}, fmt.Errorf("%w: expected %d, got %d", ErrOffset, current.Received, offset)
	}

	file, err := s.files.OpenUpload(uploadID)
	if err != nil {
		if errors.Is(err, storage.ErrNotFound) {
			return Result{}, ErrNotFound
		}
		return Result{}, err
	}
	if _, err := file.Seek(offset, io.SeekStart); err != nil {
		file.Close()
		return Result{}, err
	}
	remaining := current.Size - offset
	written, copyErr := io.Copy(file, io.LimitReader(body, remaining))
	syncErr := file.Sync()
	closeErr := file.Close()
	if copyErr != nil {
		return Result{}, copyErr
	}
	if syncErr != nil {
		return Result{}, syncErr
	}
	if closeErr != nil {
		return Result{}, closeErr
	}
	if written == 0 && remaining > 0 {
		return Result{}, fmt.Errorf("%w: empty request body", ErrInput)
	}

	received := offset + written
	if received < current.Size {
		err := s.db.Write(ctx, func(tx *sql.Tx) error {
			result, err := tx.ExecContext(ctx, `UPDATE uploads SET received = ?, last_active = ?
				WHERE id = ? AND owner_id = ? AND received = ?`, received, s.now().Unix(), uploadID, ownerID, offset)
			if err != nil {
				return err
			}
			rows, err := result.RowsAffected()
			if err != nil {
				return err
			}
			if rows != 1 {
				return ErrOffset
			}
			return nil
		})
		if err != nil {
			return Result{}, err
		}
		current.Received = received
		return Result{Upload: current}, nil
	}
	current.Received = received
	return s.finalize(ctx, ownerID, current)
}

// Abort drops a session and releases its reservation. It is idempotent.
func (s *Service) Abort(ctx context.Context, ownerID int64, uploadID string) error {
	if !storage.ValidID(uploadID) {
		return ErrNotFound
	}
	release := s.acquire(uploadID)
	defer release()

	return s.abort(ctx, ownerID, uploadID)
}

func (s *Service) abort(ctx context.Context, ownerID int64, uploadID string) error {
	var declared int64
	err := s.db.Write(ctx, func(tx *sql.Tx) error {
		if err := tx.QueryRowContext(ctx, `SELECT declared_size FROM uploads WHERE id = ? AND owner_id = ?`,
			uploadID, ownerID).Scan(&declared); err != nil {
			return err
		}
		if _, err := tx.ExecContext(ctx, "DELETE FROM uploads WHERE id = ?", uploadID); err != nil {
			return err
		}
		_, err := tx.ExecContext(ctx, "UPDATE users SET used_bytes = max(0, used_bytes - ?) WHERE id = ?", declared, ownerID)
		return err
	})
	if errors.Is(err, sql.ErrNoRows) {
		return ErrNotFound
	}
	if err != nil {
		return err
	}
	return s.files.RemoveUpload(uploadID)
}

// Discard removes the partial file of an upload whose row is already gone, as
// happens when an account is deleted.
func (s *Service) Discard(uploadID string) {
	if !storage.ValidID(uploadID) {
		return
	}
	if err := s.files.RemoveUpload(uploadID); err != nil {
		log.Printf("discard upload %s: %v", uploadID, err)
	}
}

func (s *Service) read(ctx context.Context, ownerID int64, uploadID string) (Upload, error) {
	var (
		current         Upload
		expires         sql.NullInt64
		retentionSecond sql.NullInt64
	)
	err := s.db.Reader().QueryRowContext(ctx, `SELECT id, name, declared_size, received, expires_at, upload_retention_seconds, coalesce(folder_id, '')
		FROM uploads WHERE id = ? AND owner_id = ? AND last_active > ?`, uploadID, ownerID, s.now().Add(-s.cfg.Transfer.IdleUploadTimeout.Duration).Unix()).
		Scan(&current.ID, &current.Name, &current.Size, &current.Received, &expires, &retentionSecond, &current.FolderID)
	if errors.Is(err, sql.ErrNoRows) {
		return Upload{}, ErrNotFound
	}
	if err != nil {
		return Upload{}, err
	}
	if expires.Valid {
		value := expires.Int64
		current.ExpiresAt = &value
	}
	if retentionSecond.Valid {
		value := retentionSecond.Int64
		current.UploadRetentionSeconds = &value
	}
	return current, nil
}

// finalize hashes the part file, moves it into place and writes the file row.
func (s *Service) finalize(ctx context.Context, ownerID int64, current Upload) (Result, error) {
	digest, contentType, err := s.inspect(current.ID, current.Size)
	if err != nil {
		return Result{}, err
	}
	// The upload id becomes the file id: a tus client only ever sees one
	// identifier and PATCH answers 204 without a body to carry a new one.
	fileID := current.ID
	if err := s.files.FinalizeUpload(current.ID, fileID); err != nil {
		return Result{}, err
	}

	now := s.now().Unix()
	kind, risk := filetype.ClassifyWithRisk(current.Name, contentType)
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.ExecContext(ctx, `INSERT INTO files(id, owner_id, name, size, sha256, content_type, kind, risk, expires_at, upload_retention_seconds, created_at, updated_at, folder_id)
			VALUES(?,?,?,?,?,?,?,?,?,?,?,?,NULLIF(?,''))`, fileID, ownerID, current.Name, current.Size, digest, contentType, kind, risk,
			nullable(current.ExpiresAt), nullable(current.UploadRetentionSeconds), now, now, current.FolderID); err != nil {
			return err
		}
		if _, err := tx.ExecContext(ctx, "DELETE FROM uploads WHERE id = ? AND owner_id = ?", current.ID, ownerID); err != nil {
			return err
		}
		_, err := tx.ExecContext(ctx, "UPDATE users SET upload_count = upload_count + 1, upload_bytes = upload_bytes + ? WHERE id = ?", current.Size, ownerID)
		return err
	})
	if err != nil {
		// The bytes are already at their final path. Quarantine them so fsck can
		// find or remove them, and give the reservation back.
		_ = s.files.Quarantine(fileID)
		_ = s.abort(ctx, ownerID, current.ID)
		return Result{}, err
	}
	return Result{Upload: current, Completed: true, FileID: fileID}, nil
}

// inspect hashes the part file and detects its content type from the first
// bytes. The client-supplied type is never trusted.
func (s *Service) inspect(uploadID string, size int64) ([]byte, string, error) {
	file, err := s.files.OpenUpload(uploadID)
	if err != nil {
		return nil, "", err
	}
	defer file.Close()

	info, err := file.Stat()
	if err != nil {
		return nil, "", err
	}
	if info.Size() != size {
		return nil, "", fmt.Errorf("%w: upload size changed before finalize", ErrOffset)
	}
	reader := bufio.NewReaderSize(file, 4096)
	head, _ := reader.Peek(4096)
	contentType := detectContentTypeReader(head, file)
	hasher := sha256.New()
	if _, err := io.Copy(hasher, reader); err != nil {
		return nil, "", err
	}
	return hasher.Sum(nil), contentType, nil
}

// detectContentType sniffs magic bytes from an in-memory file prefix.
func detectContentType(head []byte) string {
	return detectContentTypeReader(head, nil)
}

var lnkMagic = []byte{
	0x4C, 0x00, 0x00, 0x00,
	0x01, 0x14, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
	0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46,
}

func isPEHeader(head []byte, ra io.ReaderAt) bool {
	if len(head) < 0x40 || head[0] != 'M' || head[1] != 'Z' {
		return false
	}
	off := binary.LittleEndian.Uint32(head[0x3C:0x40])
	if off < 0x40 || off > 64<<20 {
		return false
	}
	if uint64(off)+4 <= uint64(len(head)) {
		return bytes.Equal(head[off:off+4], []byte{'P', 'E', 0, 0})
	}
	if ra == nil {
		return false
	}
	var sig [4]byte
	if n, _ := ra.ReadAt(sig[:], int64(off)); n == 4 {
		return bytes.Equal(sig[:], []byte{'P', 'E', 0, 0})
	}
	return false
}

func isMachOHeader(head []byte) bool {
	if len(head) < 4 {
		return false
	}
	magic := binary.BigEndian.Uint32(head[:4])
	switch magic {
	case 0xFEEDFACE, 0xCEFAEDFE, 0xFEEDFACF, 0xCFFAEDFE:
		return true
	case 0xCAFEBABE, 0xCAFEBABF:
		// Distinguish macOS Universal/Fat binaries (nfat_arch in 1..20) from Java .class
		// files whose bytes 6..7 hold major classfile version >= 45.
		if len(head) < 8 {
			return false
		}
		narch := binary.BigEndian.Uint32(head[4:8])
		return narch >= 1 && narch <= 20
	}
	return false
}

func isShebangScript(head []byte) bool {
	if len(head) < 4 || head[0] != '#' || head[1] != '!' {
		return false
	}
	// Require printable ASCII interpreter path on the first line (e.g. #!/bin/sh).
	line := head[2:]
	if len(line) > 128 {
		line = line[:128]
	}
	if nl := bytes.IndexByte(line, '\n'); nl >= 0 {
		line = line[:nl]
	}
	line = bytes.TrimSpace(line)
	if len(line) < 2 || line[0] != '/' {
		return false
	}
	for _, b := range line {
		if b < 0x20 || b >= 0x7f {
			return false
		}
	}
	return true
}

// detectContentTypeReader sniffs executable, media, and archive magic bytes
// before falling back to net/http.DetectContentType.
func detectContentTypeReader(head []byte, ra io.ReaderAt) string {
	if isPEHeader(head, ra) {
		return "application/vnd.microsoft.portable-executable"
	}
	if len(head) >= len(lnkMagic) && bytes.Equal(head[:len(lnkMagic)], lnkMagic) {
		return "application/x-ms-shortcut"
	}
	if len(head) >= 4 && bytes.Equal(head[:4], []byte{0x7F, 'E', 'L', 'F'}) {
		return "application/x-elf"
	}
	if isMachOHeader(head) {
		return "application/x-mach-binary"
	}
	if len(head) >= 4 && bytes.Equal(head[:4], []byte{0xED, 0xAB, 0xEE, 0xDB}) {
		return "application/x-rpm"
	}
	if len(head) >= 24 && string(head[:8]) == "!<arch>\n" {
		probe := head
		if len(probe) > 64 {
			probe = probe[:64]
		}
		if bytes.Contains(probe, []byte("debian-binary")) {
			return "application/vnd.debian.binary-package"
		}
	}
	if isShebangScript(head) {
		return "text/x-shellscript"
	}
	if len(head) >= 4 && string(head[:4]) == "fLaC" {
		return "audio/flac"
	}
	if len(head) >= 12 && string(head[4:8]) == "ftyp" {
		switch string(head[8:12]) {
		case "M4A ", "M4B ":
			return "audio/mp4"
		case "qt  ":
			return "video/quicktime"
		case "heic", "heix", "hevc", "hevx", "mif1", "msf1":
			return "image/heic"
		case "avif", "avis":
			return "image/avif"
		default:
			return "video/mp4"
		}
	}
	if len(head) >= 4 && head[0] == 0x1A && head[1] == 0x45 && head[2] == 0xDF && head[3] == 0xA3 {
		probe := head
		if len(probe) > 64 {
			probe = probe[:64]
		}
		if bytes.Contains(probe, []byte("matroska")) {
			return "video/x-matroska"
		}
		return "video/webm"
	}
	if len(head) >= 36 && string(head[:4]) == "OggS" {
		probe := head
		if len(probe) > 64 {
			probe = probe[:64]
		}
		if bytes.Contains(probe, []byte("OpusHead")) {
			return "audio/opus"
		}
	}
	if len(head) >= 6 && bytes.Equal(head[:6], []byte{0x37, 0x7A, 0xBC, 0xAF, 0x27, 0x1C}) {
		return "application/x-7z-compressed"
	}
	if len(head) >= 7 && bytes.Equal(head[:7], []byte{0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x00}) ||
		(len(head) >= 8 && bytes.Equal(head[:8], []byte{0x52, 0x61, 0x72, 0x21, 0x1A, 0x07, 0x01, 0x00})) {
		return "application/vnd.rar"
	}
	if len(head) >= 4 && bytes.Equal(head[:4], []byte{0x28, 0xB5, 0x2F, 0xFD}) {
		return "application/zstd"
	}
	if len(head) >= 12 && string(head[:4]) == "RIFF" && string(head[8:12]) == "AVI " {
		return "video/x-msvideo"
	}
	if len(head) >= 12 && string(head[:4]) == "FORM" && (string(head[8:12]) == "AIFF" || string(head[8:12]) == "AIFC") {
		return "audio/aiff"
	}
	if len(head) >= 4 && head[0] == 'F' && head[1] == 'L' && head[2] == 'V' && head[3] == 0x01 {
		return "video/x-flv"
	}
	return http.DetectContentType(head)
}

func (s *Service) expiry(request CreateRequest) (*int64, int64, error) {
	retention := request.Retention
	if retention == "" {
		retention = RetentionTemporary
	}
	switch retention {
	case RetentionPersistent:
		if request.ExpiresIn != "" {
			return nil, 0, fmt.Errorf("%w: persistent files do not take expires_in", ErrInput)
		}
		return nil, 0, nil
	case RetentionTemporary:
		ttl := s.cfg.Retention.Default.Duration
		if request.ExpiresIn != "" {
			parsed, err := time.ParseDuration(request.ExpiresIn)
			if err != nil || parsed <= 0 {
				return nil, 0, fmt.Errorf("%w: expires_in must be a positive duration", ErrInput)
			}
			ttl = parsed
		}
		if maximum := s.cfg.Retention.Max.Duration; maximum > 0 && ttl > maximum {
			return nil, 0, fmt.Errorf("%w: retention exceeds %s", ErrInput, maximum)
		}
		expires := s.now().Add(ttl).Unix()
		return &expires, int64(ttl / time.Second), nil
	default:
		return nil, 0, fmt.Errorf("%w: retention must be %q or %q", ErrInput, RetentionTemporary, RetentionPersistent)
	}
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

func nullable(value *int64) any {
	if value == nil {
		return nil
	}
	return *value
}

// acquire serializes writes for one upload while allowing unrelated uploads to
// proceed concurrently.
func (s *Service) acquire(uploadID string) func() {
	s.mu.Lock()
	entry, found := s.locks[uploadID]
	if !found {
		entry = &lockEntry{}
		s.locks[uploadID] = entry
	}
	entry.references++
	s.mu.Unlock()

	entry.mutex.Lock()
	return func() {
		entry.mutex.Unlock()
		s.mu.Lock()
		entry.references--
		if entry.references == 0 {
			delete(s.locks, uploadID)
		}
		s.mu.Unlock()
	}
}
