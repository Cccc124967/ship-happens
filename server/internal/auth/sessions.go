package auth

import (
	"context"
	"database/sql"
)

func (s *Service) Sessions(ctx context.Context, token, after string, limit int) ([]Session, error) {
	user, current, err := s.Authenticate(ctx, token)
	if err != nil {
		return nil, err
	}
	if limit < 1 || limit > 100 {
		return nil, ErrInput
	}
	rows, err := s.db.Reader().QueryContext(ctx, "SELECT id,created_at,expires_at,COALESCE(last_seen,created_at) FROM sessions WHERE user_id=? AND expires_at>? AND id>? ORDER BY id LIMIT ?",
		user.ID, s.now().Unix(), after, limit)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	items := make([]Session, 0)
	for rows.Next() {
		var session Session
		if err := rows.Scan(&session.ID, &session.CreatedAt, &session.ExpiresAt, &session.LastSeen); err != nil {
			return nil, err
		}
		session.Current = session.ID == current.ID
		items = append(items, session)
	}
	return items, rows.Err()
}

func (s *Service) RevokeSession(ctx context.Context, token, id string) error {
	return s.db.Write(ctx, func(tx *sql.Tx) error {
		userID, err := requireSession(ctx, tx, token, s.now().Unix())
		if err != nil {
			return err
		}
		_, err = tx.ExecContext(ctx, "DELETE FROM sessions WHERE id=? AND user_id=?", id, userID)
		return err
	})
}

// RevokeOtherSessions revokes all other devices atomically, including sessions
// beyond the first listing page, while retaining the authenticated caller.
func (s *Service) RevokeOtherSessions(ctx context.Context, token string) error {
	return s.db.Write(ctx, func(tx *sql.Tx) error {
		userID, err := requireSession(ctx, tx, token, s.now().Unix())
		if err != nil {
			return err
		}
		_, err = tx.ExecContext(ctx, "DELETE FROM sessions WHERE user_id=? AND token_hash<>?", userID, tokenHash(token))
		return err
	})
}
