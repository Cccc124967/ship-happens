//go:build linux

package auth

import (
	"context"
	"database/sql"
	"errors"
)

// DeleteAccount verifies the password and removes the account immediately.
// Everything hanging off it goes with it: sessions, unfinished uploads, files
// (through the deletion queue) and notices. The file and upload identifiers are
// returned so the caller can cut live transfers and remove partial files.
func (s *Service) DeleteAccount(ctx context.Context, userID int64, password string) ([]string, []string, error) {
	var hash, role string
	err := s.db.Reader().QueryRowContext(ctx, "SELECT pw_hash, role FROM users WHERE id = ?", userID).Scan(&hash, &role)
	if errors.Is(err, sql.ErrNoRows) {
		return nil, nil, ErrSession
	}
	if err != nil {
		return nil, nil, err
	}
	if role == "admin" {
		return nil, nil, ErrInput
	}

	valid := false
	if err := s.passwordWork(ctx, func() error {
		valid = verifyPassword(hash, password)
		return nil
	}); err != nil {
		return nil, nil, err
	}
	if !valid {
		return nil, nil, ErrCredentials
	}

	var fileIDs, uploadIDs []string
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		files, err := collectIDs(ctx, tx, "SELECT id FROM files WHERE owner_id = ?", userID)
		if err != nil {
			return err
		}
		uploads, err := collectIDs(ctx, tx, "SELECT id FROM uploads WHERE owner_id = ?", userID)
		if err != nil {
			return err
		}
		fileIDs, uploadIDs = files, uploads

		// Queue every file for disk deletion before the cascade removes the rows.
		if _, err := tx.ExecContext(ctx, `
			INSERT INTO deletion_queue(file_id, enqueued_at, reason)
			SELECT id, ?, 'account deletion' FROM files WHERE owner_id = ?
			ON CONFLICT(file_id) DO UPDATE SET enqueued_at = excluded.enqueued_at, reason = excluded.reason`,
			s.now().Unix(), userID); err != nil {
			return err
		}
		result, err := tx.ExecContext(ctx, "DELETE FROM users WHERE id = ?", userID)
		if err != nil {
			return err
		}
		affected, err := result.RowsAffected()
		if err != nil {
			return err
		}
		if affected == 0 {
			return ErrSession
		}
		return nil
	})
	if err != nil {
		return nil, nil, err
	}
	return fileIDs, uploadIDs, nil
}

func collectIDs(ctx context.Context, tx *sql.Tx, query string, args ...any) ([]string, error) {
	rows, err := tx.QueryContext(ctx, query, args...)
	if err != nil {
		return nil, err
	}
	defer rows.Close()

	var ids []string
	for rows.Next() {
		var id string
		if err := rows.Scan(&id); err != nil {
			return nil, err
		}
		ids = append(ids, id)
	}
	return ids, rows.Err()
}
