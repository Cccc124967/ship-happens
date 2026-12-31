//go:build linux

package maintenance

import (
	"context"
	"database/sql"
	"testing"
	"time"

	"transit/internal/config"
	"transit/internal/events"
	"transit/internal/storage"
	"transit/internal/store"
)

func TestCollectDestroysExpiredClipsAndNotifiesSSE(t *testing.T) {
	ctx := context.Background()
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
	dir := t.TempDir()
	db, err := store.Open(ctx, dir)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	disk, err := storage.New(dir)
	if err != nil {
		t.Fatal(err)
	}

	now := time.Unix(1798646400, 0)
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.ExecContext(ctx, "INSERT INTO users(id,username,username_key,pw_hash,quota_bytes,created_at) VALUES(1,'alice','ALICE','h',100,1)"); err != nil {
			return err
		}
		// One expired, one active temporary, one permanent.
		for _, q := range []string{
			"INSERT INTO clipboard_entries(id,owner_id,content,created_at,expires_at) VALUES('00000000000000000000000000000001',1,'secret-expired',1798560000,1798646400)",
			"INSERT INTO clipboard_entries(id,owner_id,content,created_at,expires_at) VALUES('00000000000000000000000000000002',1,'active-temp',1798646400,1798732800)",
			"INSERT INTO clipboard_entries(id,owner_id,content,created_at,expires_at) VALUES('00000000000000000000000000000003',1,'permanent-text',1798560000,NULL)",
		} {
			if _, err := tx.ExecContext(ctx, q); err != nil {
				return err
			}
		}
		return nil
	}); err != nil {
		t.Fatal(err)
	}

	hub := events.New()
	sub, unsub, ok := hub.Subscribe(1)
	if !ok {
		t.Fatal("subscribe failed")
	}
	defer unsub()

	hk := New(cfg, db, disk).WithEvents(hub)
	hk.now = func() time.Time { return now }

	report, err := hk.Collect(ctx)
	if err != nil {
		t.Fatal(err)
	}
	if report.Clips != 1 {
		t.Fatalf("report.Clips = %d, want 1", report.Clips)
	}

	select {
	case <-sub:
	case <-time.After(time.Second):
		t.Fatal("expected SSE change notification for expired clip")
	}

	var remaining int
	if err := db.Reader().QueryRow("SELECT COUNT(*) FROM clipboard_entries").Scan(&remaining); err != nil || remaining != 2 {
		t.Fatalf("remaining clips = %d err=%v, want 2", remaining, err)
	}
	var expiredExists int
	if err := db.Reader().QueryRow("SELECT COUNT(*) FROM clipboard_entries WHERE id='00000000000000000000000000000001'").Scan(&expiredExists); err != nil || expiredExists != 0 {
		t.Fatalf("expired plaintext still in DB: %d", expiredExists)
	}
}
