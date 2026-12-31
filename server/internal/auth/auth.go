// Package auth implements account credentials and revocable database sessions.
package auth

import (
	"context"
	"crypto/sha256"
	"database/sql"
	"errors"
	"fmt"
	"strings"
	"time"
	"unicode"
	"unicode/utf8"

	"modernc.org/sqlite"
	"transit/internal/config"
	"transit/internal/store"
)

var (
	ErrCredentials = errors.New("invalid username or password")
	ErrSession     = errors.New("authentication required")
	ErrCode        = errors.New("invalid or expired one-time code")
	ErrUsername    = errors.New("username is already registered")
	ErrInput       = errors.New("invalid account input")
)

type FrozenError struct{ Reason string }

func (e *FrozenError) Error() string { return "account frozen: " + e.Reason }

type BannedError struct{ Reason string }

func (e *BannedError) Error() string { return "account banned: " + e.Reason }

type User struct {
	ID               int64  `json:"id"`
	Username         string `json:"username"`
	Role             string `json:"role"`
	CreatedAt        int64  `json:"created_at"`
	QuotaBytes       int64  `json:"quota_bytes"`
	UsedBytes        int64  `json:"used_bytes"`
	UnreadNotices    int    `json:"unread_notices"`
	Thumbnails       bool   `json:"thumbnails"`
	UploadLimitBPS   int64  `json:"upload_limit_bps"`
	DownloadLimitBPS int64  `json:"download_limit_bps"`
}

type Session struct {
	ID        string `json:"id"`
	UserID    int64  `json:"-"`
	CreatedAt int64  `json:"created_at"`
	ExpiresAt int64  `json:"expires_at"`
	LastSeen  int64  `json:"last_seen"`
	Current   bool   `json:"current"`
}

type Login struct {
	Token       string  `json:"token"`
	ExpiresAt   int64   `json:"expires_at"`
	User        User    `json:"user"`
	KickedUsers []int64 `json:"-"`
}

type Service struct {
	db            *store.Store
	cfg           config.Config
	dummyHash     string
	passwordSlots chan struct{}
	now           func() time.Time
}

func New(db *store.Store, cfg config.Config) (*Service, error) {
	secret, err := randomToken(32)
	if err != nil {
		return nil, err
	}
	dummy, err := hashPassword(secret)
	if err != nil {
		return nil, err
	}
	return &Service{db: db, cfg: cfg, dummyHash: dummy, passwordSlots: make(chan struct{}, 2), now: time.Now}, nil
}

// Password work has a bounded memory footprint and waiting requests honor cancellation.
func (s *Service) passwordWork(ctx context.Context, fn func() error) error {
	select {
	case s.passwordSlots <- struct{}{}:
		defer func() { <-s.passwordSlots }()
		return fn()
	case <-ctx.Done():
		return ctx.Err()
	}
}

func UsernameKey(name string) string {
	return strings.Map(func(r rune) rune {
		lowest := r
		for next := unicode.SimpleFold(r); next != r; next = unicode.SimpleFold(next) {
			if next < lowest {
				lowest = next
			}
		}
		return lowest
	}, name)
}

func validateUsername(name string) error {
	if !utf8.ValidString(name) || utf8.RuneCountInString(name) < 3 || utf8.RuneCountInString(name) > 32 {
		return fmt.Errorf("%w: username must contain 3 to 32 characters", ErrInput)
	}

	return nil
}

func (s *Service) validatePassword(password string) error {
	if !utf8.ValidString(password) || utf8.RuneCountInString(password) < s.cfg.Auth.PasswordMinLen {
		return fmt.Errorf("%w: password must contain at least %d characters", ErrInput, s.cfg.Auth.PasswordMinLen)
	}
	return nil
}

func tokenHash(token string) []byte {
	hash := sha256.Sum256([]byte(token))
	return hash[:]
}

func (s *Service) Register(ctx context.Context, username, password, invite string) (User, error) {
	if err := validateUsername(username); err != nil {
		return User{}, err
	}
	if err := s.validatePassword(password); err != nil {
		return User{}, err
	}
	var valid int
	err := s.db.Reader().QueryRowContext(ctx,
		"SELECT 1 FROM onetime_codes WHERE code_hash=? AND kind='invite' AND used_at IS NULL AND revoked_at IS NULL AND expires_at>?",
		tokenHash(invite), s.now().Unix()).Scan(&valid)
	if errors.Is(err, sql.ErrNoRows) {
		return User{}, ErrCode
	}
	if err != nil {
		return User{}, err
	}
	var hash string
	err = s.passwordWork(ctx, func() error {
		var err error
		hash, err = hashPassword(password)
		return err
	})
	if err != nil {
		return User{}, err
	}
	user := User{Username: username, Role: "user", QuotaBytes: s.cfg.Quota.DefaultBytes, Thumbnails: true}
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		now := s.now().Unix()
		result, err := tx.ExecContext(ctx, "UPDATE onetime_codes SET used_at=? WHERE code_hash=? AND kind='invite' AND used_at IS NULL AND revoked_at IS NULL AND expires_at>?",
			now, tokenHash(invite), now)
		if err != nil {
			return err
		}
		rows, err := result.RowsAffected()
		if err != nil {
			return err
		}
		if rows != 1 {
			return ErrCode
		}
		result, err = tx.ExecContext(ctx, "INSERT INTO users(username,username_key,pw_hash,quota_bytes,created_at) VALUES(?,?,?,?,?)",
			username, UsernameKey(username), hash, user.QuotaBytes, now)
		if err != nil {
			var sqliteErr *sqlite.Error
			if errors.As(err, &sqliteErr) && sqliteErr.Code() == 2067 {
				return ErrUsername
			}
			return err
		}
		user.CreatedAt = now
		user.ID, err = result.LastInsertId()
		return err
	})
	return user, err
}

type credentials struct {
	ID       int64
	Hash     string
	Status   string
	LockKind string
	Reason   string
	Role     string
}

func (s *Service) credentials(ctx context.Context, key string) (credentials, error) {
	var user credentials
	err := s.db.Reader().QueryRowContext(ctx, "SELECT id,pw_hash,status,COALESCE(frozen_reason,'') FROM users WHERE username_key=?", key).
		Scan(&user.ID, &user.Hash, &user.Status, &user.Reason)
	return user, err
}

func (s *Service) Login(ctx context.Context, username, password, previousToken string) (Login, error) {
	user, err := s.credentials(ctx, UsernameKey(username))
	if err != nil && !errors.Is(err, sql.ErrNoRows) {
		return Login{}, err
	}
	hash := user.Hash
	if errors.Is(err, sql.ErrNoRows) {
		hash = s.dummyHash
	}
	err = s.passwordWork(ctx, func() error {
		if !verifyPassword(hash, password) || user.ID == 0 {
			return ErrCredentials
		}
		return nil
	})
	if err != nil {
		return Login{}, err
	}
	token, err := randomToken(32)
	if err != nil {
		return Login{}, err
	}
	id, err := randomToken(16)
	if err != nil {
		return Login{}, err
	}
	login := Login{Token: token}
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		var current credentials
		err := tx.QueryRowContext(ctx, "SELECT pw_hash,status,COALESCE(lock_kind,''),COALESCE(frozen_reason,''),role FROM users WHERE id=?", user.ID).
			Scan(&current.Hash, &current.Status, &current.LockKind, &current.Reason, &current.Role)
		if errors.Is(err, sql.ErrNoRows) {
			return ErrCredentials
		}
		if err != nil {
			return err
		}
		if current.Hash != user.Hash {
			return ErrCredentials
		}
		if current.Status == "frozen" {
			if current.LockKind == "banned" {
				return &BannedError{current.Reason}
			}
			return &FrozenError{current.Reason}
		}
		now := s.now()
		login.ExpiresAt = now.Add(s.cfg.Auth.SessionTTL.Duration).Unix()
		if current.Role == "admin" {
			// Enforce the single-active-admin-session invariant across all admin accounts.
			rows, qerr := tx.QueryContext(ctx,
				"SELECT DISTINCT s.user_id FROM sessions s JOIN users u ON u.id=s.user_id WHERE u.role='admin' AND s.expires_at>?",
				now.Unix())
			if qerr != nil {
				return qerr
			}
			var kicked []int64
			for rows.Next() {
				var uid int64
				if err := rows.Scan(&uid); err != nil {
					rows.Close()
					return err
				}
				kicked = append(kicked, uid)
			}
			rows.Close()
			if err := rows.Err(); err != nil {
				return err
			}
			login.KickedUsers = kicked
			if _, err = tx.ExecContext(ctx, "DELETE FROM sessions WHERE user_id IN (SELECT id FROM users WHERE role='admin')"); err != nil {
				return err
			}
		} else if previousToken != "" {
			if _, err = tx.ExecContext(ctx, "DELETE FROM sessions WHERE token_hash=? AND user_id=?", tokenHash(previousToken), user.ID); err != nil {
				return err
			}
		}
		if _, err = tx.ExecContext(ctx, "INSERT INTO sessions(token_hash,id,user_id,created_at,expires_at,last_seen) VALUES(?,?,?,?,?,?)",
			tokenHash(token), id, user.ID, now.Unix(), login.ExpiresAt, now.Unix()); err != nil {
			return err
		}
		today := now.UTC().Format("2006-01-02")
		if _, err = tx.ExecContext(ctx,
			"UPDATE users SET last_login=?, login_days=CASE WHEN last_login_day<>? THEN login_days+1 ELSE login_days END, last_login_day=? WHERE id=?",
			now.Unix(), today, today, user.ID); err != nil {
			return err
		}
		return tx.QueryRowContext(ctx, "SELECT id,username,role,created_at,quota_bytes,used_bytes,thumbnails,upload_limit_bps,download_limit_bps FROM users WHERE id=?", user.ID).
			Scan(&login.User.ID, &login.User.Username, &login.User.Role, &login.User.CreatedAt, &login.User.QuotaBytes, &login.User.UsedBytes, &login.User.Thumbnails, &login.User.UploadLimitBPS, &login.User.DownloadLimitBPS)
	})
	if err != nil {
		return Login{}, err
	}
	return login, nil
}

// SetThumbnails stores the account-wide cover preference and returns the user.
func (s *Service) SetThumbnails(ctx context.Context, token string, enabled bool) (User, error) {
	user, _, err := s.Authenticate(ctx, token)
	if err != nil {
		return User{}, err
	}
	value := 0
	if enabled {
		value = 1
	}
	if err := s.db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.ExecContext(ctx, "UPDATE users SET thumbnails = ? WHERE id = ?", value, user.ID)
		return err
	}); err != nil {
		return User{}, err
	}
	user.Thumbnails = enabled
	return user, nil
}

func (s *Service) Authenticate(ctx context.Context, token string) (User, Session, error) {
	var user User
	var session Session
	var lastLoginDay string
	if len(token) != 64 {
		return user, session, ErrSession
	}
	nowTime := s.now()
	now := nowTime.Unix()
	today := nowTime.UTC().Format("2006-01-02")
	err := s.db.Reader().QueryRowContext(ctx,
		`SELECT u.id,u.username,u.role,u.created_at,u.quota_bytes,u.used_bytes,u.thumbnails,
  u.upload_limit_bps,u.download_limit_bps,COALESCE(u.last_login_day,''),
  (SELECT COUNT(*) FROM notices WHERE user_id=u.id AND read_at IS NULL),
  s.id,s.created_at,s.expires_at,COALESCE(s.last_seen,s.created_at)
  FROM sessions s JOIN users u ON u.id=s.user_id
  WHERE s.token_hash=? AND s.expires_at>? AND u.status='active'`,
		tokenHash(token), now).Scan(&user.ID, &user.Username, &user.Role, &user.CreatedAt, &user.QuotaBytes, &user.UsedBytes, &user.Thumbnails,
		&user.UploadLimitBPS, &user.DownloadLimitBPS, &lastLoginDay, &user.UnreadNotices,
		&session.ID, &session.CreatedAt, &session.ExpiresAt, &session.LastSeen)
	if errors.Is(err, sql.ErrNoRows) {
		err = ErrSession
	}
	if err != nil {
		return User{}, Session{}, err
	}
	needSeen := session.LastSeen < now-60
	needDay := lastLoginDay != today
	if needSeen || needDay {
		err = s.db.Write(ctx, func(tx *sql.Tx) error {
			if needSeen {
				if _, err := tx.ExecContext(ctx, "UPDATE sessions SET last_seen=? WHERE token_hash=? AND last_seen<?", now, tokenHash(token), now-60); err != nil {
					return err
				}
			}
			if needDay {
				if _, err := tx.ExecContext(ctx,
					"UPDATE users SET login_days=login_days+1, last_login_day=? WHERE id=? AND last_login_day<>?",
					today, user.ID, today); err != nil {
					return err
				}
			}
			return nil
		})
		if err != nil {
			return User{}, Session{}, err
		}
		if needSeen {
			session.LastSeen = now
		}
	}
	session.UserID, session.Current = user.ID, true
	return user, session, nil
}

func (s *Service) Logout(ctx context.Context, token string) error {
	return s.db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.ExecContext(ctx, "DELETE FROM sessions WHERE token_hash=?", tokenHash(token))
		return err
	})
}

func requireSession(ctx context.Context, tx *sql.Tx, token string, now int64) (int64, error) {
	var id int64
	err := tx.QueryRowContext(ctx, "SELECT s.user_id FROM sessions s JOIN users u ON u.id=s.user_id WHERE s.token_hash=? AND s.expires_at>? AND u.status='active'",
		tokenHash(token), now).Scan(&id)
	if errors.Is(err, sql.ErrNoRows) {
		err = ErrSession
	}
	return id, err
}

// CheckActive checks the viewer embedded in a signed URL without a session cookie.
func (s *Service) CheckActive(ctx context.Context, userID int64) error {
	_, err := s.ActiveDownloadLimit(ctx, userID)
	return err
}

// ActiveDownloadLimit verifies userID is active and returns their download limit (bytes/sec).
func (s *Service) ActiveDownloadLimit(ctx context.Context, userID int64) (int64, error) {
	var limit int64
	err := s.db.Reader().QueryRowContext(ctx, "SELECT download_limit_bps FROM users WHERE id = ? AND status = 'active'", userID).Scan(&limit)
	if errors.Is(err, sql.ErrNoRows) {
		return 0, ErrSession
	}
	return limit, err
}
