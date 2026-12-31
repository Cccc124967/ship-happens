//go:build linux

package clipboard

import (
	"context"
	"database/sql"
	"errors"
	"strings"
	"testing"

	"transit/internal/storage"
	"transit/internal/store"
)

func setup(t *testing.T) (*Service, int64, int64) {
	t.Helper()
	ctx := context.Background()
	db, err := store.Open(ctx, t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { db.Close() })
	var alice, bob int64
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		result, err := tx.Exec(`INSERT INTO users(username, username_key, pw_hash, quota_bytes, created_at)
			VALUES('alice', 'ALICE', 'hash', 1073741824, 1)`)
		if err != nil {
			return err
		}
		alice, _ = result.LastInsertId()
		result, err = tx.Exec(`INSERT INTO users(username, username_key, pw_hash, quota_bytes, created_at)
			VALUES('bob', 'BOB', 'hash', 1073741824, 1)`)
		if err != nil {
			return err
		}
		bob, _ = result.LastInsertId()
		return nil
	}); err != nil {
		t.Fatal(err)
	}
	return New(db), alice, bob
}

func TestCreateKeepsContentAndListsNewestFirst(t *testing.T) {
	service, alice, _ := setup(t)
	ctx := context.Background()

	first, err := service.Create(ctx, alice, "  secret token  ")
	if err != nil {
		t.Fatal(err)
	}
	if first.Content != "  secret token  " {
		t.Fatalf("content changed: %q", first.Content)
	}
	if !storage.ValidID(first.ID) {
		t.Fatalf("bad id %q", first.ID)
	}
	second, err := service.Create(ctx, alice, "second")
	if err != nil {
		t.Fatal(err)
	}

	items, next, err := service.List(ctx, alice, "", 10)
	if err != nil {
		t.Fatal(err)
	}
	if next != "" {
		t.Fatalf("unexpected cursor %q", next)
	}
	if len(items) != 2 || items[0].ID != second.ID || items[1].ID != first.ID {
		t.Fatalf("unexpected order: %+v", items)
	}
}

func TestListPaginatesWithCursor(t *testing.T) {
	service, alice, _ := setup(t)
	ctx := context.Background()
	var ids []string
	for i := 0; i < 5; i++ {
		entry, err := service.Create(ctx, alice, "row")
		if err != nil {
			t.Fatal(err)
		}
		ids = append(ids, entry.ID)
	}

	page, cursor, err := service.List(ctx, alice, "", 2)
	if err != nil {
		t.Fatal(err)
	}
	if len(page) != 2 || page[0].ID != ids[4] || page[1].ID != ids[3] || cursor == "" {
		t.Fatalf("bad first page: %+v %q", page, cursor)
	}
	page, _, err = service.List(ctx, alice, cursor, 2)
	if err != nil {
		t.Fatal(err)
	}
	if len(page) != 2 || page[0].ID != ids[2] || page[1].ID != ids[1] {
		t.Fatalf("bad second page: %+v", page)
	}
	if _, _, err := service.List(ctx, alice, "not-a-cursor", 2); !errors.Is(err, ErrInput) {
		t.Fatalf("expected ErrInput, got %v", err)
	}
}

func TestDeleteIsOwnerScopedAndIdempotentReport(t *testing.T) {
	service, alice, bob := setup(t)
	ctx := context.Background()
	entry, err := service.Create(ctx, alice, "delete me")
	if err != nil {
		t.Fatal(err)
	}
	if err := service.Delete(ctx, bob, entry.ID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("expected ErrNotFound for another owner, got %v", err)
	}
	if err := service.Delete(ctx, alice, entry.ID); err != nil {
		t.Fatal(err)
	}
	if err := service.Delete(ctx, alice, entry.ID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("expected ErrNotFound for repeat delete, got %v", err)
	}
	items, _, err := service.List(ctx, alice, "", 10)
	if err != nil {
		t.Fatal(err)
	}
	if len(items) != 0 {
		t.Fatalf("entry survived delete: %+v", items)
	}
}

func TestCreateRejectsInvalidContent(t *testing.T) {
	service, alice, _ := setup(t)
	ctx := context.Background()
	for _, content := range []string{"", "   \n\t ", strings.Repeat("a", MaxBytes+1), "with\x00nul"} {
		if _, err := service.Create(ctx, alice, content); !errors.Is(err, ErrInput) {
			t.Fatalf("expected ErrInput for %q, got %v", content, err)
		}
	}
	if _, err := service.Create(ctx, alice, strings.Repeat("a", MaxBytes)); err != nil {
		t.Fatalf("maximum size must be accepted: %v", err)
	}
}
