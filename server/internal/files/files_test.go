//go:build linux

package files

import (
	"bytes"
	"context"
	"crypto/sha256"
	"database/sql"
	"errors"
	"io"
	"os"
	"testing"
	"time"

	"transit/internal/config"
	"transit/internal/storage"
	"transit/internal/store"
)

func setup(t *testing.T) (config.Config, *store.Store, *storage.Store, *Service, int64) {
	t.Helper()
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
	ctx := context.Background()
	db, err := store.Open(ctx, t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { db.Close() })
	disk, err := storage.New(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.Exec(`INSERT INTO users(username, username_key, pw_hash, quota_bytes, created_at)
			VALUES('alice', 'ALICE', 'hash', 1073741824, 1)`)
		return err
	}); err != nil {
		t.Fatal(err)
	}
	var ownerID int64
	if err := db.Reader().QueryRow("SELECT id FROM users WHERE username_key = 'ALICE'").Scan(&ownerID); err != nil {
		t.Fatal(err)
	}
	return cfg, db, disk, New(cfg, db, disk), ownerID
}

// seed writes a real file to disk and its metadata to the database.
func seed(t *testing.T, db *store.Store, disk *storage.Store, ownerID int64, name string, payload []byte, createdAt int64) string {
	t.Helper()
	ctx := context.Background()
	fileID, err := storage.NewID()
	if err != nil {
		t.Fatal(err)
	}
	handle, err := disk.CreateUpload(fileID)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := handle.Write(payload); err != nil {
		t.Fatal(err)
	}
	if err := handle.Sync(); err != nil {
		t.Fatal(err)
	}
	if err := handle.Close(); err != nil {
		t.Fatal(err)
	}
	if err := disk.FinalizeUpload(fileID, fileID); err != nil {
		t.Fatal(err)
	}
	digest := sha256.Sum256(payload)
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.Exec(`INSERT INTO files(id, owner_id, name, size, sha256, content_type, expires_at, created_at, updated_at)
			VALUES(?,?,?,?,?,?,NULL,?,?)`,
			fileID, ownerID, name, len(payload), digest[:], "text/plain; charset=utf-8", createdAt, createdAt); err != nil {
			return err
		}
		_, err := tx.Exec("UPDATE users SET used_bytes = used_bytes + ? WHERE id = ?", len(payload), ownerID)
		return err
	}); err != nil {
		t.Fatal(err)
	}
	return fileID
}

func bytesPath(t *testing.T, disk *storage.Store, fileID string) string {
	t.Helper()
	path, err := disk.FilePath(fileID)
	if err != nil {
		t.Fatal(err)
	}
	return path
}

func usedBytes(t *testing.T, db *store.Store, ownerID int64) int64 {
	t.Helper()
	var used int64
	if err := db.Reader().QueryRow("SELECT used_bytes FROM users WHERE id = ?", ownerID).Scan(&used); err != nil {
		t.Fatal(err)
	}
	return used
}

func TestListPagination(t *testing.T) {
	ctx := context.Background()
	_, db, disk, service, ownerID := setup(t)
	names := []string{"one", "two", "three", "four", "five"}
	for index, name := range names {
		seed(t, db, disk, ownerID, name, []byte(name), int64(10*(index+1)))
	}

	first, next, err := service.List(ctx, ownerID, "", 2, "", "")
	if err != nil {
		t.Fatal(err)
	}
	if len(first) != 2 || first[0].Name != "five" || first[1].Name != "four" {
		t.Fatalf("unexpected first page: %+v", first)
	}
	if next == "" {
		t.Fatal("expected a next cursor")
	}
	if first[0].Retention != RetentionPersistent || first[0].ExpiresAt != nil {
		t.Fatalf("persistent file reported wrongly: %+v", first[0])
	}
	if len(first[0].SHA256) != 64 {
		t.Fatalf("sha256 should be hex: %q", first[0].SHA256)
	}

	second, next, err := service.List(ctx, ownerID, next, 2, "", "")
	if err != nil {
		t.Fatal(err)
	}
	if len(second) != 2 || second[0].Name != "three" || second[1].Name != "two" {
		t.Fatalf("unexpected second page: %+v", second)
	}
	if next == "" {
		t.Fatal("expected a next cursor")
	}

	third, next, err := service.List(ctx, ownerID, next, 2, "", "")
	if err != nil {
		t.Fatal(err)
	}
	if len(third) != 1 || third[0].Name != "one" {
		t.Fatalf("unexpected third page: %+v", third)
	}
	if next != "" {
		t.Fatalf("expected no next cursor, got %q", next)
	}

	if _, _, err := service.List(ctx, ownerID, "not-a-cursor", 2, "", ""); !errors.Is(err, ErrInput) {
		t.Fatalf("expected ErrInput for a bad cursor, got %v", err)
	}
}

func TestGetIsScopedToOwner(t *testing.T) {
	ctx := context.Background()
	_, db, disk, service, ownerID := setup(t)
	fileID := seed(t, db, disk, ownerID, "private.txt", []byte("secret"), 100)

	item, err := service.Get(ctx, ownerID, fileID)
	if err != nil {
		t.Fatal(err)
	}
	if item.Name != "private.txt" || item.Size != 6 || item.Downloads != 0 {
		t.Fatalf("unexpected file: %+v", item)
	}

	other := int64(999)
	if _, err := service.Get(ctx, other, fileID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("another account must not see the file, got %v", err)
	}
	if _, err := service.Get(ctx, ownerID, "deadbeef"); !errors.Is(err, ErrNotFound) {
		t.Fatalf("expected ErrNotFound for a bad id, got %v", err)
	}
}

func TestUpdateNameAndRetention(t *testing.T) {
	ctx := context.Background()
	_, db, disk, service, ownerID := setup(t)
	fileID := seed(t, db, disk, ownerID, "draft.txt", []byte("data"), 100)

	cleaned := "  final name.txt  "
	persistent := RetentionPersistent
	item, err := service.Update(ctx, ownerID, fileID, &cleaned, &persistent)
	if err != nil {
		t.Fatal(err)
	}
	if item.Name != "final name.txt" {
		t.Fatalf("name was not trimmed: %q", item.Name)
	}
	if item.Retention != RetentionPersistent || item.ExpiresAt != nil {
		t.Fatalf("persistent switch failed: %+v", item)
	}

	temporary := RetentionTemporary
	item, err = service.Update(ctx, ownerID, fileID, nil, &temporary)
	if err != nil {
		t.Fatal(err)
	}
	if item.Retention != RetentionTemporary || item.ExpiresAt == nil {
		t.Fatalf("temporary switch failed: %+v", item)
	}
	if *item.ExpiresAt <= item.CreatedAt {
		t.Fatalf("expiry should move forward: expires_at=%d created_at=%d", *item.ExpiresAt, item.CreatedAt)
	}

	if _, err := service.Update(ctx, ownerID, fileID, nil, nil); !errors.Is(err, ErrInput) {
		t.Fatalf("expected ErrInput for an empty update, got %v", err)
	}
	bogus := "forever"
	if _, err := service.Update(ctx, ownerID, fileID, nil, &bogus); !errors.Is(err, ErrInput) {
		t.Fatalf("expected ErrInput for a bogus retention, got %v", err)
	}
	blank := "   "
	if _, err := service.Update(ctx, ownerID, fileID, &blank, nil); !errors.Is(err, ErrInput) {
		t.Fatalf("expected ErrInput for a blank name, got %v", err)
	}
}

func TestDeleteEnqueuesAndReleasesQuota(t *testing.T) {
	ctx := context.Background()
	_, db, disk, service, ownerID := setup(t)
	fileID := seed(t, db, disk, ownerID, "gone.txt", []byte("0123456789"), 100)
	if usedBytes(t, db, ownerID) != 10 {
		t.Fatalf("quota was not reserved by the seed helper")
	}

	if err := service.Delete(ctx, ownerID, fileID); err != nil {
		t.Fatal(err)
	}
	if _, err := service.Get(ctx, ownerID, fileID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("metadata should be gone, got %v", err)
	}
	if usedBytes(t, db, ownerID) != 0 {
		t.Fatalf("quota was not released")
	}
	var queued int
	if err := db.Reader().QueryRow("SELECT COUNT(*) FROM deletion_queue WHERE file_id = ?", fileID).Scan(&queued); err != nil {
		t.Fatal(err)
	}
	if queued != 1 {
		t.Fatalf("file was not enqueued for deletion")
	}
	// The bytes stay until the maintenance GC runs.
	if _, err := os.Stat(bytesPath(t, disk, fileID)); err != nil {
		t.Fatalf("bytes must survive until the GC runs: %v", err)
	}
	if err := service.Delete(ctx, ownerID, fileID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("expected ErrNotFound on the second delete, got %v", err)
	}
}

func TestOpenServesBytesAndReportsMissingContent(t *testing.T) {
	ctx := context.Background()
	_, db, disk, service, ownerID := setup(t)
	payload := bytes.Repeat([]byte("range"), 64)
	fileID := seed(t, db, disk, ownerID, "ranged.bin", payload, 100)

	item, handle, err := service.Open(ctx, ownerID, fileID)
	if err != nil {
		t.Fatal(err)
	}
	defer handle.Close()
	if item.Size != int64(len(payload)) {
		t.Fatalf("unexpected size: %d", item.Size)
	}
	content, err := io.ReadAll(handle)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(content, payload) {
		t.Fatal("downloaded bytes do not match")
	}

	service.RecordDownload(ctx, ownerID, "192.0.2.1", "192.0.2.1", item, int64(len(payload)), 0)
	total, err := service.DownloadCount(ctx, fileID)
	if err != nil {
		t.Fatal(err)
	}
	if total != 1 {
		t.Fatalf("expected one recorded download, got %d", total)
	}

	if err := os.Remove(bytesPath(t, disk, fileID)); err != nil {
		t.Fatal(err)
	}
	if _, _, err := service.Open(ctx, ownerID, fileID); !errors.Is(err, ErrGone) {
		t.Fatalf("expected ErrGone when the bytes vanish, got %v", err)
	}
}

func TestExpiredFileIsHiddenAndCannotBeResurrected(t *testing.T) {
	_, db, disk, service, ownerID := setup(t)
	ctx := context.Background()
	fileID := seed(t, db, disk, ownerID, "old.txt", []byte("old"), 100)
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.Exec("UPDATE files SET expires_at=? WHERE id=?", time.Now().Add(-time.Minute).Unix(), fileID)
		return err
	}); err != nil {
		t.Fatal(err)
	}
	if _, err := service.Get(ctx, ownerID, fileID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("expired file still visible: %v", err)
	}
	items, _, err := service.List(ctx, ownerID, "", 50, "", "")
	if err != nil {
		t.Fatal(err)
	}
	for _, item := range items {
		if item.ID == fileID {
			t.Fatal("expired file still listed")
		}
	}
	persistent := RetentionPersistent
	if _, err := service.Update(ctx, ownerID, fileID, nil, &persistent); !errors.Is(err, ErrNotFound) {
		t.Fatalf("expired file resurrected: %v", err)
	}
	if _, handle, err := service.Open(ctx, ownerID, fileID); !errors.Is(err, ErrNotFound) {
		if handle != nil {
			handle.Close()
		}
		t.Fatalf("expired file opened: %v", err)
	}
}
