package auth

import (
	"context"
	"database/sql"
	"errors"
	"strings"
	"sync"
	"testing"
	"time"

	"transit/internal/config"
	"transit/internal/store"
)

const testPassword = "original-password-123"
const newPassword = "replacement-password-456"

func setup(t *testing.T) (*Service, *store.Store) {
	t.Helper()
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
	db, err := store.Open(context.Background(), t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { db.Close() })
	service, err := New(db, cfg)
	if err != nil {
		t.Fatal(err)
	}
	return service, db
}

func register(t *testing.T, s *Service, name string) User {
	t.Helper()
	code, err := s.NewInvite(context.Background(), s.cfg.Codes.InviteTTL.Duration)
	if err != nil {
		t.Fatal(err)
	}
	user, err := s.Register(context.Background(), name, testPassword, code)
	if err != nil {
		t.Fatal(err)
	}
	return user
}

func login(t *testing.T, s *Service, name string) Login {
	t.Helper()
	result, err := s.Login(context.Background(), name, testPassword, "")
	if err != nil {
		t.Fatal(err)
	}
	return result
}

func TestInvitationConcurrencyRollbackAndExpiry(t *testing.T) {
	s, _ := setup(t)
	ctx := context.Background()
	code, err := s.NewInvite(ctx, 7*24*time.Hour)
	if err != nil {
		t.Fatal(err)
	}
	var wait sync.WaitGroup
	outcomes := make(chan error, 2)
	for _, name := range []string{"Alice", "Bob"} {
		wait.Add(1)
		go func(name string) {
			defer wait.Done()
			_, err := s.Register(ctx, name, testPassword, code)
			outcomes <- err
		}(name)
	}
	wait.Wait()
	close(outcomes)
	success, used := 0, 0
	for err := range outcomes {
		if err == nil {
			success++
		} else if errors.Is(err, ErrCode) {
			used++
		} else {
			t.Fatal(err)
		}
	}
	if success != 1 || used != 1 {
		t.Fatalf("success=%d used=%d", success, used)
	}
	register(t, s, "Existing")
	duplicate, err := s.NewInvite(ctx, time.Hour)
	if err != nil {
		t.Fatal(err)
	}
	if _, err = s.Register(ctx, "EXISTING", testPassword, duplicate); !errors.Is(err, ErrUsername) {
		t.Fatalf("duplicate: %v", err)
	}
	if _, err = s.Register(ctx, "Different", testPassword, duplicate); err != nil {
		t.Fatalf("invitation lost on rollback: %v", err)
	}
	expired, err := s.NewInvite(ctx, 7*24*time.Hour)
	if err != nil {
		t.Fatal(err)
	}
	later := time.Now().Add(7*24*time.Hour + time.Second)
	s.now = func() time.Time { return later }
	if _, err = s.Register(ctx, "TooLate", testPassword, expired); !errors.Is(err, ErrCode) {
		t.Fatalf("expiry: %v", err)
	}
}

func TestSessionsPasswordsAndReset(t *testing.T) {
	s, db := setup(t)
	ctx := context.Background()
	user := register(t, s, "Alice")
	first := login(t, s, "aLiCe")
	second := login(t, s, "Alice")
	rotated, err := s.Login(ctx, "Alice", testPassword, first.Token)
	if err != nil {
		t.Fatal(err)
	}
	if _, _, err = s.Authenticate(ctx, first.Token); !errors.Is(err, ErrSession) {
		t.Fatalf("rotation: %v", err)
	}
	if _, _, err = s.Authenticate(ctx, second.Token); err != nil {
		t.Fatal(err)
	}
	var hash string
	var stored []byte
	if err = db.Reader().QueryRow("SELECT pw_hash FROM users WHERE id=?", user.ID).Scan(&hash); err != nil {
		t.Fatal(err)
	}
	if !strings.HasPrefix(hash, "$argon2id$v=19$m=65536,t=3,p=4$") || strings.Contains(hash, testPassword) {
		t.Fatal("invalid password storage")
	}
	if err = db.Reader().QueryRow("SELECT token_hash FROM sessions WHERE token_hash=?", tokenHash(rotated.Token)).Scan(&stored); err != nil {
		t.Fatal(err)
	}
	if len(stored) != 32 || string(stored) == rotated.Token {
		t.Fatal("raw token persisted")
	}
	if err = s.ChangePassword(ctx, rotated.Token, "wrong", newPassword); !errors.Is(err, ErrCredentials) {
		t.Fatal(err)
	}
	if err = s.ChangePassword(ctx, rotated.Token, testPassword, newPassword); err != nil {
		t.Fatal(err)
	}
	if _, _, err = s.Authenticate(ctx, second.Token); !errors.Is(err, ErrSession) {
		t.Fatalf("other session survived change: %v", err)
	}
	if _, _, err = s.Authenticate(ctx, rotated.Token); err != nil {
		t.Fatal(err)
	}
	if _, err = s.Login(ctx, "Alice", testPassword, ""); !errors.Is(err, ErrCredentials) {
		t.Fatalf("old password: %v", err)
	}
	reset, err := s.NewReset(ctx, "Alice")
	if err != nil {
		t.Fatal(err)
	}
	if err = s.ResetPassword(ctx, "Alice", reset, testPassword); err != nil {
		t.Fatal(err)
	}
	if err = s.ResetPassword(ctx, "Alice", reset, newPassword); !errors.Is(err, ErrCode) {
		t.Fatalf("reset reuse: %v", err)
	}
	if _, _, err = s.Authenticate(ctx, rotated.Token); !errors.Is(err, ErrSession) {
		t.Fatalf("reset failed to revoke: %v", err)
	}
	fresh := login(t, s, "Alice")
	if err = s.Logout(ctx, fresh.Token); err != nil {
		t.Fatal(err)
	}
	if _, _, err = s.Authenticate(ctx, fresh.Token); !errors.Is(err, ErrSession) {
		t.Fatalf("logout: %v", err)
	}
	reset, err = s.NewReset(ctx, "Alice")
	if err != nil {
		t.Fatal(err)
	}
	later := time.Now().Add(24*time.Hour + time.Second)
	s.now = func() time.Time { return later }
	if err = s.ResetPassword(ctx, "Alice", reset, newPassword); !errors.Is(err, ErrCode) {
		t.Fatalf("expired reset: %v", err)
	}
}

func TestFrozenAccountsAndSessionExpiry(t *testing.T) {
	s, db := setup(t)
	ctx := context.Background()
	user := register(t, s, "Frozen")
	session := login(t, s, "Frozen")
	err := db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.Exec("UPDATE users SET status='frozen',frozen_reason='review required' WHERE id=?", user.ID)
		return err
	})
	if err != nil {
		t.Fatal(err)
	}
	if _, _, err = s.Authenticate(ctx, session.Token); !errors.Is(err, ErrSession) {
		t.Fatalf("frozen session: %v", err)
	}
	if _, err = s.Login(ctx, "Frozen", "wrong", ""); !errors.Is(err, ErrCredentials) {
		t.Fatalf("reason disclosed to wrong password: %v", err)
	}
	if _, err = s.Login(ctx, "Unknown", "wrong", ""); !errors.Is(err, ErrCredentials) {
		t.Fatalf("unknown username: %v", err)
	}
	_, err = s.Login(ctx, "Frozen", testPassword, "")
	var frozen *FrozenError
	if !errors.As(err, &frozen) || frozen.Reason != "review required" {
		t.Fatalf("frozen login: %v", err)
	}
	register(t, s, "Active")
	session = login(t, s, "Active")
	later := time.Unix(session.ExpiresAt, 0)
	s.now = func() time.Time { return later }
	if _, _, err = s.Authenticate(ctx, session.Token); !errors.Is(err, ErrSession) {
		t.Fatalf("expired session: %v", err)
	}
}

func TestUnicodeUsernameAndSessionOwnership(t *testing.T) {
	s, _ := setup(t)
	ctx := context.Background()
	register(t, s, "Σigma")
	first := login(t, s, "ςIGMA")
	register(t, s, "Other")
	other := login(t, s, "Other")
	_, session, err := s.Authenticate(ctx, other.Token)
	if err != nil {
		t.Fatal(err)
	}
	if err = s.RevokeSession(ctx, first.Token, session.ID); err != nil {
		t.Fatal(err)
	}
	if _, _, err = s.Authenticate(ctx, other.Token); err != nil {
		t.Fatal("another account revoked session")
	}
	if err = s.RevokeSession(ctx, other.Token, session.ID); err != nil {
		t.Fatal(err)
	}
	if _, _, err = s.Authenticate(ctx, other.Token); !errors.Is(err, ErrSession) {
		t.Fatal("own session still valid")
	}
}

func TestThumbnailPreferenceIsAccountWide(t *testing.T) {
	service, _ := setup(t)
	register(t, service, "cover-toggle")
	session := login(t, service, "cover-toggle")
	if !session.User.Thumbnails {
		t.Fatal("covers must default to on")
	}
	user, err := service.SetThumbnails(context.Background(), session.Token, false)
	if err != nil {
		t.Fatal(err)
	}
	if user.Thumbnails {
		t.Fatal("update did not apply")
	}
	current, _, err := service.Authenticate(context.Background(), session.Token)
	if err != nil {
		t.Fatal(err)
	}
	if current.Thumbnails {
		t.Fatal("preference was not persisted")
	}
	if again := login(t, service, "cover-toggle"); again.User.Thumbnails {
		t.Fatal("login ignored the stored preference")
	}
}
