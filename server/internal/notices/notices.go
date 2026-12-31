//go:build linux

// Package notices stores the messages a root operator leaves for a user. They
// are shown once and can be dismissed; the site has no other in-app messaging.
package notices

import (
	"context"
	"database/sql"
	"encoding/base64"
	"errors"
	"strconv"
	"strings"
	"time"

	"transit/internal/store"
)

var ErrNotFound = errors.New("notice not found")
var ErrCursor = errors.New("invalid notice cursor")

const maxPage = 100

// Notice is one operator message.
type Notice struct {
	ID      int64  `json:"id"`
	At      int64  `json:"at"`
	Message string `json:"message"`
	ReadAt  *int64 `json:"read_at"`
}

// Service reads and dismisses notices.
type Service struct {
	db  *store.Store
	now func() time.Time
}

func New(db *store.Store) *Service {
	return &Service{db: db, now: time.Now}
}

// List returns the newest notices first.
func (s *Service) List(ctx context.Context, userID int64, limit int) ([]Notice, error) {
	items, _, err := s.Page(ctx, userID, "", limit)
	return items, err
}

// Page uses (at, id) ordering so equal timestamps and newly inserted notices
// cannot move older notices out of reach during pagination.
func (s *Service) Page(ctx context.Context, userID int64, cursor string, limit int) ([]Notice, string, error) {
	if limit <= 0 || limit > maxPage {
		limit = 50
	}
	query := "SELECT id, at, message, read_at FROM notices WHERE user_id = ?"
	args := []any{userID}
	if cursor != "" {
		raw, err := base64.RawURLEncoding.DecodeString(cursor)
		atText, idText, ok := strings.Cut(string(raw), "|")
		at, atErr := strconv.ParseInt(atText, 10, 64)
		id, idErr := strconv.ParseInt(idText, 10, 64)
		if err != nil || !ok || atErr != nil || idErr != nil || id <= 0 {
			return nil, "", ErrCursor
		}
		query += " AND (at < ? OR (at = ? AND id < ?))"
		args = append(args, at, at, id)
	}
	query += " ORDER BY at DESC, id DESC LIMIT ?"
	args = append(args, limit+1)
	rows, err := s.db.Reader().QueryContext(ctx, query, args...)
	if err != nil {
		return nil, "", err
	}
	defer rows.Close()

	items := make([]Notice, 0, limit)
	for rows.Next() {
		var (
			item   Notice
			readAt sql.NullInt64
		)
		if err := rows.Scan(&item.ID, &item.At, &item.Message, &readAt); err != nil {
			return nil, "", err
		}
		if readAt.Valid {
			value := readAt.Int64
			item.ReadAt = &value
		}
		items = append(items, item)
	}
	if err := rows.Err(); err != nil {
		return nil, "", err
	}
	if len(items) <= limit {
		return items, "", nil
	}
	last := items[limit-1]
	next := base64.RawURLEncoding.EncodeToString([]byte(strconv.FormatInt(last.At, 10) + "|" + strconv.FormatInt(last.ID, 10)))
	return items[:limit], next, nil
}

// MarkRead dismisses one notice. Dismissing twice is not an error.
func (s *Service) MarkRead(ctx context.Context, userID, noticeID int64) error {
	if noticeID <= 0 {
		return ErrNotFound
	}
	return s.db.Write(ctx, func(tx *sql.Tx) error {
		result, err := tx.ExecContext(ctx,
			"UPDATE notices SET read_at = ? WHERE id = ? AND user_id = ? AND read_at IS NULL",
			s.now().Unix(), noticeID, userID)
		if err != nil {
			return err
		}
		affected, err := result.RowsAffected()
		if err != nil {
			return err
		}
		if affected > 0 {
			return nil
		}
		var existing int
		if err := tx.QueryRowContext(ctx,
			"SELECT COUNT(*) FROM notices WHERE id = ? AND user_id = ?", noticeID, userID).Scan(&existing); err != nil {
			return err
		}
		if existing == 0 {
			return ErrNotFound
		}
		return nil
	})
}

// Unread counts what the user has not dismissed yet.
func (s *Service) Unread(ctx context.Context, userID int64) (int, error) {
	var count int
	err := s.db.Reader().QueryRowContext(ctx,
		"SELECT COUNT(*) FROM notices WHERE user_id = ? AND read_at IS NULL", userID).Scan(&count)
	return count, err
}

// MarkAllRead dismisses this account's notices in one transaction, independent
// of client pagination. A failure leaves the entire batch unchanged.
func (s *Service) MarkAllRead(ctx context.Context, userID int64) error {
	return s.db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.ExecContext(ctx, "UPDATE notices SET read_at=? WHERE user_id=? AND read_at IS NULL", s.now().Unix(), userID)
		return err
	})
}
