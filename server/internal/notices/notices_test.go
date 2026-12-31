//go:build linux

package notices

import (
	"context"
	"database/sql"
	"errors"
	"testing"

	"transit/internal/store"
)

func setup(t *testing.T) (*store.Store, int64, int64) {
	t.Helper()
	ctx := context.Background()
	db, err := store.Open(ctx, t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { db.Close() })
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		for _, name := range []string{"alice", "bob"} {
			if _, err := tx.Exec(`INSERT INTO users(username, username_key, pw_hash, quota_bytes, created_at)
				VALUES(?, ?, 'hash', 1024, 1)`, name, name[:1]+name[1:]); err != nil {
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
	return db, ids["alice"], ids["bob"]
}

func TestListAndDismiss(t *testing.T) {
	ctx := context.Background()
	db, alice, bob := setup(t)
	service := New(db)

	if err := db.Write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.Exec("INSERT INTO notices(user_id, at, message) VALUES(?,?,?)", alice, 10, "first"); err != nil {
			return err
		}
		_, err := tx.Exec("INSERT INTO notices(user_id, at, message) VALUES(?,?,?)", alice, 20, "second")
		return err
	}); err != nil {
		t.Fatal(err)
	}
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.Exec("INSERT INTO notices(user_id, at, message) VALUES(?,?,?)", bob, 30, "not yours")
		return err
	}); err != nil {
		t.Fatal(err)
	}

	items, err := service.List(ctx, alice, 0)
	if err != nil {
		t.Fatal(err)
	}
	if len(items) != 2 {
		t.Fatalf("items = %d, want 2", len(items))
	}
	if items[0].Message != "second" || items[0].ReadAt != nil {
		t.Fatalf("first item = %+v", items[0])
	}
	if unread, err := service.Unread(ctx, alice); err != nil || unread != 2 {
		t.Fatalf("unread = %d, err = %v", unread, err)
	}

	if err := service.MarkRead(ctx, alice, items[0].ID); err != nil {
		t.Fatal(err)
	}
	if unread, err := service.Unread(ctx, alice); err != nil || unread != 1 {
		t.Fatalf("unread after dismiss = %d, err = %v", unread, err)
	}
	// Dismissing twice is not an error.
	if err := service.MarkRead(ctx, alice, items[0].ID); err != nil {
		t.Fatalf("second dismiss = %v", err)
	}

	var bobNotice int64
	if err := db.Reader().QueryRow("SELECT id FROM notices WHERE user_id = ?", bob).Scan(&bobNotice); err != nil {
		t.Fatal(err)
	}
	if err := service.MarkRead(ctx, alice, bobNotice); !errors.Is(err, ErrNotFound) {
		t.Fatalf("dismiss foreign notice = %v, want ErrNotFound", err)
	}
	if err := service.MarkRead(ctx, alice, 424242); !errors.Is(err, ErrNotFound) {
		t.Fatalf("dismiss missing notice = %v, want ErrNotFound", err)
	}
	if err := service.MarkRead(ctx, alice, 0); !errors.Is(err, ErrNotFound) {
		t.Fatalf("dismiss zero id = %v, want ErrNotFound", err)
	}
}
