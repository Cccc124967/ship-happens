//go:build linux

package clipboard

import (
	"context"
	"database/sql"
	"errors"
	"testing"
	"time"

	"transit/internal/store"
)

func TestClipboardRetentionExpiryBoundaryAndPagination(t *testing.T) {
	ctx := context.Background()
	db, err := store.Open(ctx, t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()

	if err := db.Write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.ExecContext(ctx, "INSERT INTO users(id,username,username_key,pw_hash,quota_bytes,created_at) VALUES(1,'alice','ALICE','h',100,1),(2,'bob','BOB','h',100,1)"); err != nil {
			return err
		}
		return nil
	}); err != nil {
		t.Fatal(err)
	}

	svc := New(db)
	now := time.Unix(1798646400, 0)
	svc.now = func() time.Time { return now }

	// 1. All 3 allowed temporary tiers + persistent + legacy omitted.
	c24, err := svc.CreateWithRetention(ctx, 1, "one day", RetentionTemporary, "24h")
	if err != nil || c24.ExpiresAt == nil || *c24.ExpiresAt != c24.CreatedAt+86400 {
		t.Fatalf("24h = %+v err=%v", c24, err)
	}
	c7d, err := svc.CreateWithRetention(ctx, 1, "seven days", RetentionTemporary, "168h")
	if err != nil || c7d.ExpiresAt == nil || *c7d.ExpiresAt != c7d.CreatedAt+604800 {
		t.Fatalf("168h = %+v err=%v", c7d, err)
	}
	c30d, err := svc.CreateWithRetention(ctx, 1, "thirty days", RetentionTemporary, "720h")
	if err != nil || c30d.ExpiresAt == nil || *c30d.ExpiresAt != c30d.CreatedAt+2592000 {
		t.Fatalf("720h = %+v err=%v", c30d, err)
	}
	cPerm, err := svc.CreateWithRetention(ctx, 1, "permanent", RetentionPersistent, "")
	if err != nil || cPerm.ExpiresAt != nil {
		t.Fatalf("persistent = %+v err=%v", cPerm, err)
	}
	cLegacy, err := svc.Create(ctx, 1, "legacy permanent")
	if err != nil || cLegacy.ExpiresAt != nil {
		t.Fatalf("legacy = %+v err=%v", cLegacy, err)
	}

	// 2. Invalid durations/combinations must fail with ErrInput and NOT be stored.
	for _, bad := range []struct{ ret, exp string }{
		{"temporary", ""},
		{"temporary", "1h"},
		{"temporary", "48h"},
		{"temporary", "7d"},
		{"temporary", "-24h"},
		{"persistent", "24h"},
		{"", "24h"},
		{"forever", ""},
	} {
		if _, err := svc.CreateWithRetention(ctx, 1, "bad", bad.ret, bad.exp); !errors.Is(err, ErrInput) {
			t.Fatalf("CreateWithRetention(%q, %q) err = %v, want ErrInput", bad.ret, bad.exp, err)
		}
	}

	// Confirm only the 5 valid entries exist in DB.
	var total int
	if err := db.Reader().QueryRow("SELECT COUNT(*) FROM clipboard_entries WHERE owner_id=1").Scan(&total); err != nil || total != 5 {
		t.Fatalf("db count = %d err=%v, want 5", total, err)
	}

	// Account isolation: bob sees 0 entries and cannot delete alice's entry.
	bobItems, _, err := svc.List(ctx, 2, "", 50)
	if err != nil || len(bobItems) != 0 {
		t.Fatalf("bob list = %+v err=%v", bobItems, err)
	}
	if err := svc.Delete(ctx, 2, c24.ID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("bob delete alice clip = %v, want ErrNotFound", err)
	}

	// 3. One second before 24h expiry -> still visible.
	now = time.Unix(*c24.ExpiresAt-1, 0)
	items, _, err := svc.List(ctx, 1, "", 50)
	if err != nil || len(items) != 5 {
		t.Fatalf("before expiry len=%d err=%v, want 5", len(items), err)
	}

	// 4. Exact expiry boundary -> c24 hidden; pagination across middle-expired entry works cleanly.
	// Insert a second 24h clip in the middle of pagination by advancing past c24 & c7d.
	now = time.Unix(*c7d.ExpiresAt, 0) // Both c24 and c7d are now expired; c30d, cPerm, cLegacy survive!
	var collected []Entry
	cursor := ""
	for i := 0; i < 10; i++ {
		page, next, err := svc.List(ctx, 1, cursor, 2)
		if err != nil {
			t.Fatal(err)
		}
		collected = append(collected, page...)
		if next == "" {
			break
		}
		cursor = next
	}
	if len(collected) != 3 {
		t.Fatalf("paginated active clips = %d, want 3 (%+v)", len(collected), collected)
	}
	for _, it := range collected {
		if it.ID == c24.ID || it.ID == c7d.ID {
			t.Fatalf("expired clip leaked into paginated list: %+v", it)
		}
	}

	// 5. Deleting an expired clip returns ErrNotFound AND purges its row from SQLite.
	if err := svc.Delete(ctx, 1, c24.ID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("delete expired = %v, want ErrNotFound", err)
	}
	var stillThere int
	if err := db.Reader().QueryRow("SELECT COUNT(*) FROM clipboard_entries WHERE id=?", c24.ID).Scan(&stillThere); err != nil || stillThere != 0 {
		t.Fatalf("expired clip should be purged on delete, count=%d err=%v", stillThere, err)
	}
}
