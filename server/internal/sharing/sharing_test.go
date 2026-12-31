//go:build linux

package sharing

import (
	"bytes"
	"context"
	"crypto/sha256"
	"database/sql"
	"errors"
	"io"
	"testing"
	"time"

	"transit/internal/config"
	"transit/internal/storage"
	"transit/internal/store"
)

func setup(t *testing.T) (config.Config, *store.Store, *storage.Store, int64, int64) {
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
		for _, name := range []string{"alice", "bob"} {
			if _, err := tx.Exec(`INSERT INTO users(username, username_key, pw_hash, quota_bytes, created_at)
				VALUES(?, ?, 'hash', 1073741824, 1)`, name, name[:1]+name[1:]); err != nil {
				return err
			}
		}
		return nil
	}); err != nil {
		t.Fatal(err)
	}
	ids := make(map[string]int64, 2)
	for _, name := range []string{"alice", "bob"} {
		var id int64
		if err := db.Reader().QueryRow("SELECT id FROM users WHERE username = ?", name).Scan(&id); err != nil {
			t.Fatal(err)
		}
		ids[name] = id
	}
	return cfg, db, disk, ids["alice"], ids["bob"]
}

// seed stores a real file so downloads have bytes behind them.
func seed(t *testing.T, db *store.Store, disk *storage.Store, ownerID int64, payload []byte, expiresAt *int64) string {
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
		_, err := tx.Exec(`INSERT INTO files(id, owner_id, name, size, sha256, content_type, expires_at, created_at, updated_at)
			VALUES(?,?,?,?,?,?,?,?,?)`,
			fileID, ownerID, "note.txt", len(payload), digest[:], "text/plain; charset=utf-8", expiresAt, 100, 100)
		return err
	}); err != nil {
		t.Fatal(err)
	}
	return fileID
}

func TestPickupLinkLifecycle(t *testing.T) {
	cfg, db, disk, alice, bob := setup(t)
	ctx := context.Background()
	service := New(cfg, db, disk)
	fileID := seed(t, db, disk, alice, []byte("hello world"), nil)

	created, err := service.Create(ctx, alice, fileID, false, "")
	if err != nil {
		t.Fatal(err)
	}
	if len(created.Token) != 32 {
		t.Fatalf("token length = %d, want 32", len(created.Token))
	}
	if created.Code != "" {
		t.Fatal("a link without a code must not carry one")
	}
	if created.URL != cfg.PublicOrigin+"/s/"+created.Token {
		t.Fatalf("url = %q", created.URL)
	}

	info, err := service.Inspect(ctx, bob, created.Token)
	if err != nil {
		t.Fatal(err)
	}
	if !info.Unlocked || info.RequiresCode {
		t.Fatalf("info = %+v, want an open link", info)
	}
	if info.Name != "note.txt" || info.Size != 11 || info.Owner != "alice" {
		t.Fatalf("info = %+v", info)
	}

	target, handle, err := service.Open(ctx, bob, created.Token)
	if err != nil {
		t.Fatal(err)
	}
	data, err := io.ReadAll(handle)
	handle.Close()
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(data, []byte("hello world")) {
		t.Fatalf("content = %q", data)
	}
	if target.File.ID != fileID || target.ShareID != created.ID {
		t.Fatalf("target = %+v", target)
	}

	items, err := service.List(ctx, alice)
	if err != nil {
		t.Fatal(err)
	}
	if len(items) != 1 || items[0].ID != created.ID {
		t.Fatalf("items = %+v", items)
	}
	if second, err := service.List(ctx, bob); err != nil || len(second) != 0 {
		t.Fatalf("other owner sees %d links, err=%v", len(second), err)
	}
}

func TestPickupCodeUnlocksOnce(t *testing.T) {
	cfg, db, disk, alice, bob := setup(t)
	ctx := context.Background()
	service := New(cfg, db, disk)
	fileID := seed(t, db, disk, alice, []byte("secret"), nil)

	created, err := service.Create(ctx, alice, fileID, true, "1h")
	if err != nil {
		t.Fatal(err)
	}
	if len(created.Code) != cfg.Share.PickupCodeLen {
		t.Fatalf("code length = %d, want %d", len(created.Code), cfg.Share.PickupCodeLen)
	}

	info, err := service.Inspect(ctx, bob, created.Token)
	if err != nil {
		t.Fatal(err)
	}
	if info.Unlocked || !info.RequiresCode {
		t.Fatalf("info = %+v, want a locked link", info)
	}
	if info.Name != "" || info.Size != 0 {
		t.Fatalf("a locked link must hide the file: %+v", info)
	}
	if _, _, err := service.Open(ctx, bob, created.Token); !errors.Is(err, ErrNotUnlocked) {
		t.Fatalf("open locked = %v, want ErrNotUnlocked", err)
	}

	if _, err := service.Unlock(ctx, bob, created.Token, "WRONGCODE"); !errors.Is(err, ErrCode) {
		t.Fatalf("wrong code = %v, want ErrCode", err)
	}
	if _, err := service.Unlock(ctx, bob, created.Token, created.Code); err != nil {
		t.Fatal(err)
	}
	info, err = service.Inspect(ctx, bob, created.Token)
	if err != nil {
		t.Fatal(err)
	}
	if !info.Unlocked || info.Name != "note.txt" {
		t.Fatalf("info = %+v, want unlocked", info)
	}

	// Someone else still needs the code.
	if info, err := service.Inspect(ctx, alice, created.Token); err != nil || info.Unlocked {
		t.Fatalf("other viewer inspect: %+v err=%v", info, err)
	}
}

func TestRevokeAndExpiry(t *testing.T) {
	cfg, db, disk, alice, bob := setup(t)
	ctx := context.Background()
	service := New(cfg, db, disk)
	fileID := seed(t, db, disk, alice, []byte("data"), nil)

	created, err := service.Create(ctx, alice, fileID, false, "1h")
	if err != nil {
		t.Fatal(err)
	}
	if err := service.Revoke(ctx, bob, created.ID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("revoke by stranger = %v, want ErrNotFound", err)
	}
	if err := service.Revoke(ctx, alice, created.ID); err != nil {
		t.Fatal(err)
	}
	if _, err := service.Inspect(ctx, bob, created.Token); !errors.Is(err, ErrRevoked) {
		t.Fatalf("inspect revoked = %v, want ErrRevoked", err)
	}
	if err := service.Revoke(ctx, alice, created.ID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("double revoke = %v, want ErrNotFound", err)
	}
	if _, err := service.Inspect(ctx, bob, "notatoken"); !errors.Is(err, ErrNotFound) {
		t.Fatalf("bad token = %v, want ErrNotFound", err)
	}
}

func TestExpiredFileCannotBeShared(t *testing.T) {
	cfg, db, disk, alice, _ := setup(t)
	ctx := context.Background()
	service := New(cfg, db, disk)
	past := time.Now().Add(-time.Hour).Unix()
	fileID := seed(t, db, disk, alice, []byte("old"), &past)

	if _, err := service.Create(ctx, alice, fileID, false, ""); !errors.Is(err, ErrInput) {
		t.Fatalf("share expired file = %v, want ErrInput", err)
	}
}

func TestPublicTimeline(t *testing.T) {
	cfg, db, disk, alice, bob := setup(t)
	ctx := context.Background()
	area := NewPublic(cfg, db, disk)

	first := seed(t, db, disk, alice, []byte("one"), nil)
	if _, err := area.Publish(ctx, bob, first); !errors.Is(err, ErrNotFound) {
		t.Fatalf("publish by stranger = %v, want ErrNotFound", err)
	}
	entry, err := area.Publish(ctx, alice, first)
	if err != nil {
		t.Fatal(err)
	}
	if entry.Owner != "alice" || entry.Size != 3 || entry.SHA256 == "" {
		t.Fatalf("entry = %+v", entry)
	}
	published := entry.PublishedAt

	// Publishing twice keeps the original timeline position.
	again, err := area.Publish(ctx, alice, first)
	if err != nil {
		t.Fatal(err)
	}
	if again.PublishedAt != published {
		t.Fatalf("published_at moved: %d -> %d", published, again.PublishedAt)
	}

	second := seed(t, db, disk, alice, []byte("two"), nil)
	third := seed(t, db, disk, alice, []byte("three"), nil)
	for _, id := range []string{second, third} {
		if _, err := area.Publish(ctx, alice, id); err != nil {
			t.Fatal(err)
		}
	}

	items, next, err := area.List(ctx, "", 2)
	if err != nil {
		t.Fatal(err)
	}
	if len(items) != 2 || next == "" {
		t.Fatalf("first page = %d items, next=%q", len(items), next)
	}
	rest, tail, err := area.List(ctx, next, 2)
	if err != nil {
		t.Fatal(err)
	}
	if len(rest) != 1 || tail != "" {
		t.Fatalf("second page = %d items, next=%q", len(rest), tail)
	}

	seen := map[string]bool{}
	for _, item := range append(items, rest...) {
		seen[item.ID] = true
	}
	if !seen[first] || !seen[second] || !seen[third] {
		t.Fatalf("timeline misses files: %+v", seen)
	}

	file, handle, err := area.Open(ctx, second)
	if err != nil {
		t.Fatal(err)
	}
	defer handle.Close()
	data, err := io.ReadAll(handle)
	if err != nil {
		t.Fatal(err)
	}
	if file.ID != second || !bytes.Equal(data, []byte("two")) {
		t.Fatalf("open = %+v %q", file, data)
	}

	if err := area.Unpublish(ctx, bob, third); !errors.Is(err, ErrNotFound) {
		t.Fatalf("unpublish by stranger = %v, want ErrNotFound", err)
	}
	if err := area.Unpublish(ctx, alice, third); err != nil {
		t.Fatal(err)
	}
	if _, err := area.Get(ctx, third); !errors.Is(err, ErrNotFound) {
		t.Fatalf("get unpublished = %v, want ErrNotFound", err)
	}
}

func TestPublicSkipsExpiredFiles(t *testing.T) {
	cfg, db, disk, alice, _ := setup(t)
	ctx := context.Background()
	area := NewPublic(cfg, db, disk)
	past := time.Now().Add(-time.Hour).Unix()
	fileID := seed(t, db, disk, alice, []byte("gone"), &past)

	if _, err := area.Publish(ctx, alice, fileID); !errors.Is(err, ErrExpired) {
		t.Fatalf("publish expired = %v, want ErrExpired", err)
	}
}

func TestFrozenOwnerHidesPublicAndShares(t *testing.T) {
	cfg, db, disk, alice, bob := setup(t)
	ctx := context.Background()
	shares := New(cfg, db, disk)
	public := NewPublic(cfg, db, disk)
	fileID := seed(t, db, disk, alice, []byte("frozen"), nil)
	created, err := shares.Create(ctx, alice, fileID, false, "")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := public.Publish(ctx, alice, fileID); err != nil {
		t.Fatal(err)
	}
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.Exec("UPDATE users SET status='frozen' WHERE id=?", alice)
		return err
	}); err != nil {
		t.Fatal(err)
	}

	if _, err := shares.Inspect(ctx, bob, created.Token); !errors.Is(err, ErrNotFound) {
		t.Fatalf("frozen owner share inspected: %v", err)
	}
	if _, handle, err := shares.Open(ctx, bob, created.Token); !errors.Is(err, ErrNotFound) {
		if handle != nil {
			handle.Close()
		}
		t.Fatalf("frozen owner share opened: %v", err)
	}
	if _, err := public.Get(ctx, fileID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("frozen owner public entry visible: %v", err)
	}
	items, _, err := public.List(ctx, "", 30)
	if err != nil {
		t.Fatal(err)
	}
	if len(items) != 0 {
		t.Fatalf("frozen owner public entries = %d", len(items))
	}
}
