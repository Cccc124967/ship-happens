//go:build linux

package maintenance

import (
	"context"
	"database/sql"
	"os"
	"path/filepath"
	"strconv"
	"testing"
	"time"

	"transit/internal/config"
	"transit/internal/storage"
	"transit/internal/store"
)

type fixture struct {
	cfg    config.Config
	db     *store.Store
	disk   *storage.Store
	store  *Store
	owner  int64
	now    time.Time
	backup string
}

func setup(t *testing.T) fixture {
	t.Helper()
	ctx := context.Background()
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
	dir := t.TempDir()
	cfg.DataDir = dir
	cfg.BackupDir = filepath.Join(dir, "backup")
	cfg.Backup.Enabled = true
	cfg.Backup.Keep = 2
	db, err := store.Open(ctx, dir)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { db.Close() })
	disk, err := storage.New(dir)
	if err != nil {
		t.Fatal(err)
	}
	var owner int64
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		result, err := tx.Exec(`INSERT INTO users(username, username_key, pw_hash, quota_bytes, created_at)
			VALUES('alice', 'ALICE', 'hash', 1000, 1)`)
		if err != nil {
			return err
		}
		owner, err = result.LastInsertId()
		return err
	}); err != nil {
		t.Fatal(err)
	}
	now := time.Date(2026, 11, 13, 12, 0, 0, 0, time.UTC)
	service := New(cfg, db, disk)
	service.now = func() time.Time { return now }
	return fixture{cfg: cfg, db: db, disk: disk, store: service, owner: owner, now: now, backup: cfg.BackupDir}
}

func filePath(t *testing.T, disk *storage.Store, id string) string {
	t.Helper()
	path, err := disk.FilePath(id)
	if err != nil {
		t.Fatal(err)
	}
	return path
}

func (f fixture) insertFile(t *testing.T, id string, size int64, expires *int64) {
	t.Helper()
	if err := f.db.Write(context.Background(), func(tx *sql.Tx) error {
		_, err := tx.Exec(`INSERT INTO files(id, owner_id, name, size, sha256, content_type, expires_at, created_at, updated_at)
			VALUES(?,?,?,?,?,?,?,?,?)`, id, f.owner, "x", size, make([]byte, 32), "application/octet-stream", expires, 1, 1)
		return err
	}); err != nil {
		t.Fatal(err)
	}
}

func makeFile(t *testing.T, disk *storage.Store, content string) string {
	t.Helper()
	id, err := storage.NewID()
	if err != nil {
		t.Fatal(err)
	}
	part, err := disk.CreateUpload(id)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := part.WriteString(content); err != nil {
		t.Fatal(err)
	}
	if err := part.Sync(); err != nil {
		t.Fatal(err)
	}
	if err := part.Close(); err != nil {
		t.Fatal(err)
	}
	if err := disk.FinalizeUpload(id, id); err != nil {
		t.Fatal(err)
	}
	return id
}

func (f fixture) usedBytes(t *testing.T) int64 {
	t.Helper()
	var used int64
	if err := f.db.Reader().QueryRow("SELECT used_bytes FROM users WHERE id = ?", f.owner).Scan(&used); err != nil {
		t.Fatal(err)
	}
	return used
}

func (f fixture) setUsed(t *testing.T, value int64) {
	t.Helper()
	if err := f.db.Write(context.Background(), func(tx *sql.Tx) error {
		_, err := tx.Exec("UPDATE users SET used_bytes = ? WHERE id = ?", value, f.owner)
		return err
	}); err != nil {
		t.Fatal(err)
	}
}

func TestCollectExpiresFilesAndUploads(t *testing.T) {
	ctx := context.Background()
	f := setup(t)
	now := f.now.Unix()

	expired := makeFile(t, f.disk, "expired")
	f.insertFile(t, expired, int64(len("expired")), ptr(now-1))
	persistent := makeFile(t, f.disk, "keep me")
	f.insertFile(t, persistent, int64(len("keep me")), nil)
	f.setUsed(t, int64(len("expired")+len("keep me")+3))

	// Pointers at the expiring file: both must disappear with it.
	if err := f.db.Write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.Exec(`INSERT INTO public_posts(file_id, published_at) VALUES(?, ?)`, expired, now-10); err != nil {
			return err
		}
		_, err := tx.Exec(`INSERT INTO shares(token, file_id, created_at, expires_at) VALUES(?, ?, ?, ?)`,
			"0123456789abcdef0123456789abcdef", expired, now-10, now+3600)
		return err
	}); err != nil {
		t.Fatal(err)
	}

	// An abandoned part upload with a reservation.
	partID, err := storage.NewID()
	if err != nil {
		t.Fatal(err)
	}
	part, err := f.disk.CreateUpload(partID)
	if err != nil {
		t.Fatal(err)
	}
	part.WriteString("abc")
	part.Close()
	if err := f.db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.Exec(`INSERT INTO uploads(id, owner_id, name, declared_size, received, created_at, last_active)
			VALUES(?,?,?,?,?,?,?)`, partID, f.owner, "stale.bin", 3, 3, 1, now-100000)
		return err
	}); err != nil {
		t.Fatal(err)
	}

	report, err := f.store.Collect(ctx)
	if err != nil {
		t.Fatal(err)
	}
	if report.Expired != 1 || report.Deleted != 1 || report.Uploads != 1 {
		t.Fatalf("report = %+v", report)
	}

	var rows int
	if err := f.db.Reader().QueryRow("SELECT COUNT(*) FROM files WHERE id = ?", expired).Scan(&rows); err != nil {
		t.Fatal(err)
	}
	if rows != 0 {
		t.Fatal("expired file row still present")
	}
	if _, err := os.Stat(filePath(t, f.disk, expired)); !os.IsNotExist(err) {
		t.Fatalf("expired file still on disk: %v", err)
	}
	partPath, err := f.disk.UploadPath(partID)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(partPath); !os.IsNotExist(err) {
		t.Fatalf("stale part still on disk: %v", err)
	}
	if used := f.usedBytes(t); used != int64(len("keep me")) {
		t.Fatalf("used_bytes = %d, want %d", used, len("keep me"))
	}
	if _, err := os.Stat(filePath(t, f.disk, persistent)); err != nil {
		t.Fatalf("persistent file vanished: %v", err)
	}

	for _, table := range []string{"public_posts", "shares"} {
		var count int
		if err := f.db.Reader().QueryRow("SELECT COUNT(*) FROM " + table).Scan(&count); err != nil {
			t.Fatal(err)
		}
		if count != 0 {
			t.Fatalf("%s kept %d row(s) for the expired file", table, count)
		}
	}
}

func TestCollectPrunesOldTransfers(t *testing.T) {
	ctx := context.Background()
	f := setup(t)
	if err := f.db.Write(ctx, func(tx *sql.Tx) error {
		for _, at := range []int64{1, f.now.Unix()} {
			if _, err := tx.Exec(`INSERT INTO transfers(at, user_id, ip, ip_key, kind, declared, actual, duration_ms, result)
				VALUES(?,?,?,?,?,?,?,?,?)`,
				at, f.owner, "127.0.0.1", "127.0.0.1", "download", 0, 0, 0, "done"); err != nil {
				return err
			}
		}
		return nil
	}); err != nil {
		t.Fatal(err)
	}
	report, err := f.store.Collect(ctx)
	if err != nil {
		t.Fatal(err)
	}
	if report.Pruned != 1 {
		t.Fatalf("pruned = %d, want 1", report.Pruned)
	}
}

func TestBackupKeepsNewestSnapshots(t *testing.T) {
	ctx := context.Background()
	f := setup(t)
	for index := 0; index < 3; index++ {
		moment := f.now.Add(time.Duration(index) * 24 * time.Hour)
		f.store.now = func() time.Time { return moment }
		path, err := f.store.Backup(ctx)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := os.Stat(path); err != nil {
			t.Fatalf("backup %q missing: %v", path, err)
		}
	}
	entries, err := os.ReadDir(f.backup)
	if err != nil {
		t.Fatal(err)
	}
	if len(entries) != 2 {
		t.Fatalf("kept %d backups, want 2", len(entries))
	}
	snapshot, err := sql.Open("sqlite", filepath.Join(f.backup, entries[len(entries)-1].Name()))
	if err != nil {
		t.Fatal(err)
	}
	defer snapshot.Close()
	var count int
	if err := snapshot.QueryRow("SELECT COUNT(*) FROM users").Scan(&count); err != nil {
		t.Fatal(err)
	}
	if count != 1 {
		t.Fatalf("snapshot users = %d", count)
	}
}

func TestFsckReportsAndQuarantinesOrphans(t *testing.T) {
	ctx := context.Background()
	f := setup(t)

	healthy := makeFile(t, f.disk, "healthy")
	f.insertFile(t, healthy, int64(len("healthy")), nil)

	orphan := makeFile(t, f.disk, "nobody knows")
	missing := "0123456789abcdef0123456789abcdef"
	f.insertFile(t, missing, 9, nil)

	mismatched := makeFile(t, f.disk, "12345")
	f.insertFile(t, mismatched, 99, nil)

	report, err := f.store.Fsck(ctx, false)
	if err != nil {
		t.Fatal(err)
	}
	if report.Orphans != 1 || report.Missing != 1 || report.Mismatched != 1 || report.Quarantined != 0 {
		t.Fatalf("report = %+v", report)
	}
	if _, err := os.Stat(filePath(t, f.disk, orphan)); err != nil {
		t.Fatalf("dry run moved the orphan: %v", err)
	}

	applied, err := f.store.Fsck(ctx, true)
	if err != nil {
		t.Fatal(err)
	}
	if applied.Quarantined != 1 {
		t.Fatalf("quarantined = %d", applied.Quarantined)
	}
	if _, err := os.Stat(filePath(t, f.disk, orphan)); !os.IsNotExist(err) {
		t.Fatalf("orphan still in place: %v", err)
	}
	if _, err := os.Stat(filepath.Join(f.disk.Root(), "quarantine")); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filePath(t, f.disk, healthy)); err != nil {
		t.Fatalf("healthy file moved: %v", err)
	}
}

func TestPruneQuarantine(t *testing.T) {
	ctx := context.Background()
	f := setup(t)
	quarantine := filepath.Join(f.disk.Root(), "quarantine")
	stale := filepath.Join(quarantine,
		"0123456789abcdef0123456789abcdef."+strconv.FormatInt(f.now.Add(-8*24*time.Hour).Unix(), 10))
	fresh := filepath.Join(quarantine,
		"fedcba9876543210fedcba9876543210."+strconv.FormatInt(f.now.Unix(), 10))
	for _, path := range []string{stale, fresh} {
		if err := os.WriteFile(path, []byte("x"), 0o600); err != nil {
			t.Fatal(err)
		}
	}
	report, err := f.store.Collect(ctx)
	if err != nil {
		t.Fatal(err)
	}
	if report.Quarantined != 1 {
		t.Fatalf("quarantined = %d, want 1", report.Quarantined)
	}
	if _, err := os.Stat(stale); !os.IsNotExist(err) {
		t.Fatal("stale quarantine entry survived")
	}
	if _, err := os.Stat(fresh); err != nil {
		t.Fatal("fresh quarantine entry removed")
	}
}

func ptr(value int64) *int64 { return &value }
