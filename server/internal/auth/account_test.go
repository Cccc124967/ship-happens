//go:build linux

package auth

import (
	"context"
	"crypto/sha256"
	"database/sql"
	"errors"
	"testing"
	"time"

	"transit/internal/config"
	"transit/internal/store"
)

func TestDeleteAccountRemovesEverything(t *testing.T) {
	ctx := context.Background()
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
	db, err := store.Open(ctx, t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { db.Close() })
	service, err := New(db, cfg)
	if err != nil {
		t.Fatal(err)
	}

	invite, err := service.NewInvite(ctx, time.Hour)
	if err != nil {
		t.Fatal(err)
	}
	user, err := service.Register(ctx, "alice", "test-password-123", invite)
	if err != nil {
		t.Fatal(err)
	}
	login, err := service.Login(ctx, "alice", "test-password-123", "")
	if err != nil {
		t.Fatal(err)
	}

	digest := sha256.Sum256([]byte("payload"))
	fileID := "0123456789abcdef0123456789abcdef"
	uploadID := "fedcba9876543210fedcba9876543210"
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.Exec(`INSERT INTO files(id, owner_id, name, size, sha256, content_type, created_at, updated_at)
			VALUES(?,?,?,?,?,?,?,?)`, fileID, user.ID, "a.txt", 7, digest[:], "text/plain", 1, 1); err != nil {
			return err
		}
		if _, err := tx.Exec(`INSERT INTO uploads(id, owner_id, name, declared_size, created_at, last_active)
			VALUES(?,?,?,?,?,?)`, uploadID, user.ID, "b.txt", 9, 1, 1); err != nil {
			return err
		}
		_, err := tx.Exec(`INSERT INTO notices(user_id, at, message) VALUES(?,?,?)`, user.ID, 1, "frozen by root")
		return err
	}); err != nil {
		t.Fatal(err)
	}

	if _, _, err := service.DeleteAccount(ctx, user.ID, "wrong-password-123"); !errors.Is(err, ErrCredentials) {
		t.Fatalf("wrong password = %v, want ErrCredentials", err)
	}

	fileIDs, uploadIDs, err := service.DeleteAccount(ctx, user.ID, "test-password-123")
	if err != nil {
		t.Fatal(err)
	}
	if len(fileIDs) != 1 || fileIDs[0] != fileID {
		t.Fatalf("file ids = %v", fileIDs)
	}
	if len(uploadIDs) != 1 || uploadIDs[0] != uploadID {
		t.Fatalf("upload ids = %v", uploadIDs)
	}

	count := func(query string, args ...any) int {
		t.Helper()
		var value int
		if err := db.Reader().QueryRow(query, args...).Scan(&value); err != nil {
			t.Fatal(err)
		}
		return value
	}
	if got := count("SELECT COUNT(*) FROM users WHERE id = ?", user.ID); got != 0 {
		t.Fatalf("users left = %d", got)
	}
	if got := count("SELECT COUNT(*) FROM sessions WHERE user_id = ?", user.ID); got != 0 {
		t.Fatalf("sessions left = %d", got)
	}
	if got := count("SELECT COUNT(*) FROM files WHERE owner_id = ?", user.ID); got != 0 {
		t.Fatalf("files left = %d", got)
	}
	if got := count("SELECT COUNT(*) FROM uploads WHERE owner_id = ?", user.ID); got != 0 {
		t.Fatalf("uploads left = %d", got)
	}
	if got := count("SELECT COUNT(*) FROM notices WHERE user_id = ?", user.ID); got != 0 {
		t.Fatalf("notices left = %d", got)
	}
	if got := count("SELECT COUNT(*) FROM deletion_queue WHERE file_id = ? AND reason = 'account deletion'", fileID); got != 1 {
		t.Fatalf("deletion queue rows = %d", got)
	}
	if _, _, err := service.Authenticate(ctx, login.Token); !errors.Is(err, ErrSession) {
		t.Fatalf("session after deletion = %v, want ErrSession", err)
	}

	// The account is gone for good.
	if _, _, err := service.DeleteAccount(ctx, user.ID, "test-password-123"); !errors.Is(err, ErrSession) {
		t.Fatalf("second delete = %v, want ErrSession", err)
	}
}
