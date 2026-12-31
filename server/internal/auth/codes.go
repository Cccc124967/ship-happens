package auth

import (
	"context"
	"database/sql"
	"errors"
	"log"
	"time"
)

// NewInvite creates a one-use invitation. Callers must provide administrator authorization.
func (s *Service) NewInvite(ctx context.Context, ttl time.Duration) (string, error) {
	_, code, err := s.NewInviteBy(ctx, "root", "one-time code issued", ttl)
	return code, err
}

// NewInviteBy creates a one-use invitation and attributes the audit entry to actor.
func (s *Service) NewInviteBy(ctx context.Context, actor, reason string, ttl time.Duration) (string, string, error) {
	if ttl <= 0 {
		return "", "", ErrInput
	}
	return s.issueCode(ctx, actor, reason, "invite", "", ttl)
}

// NewReset creates a reset code and invalidates earlier unused reset codes for the account.
func (s *Service) NewReset(ctx context.Context, username string) (string, error) {
	_, code, err := s.NewResetBy(ctx, "root", "one-time code issued", username)
	return code, err
}

// NewResetBy creates a reset code and attributes the audit entry to actor.
func (s *Service) NewResetBy(ctx context.Context, actor, reason, username string) (string, string, error) {
	return s.issueCode(ctx, actor, reason, "reset", username, s.cfg.Codes.ResetTTL.Duration)
}

func (s *Service) issueCode(ctx context.Context, actor, reason, kind, username string, ttl time.Duration) (string, string, error) {
	if actor == "" {
		actor = "root"
	}
	if reason == "" {
		reason = "one-time code issued"
	}
	code, err := randomToken(32)
	if err != nil {
		return "", "", err
	}
	codeID, err := randomToken(16)
	if err != nil {
		return "", "", err
	}
	var issuedAt int64
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		var userID any
		if kind == "reset" {
			var id int64
			if err := tx.QueryRowContext(ctx, "SELECT id FROM users WHERE username_key=?", UsernameKey(username)).Scan(&id); err != nil {
				return err
			}
			userID = id
			nowUnix := s.now().Unix()
			if _, err := tx.ExecContext(ctx,
				"UPDATE onetime_codes SET revoked_at=? WHERE kind='reset' AND user_id=? AND used_at IS NULL AND revoked_at IS NULL AND expires_at>?",
				nowUnix, id, nowUnix); err != nil {
				return err
			}
		}
		now := s.now()
		issuedAt = now.Unix()
		if _, err := tx.ExecContext(ctx, "INSERT INTO onetime_codes(id,code_hash,kind,user_id,created_at,expires_at) VALUES(?,?,?,?,?,?)",
			codeID, tokenHash(code), kind, userID, now.Unix(), now.Add(ttl).Unix()); err != nil {
			return err
		}
		_, err := tx.ExecContext(ctx, "INSERT INTO root_audit(at,actor,action,target,reason,result) VALUES(?,?,?,?,?,?)",
			now.Unix(), actor, kind+".new", username, reason, "done")
		return err
	})
	if err != nil {
		return "", "", err
	}
	log.Printf("root_audit at=%d actor=%s action=%s target=%q reason=%q result=done", issuedAt, actor, kind+".new", username, reason)
	return codeID, code, nil
}

func (s *Service) ChangePassword(ctx context.Context, token, currentPassword, newPassword string) error {
	user, _, err := s.Authenticate(ctx, token)
	if err != nil {
		return err
	}
	if err := s.validatePassword(newPassword); err != nil {
		return err
	}
	creds, err := s.credentials(ctx, UsernameKey(user.Username))
	if err != nil {
		return err
	}
	var hash string
	err = s.passwordWork(ctx, func() error {
		if !verifyPassword(creds.Hash, currentPassword) {
			return ErrCredentials
		}
		var err error
		hash, err = hashPassword(newPassword)
		return err
	})
	if err != nil {
		return err
	}
	return s.db.Write(ctx, func(tx *sql.Tx) error {
		id, err := requireSession(ctx, tx, token, s.now().Unix())
		if err != nil {
			return err
		}
		result, err := tx.ExecContext(ctx, "UPDATE users SET pw_hash=? WHERE id=? AND pw_hash=?", hash, id, creds.Hash)
		if err != nil {
			return err
		}
		rows, err := result.RowsAffected()
		if err != nil {
			return err
		}
		if rows != 1 {
			return ErrCredentials
		}
		_, err = tx.ExecContext(ctx, "DELETE FROM sessions WHERE user_id=? AND token_hash<>?", id, tokenHash(token))
		return err
	})
}

func (s *Service) ResetPassword(ctx context.Context, username, code, password string) error {
	if err := s.validatePassword(password); err != nil {
		return err
	}
	var id int64
	err := s.db.Reader().QueryRowContext(ctx, `SELECT u.id FROM onetime_codes c JOIN users u ON u.id=c.user_id
 WHERE c.code_hash=? AND c.kind='reset' AND c.used_at IS NULL AND c.revoked_at IS NULL AND c.expires_at>? AND u.username_key=?`,
		tokenHash(code), s.now().Unix(), UsernameKey(username)).Scan(&id)
	if errors.Is(err, sql.ErrNoRows) {
		return ErrCode
	}
	if err != nil {
		return err
	}
	var hash string
	err = s.passwordWork(ctx, func() error {
		var err error
		hash, err = hashPassword(password)
		return err
	})
	if err != nil {
		return err
	}
	return s.db.Write(ctx, func(tx *sql.Tx) error {
		now := s.now().Unix()
		result, err := tx.ExecContext(ctx, "UPDATE onetime_codes SET used_at=? WHERE code_hash=? AND kind='reset' AND user_id=? AND used_at IS NULL AND revoked_at IS NULL AND expires_at>?",
			now, tokenHash(code), id, now)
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
		if _, err = tx.ExecContext(ctx, "UPDATE users SET pw_hash=? WHERE id=?", hash, id); err != nil {
			return err
		}
		_, err = tx.ExecContext(ctx, "DELETE FROM sessions WHERE user_id=?", id)
		return err
	})
}
