//go:build linux

// Package maintenance owns recurring housekeeping: abandoned uploads are
// reclaimed, expired files move to the deletion queue, queued files are
// unlinked from disk and transfer history is pruned. Backups live in
// backup.go and the integrity scan in fsck.go.
package maintenance

import (
	"context"
	"database/sql"
	"errors"
	"io/fs"
	"log"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"

	"transit/internal/config"
	"transit/internal/events"
	"transit/internal/storage"
	"transit/internal/store"
)

const (
	// SweepInterval is how often Collect runs while the service is up.
	SweepInterval = 15 * time.Minute
	// QuarantineRetention is how long fsck keeps an orphaned file on disk
	// before deleting it for good.
	QuarantineRetention = 7 * 24 * time.Hour
)

// Store runs housekeeping against one data directory.
type Store struct {
	cfg    config.Config
	db     *store.Store
	disk   *storage.Store
	events *events.Hub
	now    func() time.Time
}

// New builds a maintenance service.
func New(cfg config.Config, db *store.Store, disk *storage.Store) *Store {
	return &Store{cfg: cfg, db: db, disk: disk, now: time.Now}
}

// WithEvents attaches the SSE hub so expired clipboard/file sweeps notify online devices.
func (s *Store) WithEvents(hub *events.Hub) *Store {
	s.events = hub
	return s
}

// Report summarises one Collect pass.
type Report struct {
	Uploads     int // idle uploads discarded
	Expired     int // files moved to the deletion queue
	Deleted     int // queued files unlinked from disk
	Clips       int // expired clipboard entries destroyed
	Pruned      int // transfer rows removed
	Quarantined int // stale quarantine entries removed
}

// Collect runs one full housekeeping pass. Steps are independent: a failure
// stops the pass and returns the work already done.
func (s *Store) Collect(ctx context.Context) (Report, error) {
	var report Report
	var err error
	if report.Uploads, err = s.expireUploads(ctx); err != nil {
		return report, err
	}
	if report.Expired, err = s.expireFiles(ctx); err != nil {
		return report, err
	}
	if report.Deleted, err = s.drainDeletionQueue(ctx); err != nil {
		return report, err
	}
	if report.Clips, err = s.expireClips(ctx); err != nil {
		return report, err
	}
	if report.Pruned, err = s.pruneTransfers(ctx); err != nil {
		return report, err
	}
	if report.Quarantined, err = s.pruneQuarantine(ctx); err != nil {
		return report, err
	}
	return report, nil
}

type staleUpload struct {
	id    string
	owner int64
	size  int64
}

// expireUploads drops uploads nobody has touched for the idle window and
// returns their reservation.
func (s *Store) expireUploads(ctx context.Context) (int, error) {
	cutoff := s.now().Add(-s.cfg.Transfer.IdleUploadTimeout.Duration).Unix()
	rows, err := s.db.Reader().QueryContext(ctx,
		"SELECT id, owner_id, declared_size FROM uploads WHERE last_active < ?", cutoff)
	if err != nil {
		return 0, err
	}
	defer rows.Close()
	var stale []staleUpload
	for rows.Next() {
		var item staleUpload
		if err := rows.Scan(&item.id, &item.owner, &item.size); err != nil {
			return 0, err
		}
		stale = append(stale, item)
	}
	if err := rows.Err(); err != nil {
		return 0, err
	}
	if len(stale) == 0 {
		return 0, nil
	}
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		for _, item := range stale {
			result, err := tx.ExecContext(ctx, "DELETE FROM uploads WHERE id = ?", item.id)
			if err != nil {
				return err
			}
			if affected, err := result.RowsAffected(); err != nil || affected == 0 {
				continue
			}
			if _, err := tx.ExecContext(ctx,
				"UPDATE users SET used_bytes = max(0, used_bytes - ?) WHERE id = ?", item.size, item.owner); err != nil {
				return err
			}
		}
		return nil
	})
	if err != nil {
		return 0, err
	}
	for _, item := range stale {
		if err := s.disk.RemoveUpload(item.id); err != nil {
			log.Printf("maintenance: remove part %s: %v", item.id, err)
		}
	}
	return len(stale), nil
}

type expiredFile struct {
	id    string
	owner int64
	size  int64
}

// expireFiles moves files past their expiry into the deletion queue. The row is
// removed from files first (freeing the quota and cascading pointers) and the
// bytes are unlinked on the next drain.
func (s *Store) expireFiles(ctx context.Context) (int, error) {
	now := s.now().Unix()
	rows, err := s.db.Reader().QueryContext(ctx,
		"SELECT id, owner_id, size FROM files WHERE expires_at IS NOT NULL AND expires_at <= ?", now)
	if err != nil {
		return 0, err
	}
	defer rows.Close()
	var expired []expiredFile
	for rows.Next() {
		var item expiredFile
		if err := rows.Scan(&item.id, &item.owner, &item.size); err != nil {
			return 0, err
		}
		expired = append(expired, item)
	}
	if err := rows.Err(); err != nil {
		return 0, err
	}
	if len(expired) == 0 {
		return 0, nil
	}
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		for _, item := range expired {
			if _, err := tx.ExecContext(ctx,
				`INSERT INTO deletion_queue(file_id, enqueued_at, reason) VALUES(?, ?, 'expired')
				 ON CONFLICT(file_id) DO UPDATE SET enqueued_at = excluded.enqueued_at, reason = excluded.reason`,
				item.id, now); err != nil {
				return err
			}
			result, err := tx.ExecContext(ctx, "DELETE FROM files WHERE id = ?", item.id)
			if err != nil {
				return err
			}
			if affected, err := result.RowsAffected(); err != nil || affected == 0 {
				continue
			}
			if _, err := tx.ExecContext(ctx,
				"UPDATE users SET used_bytes = max(0, used_bytes - ?) WHERE id = ?", item.size, item.owner); err != nil {
				return err
			}
		}
		return nil
	})
	if err != nil {
		return 0, err
	}
	return len(expired), nil
}

// drainDeletionQueue unlinks queued files and clears their queue rows.
func (s *Store) drainDeletionQueue(ctx context.Context) (int, error) {
	rows, err := s.db.Reader().QueryContext(ctx, "SELECT file_id FROM deletion_queue")
	if err != nil {
		return 0, err
	}
	defer rows.Close()
	var queued []string
	for rows.Next() {
		var id string
		if err := rows.Scan(&id); err != nil {
			return 0, err
		}
		queued = append(queued, id)
	}
	if err := rows.Err(); err != nil {
		return 0, err
	}
	deleted := 0
	for _, id := range queued {
		if err := s.disk.Remove(id); err != nil && !errors.Is(err, storage.ErrNotFound) {
			log.Printf("maintenance: unlink %s: %v", id, err)
			continue
		}
		if err := s.disk.RemoveThumb(id); err != nil {
			log.Printf("maintenance: unlink thumb %s: %v", id, err)
		}
		if err := s.db.Write(ctx, func(tx *sql.Tx) error {
			_, err := tx.ExecContext(ctx, "DELETE FROM deletion_queue WHERE file_id = ?", id)
			return err
		}); err != nil {
			return deleted, err
		}
		deleted++
	}
	return deleted, nil
}

// pruneTransfers forgets download history older than the retention window.
func (s *Store) pruneTransfers(ctx context.Context) (int, error) {
	cutoff := s.now().Add(-s.cfg.Log.TransfersRetention.Duration).Unix()
	var pruned int64
	err := s.db.Write(ctx, func(tx *sql.Tx) error {
		result, err := tx.ExecContext(ctx, "DELETE FROM transfers WHERE at < ?", cutoff)
		if err != nil {
			return err
		}
		pruned, err = result.RowsAffected()
		return err
	})
	if err != nil {
		return 0, err
	}
	return int(pruned), nil
}

// pruneQuarantine forgets orphans that have been isolated long enough.
func (s *Store) pruneQuarantine(ctx context.Context) (int, error) {
	root := filepath.Join(s.disk.Root(), "quarantine")
	cutoff := s.now().Add(-QuarantineRetention)
	removed := 0
	err := filepath.WalkDir(root, func(path string, entry fs.DirEntry, err error) error {
		if err != nil {
			if errors.Is(err, fs.ErrNotExist) {
				return nil
			}
			return err
		}
		if ctx.Err() != nil {
			return ctx.Err()
		}
		if entry.IsDir() {
			return nil
		}
		name := entry.Name()
		dot := strings.LastIndexByte(name, '.')
		if dot < 0 {
			return nil
		}
		stamp, err := strconv.ParseInt(name[dot+1:], 10, 64)
		if err != nil {
			return nil
		}
		if time.Unix(stamp, 0).After(cutoff) {
			return nil
		}
		if err := os.Remove(path); err != nil {
			return err
		}
		removed++
		return nil
	})
	return removed, err
}

// expireClips permanently deletes expired shared clipboard entries without
// ever logging their content, and notifies affected accounts via SSE.
func (s *Store) expireClips(ctx context.Context) (int, error) {
	now := s.now().Unix()
	rows, err := s.db.Reader().QueryContext(ctx,
		"SELECT DISTINCT owner_id FROM clipboard_entries WHERE expires_at IS NOT NULL AND expires_at <= ?", now)
	if err != nil {
		return 0, err
	}
	var owners []int64
	for rows.Next() {
		var ownerID int64
		if err := rows.Scan(&ownerID); err != nil {
			rows.Close()
			return 0, err
		}
		owners = append(owners, ownerID)
	}
	if err := rows.Close(); err != nil {
		return 0, err
	}
	if err := rows.Err(); err != nil {
		return 0, err
	}
	if len(owners) == 0 {
		return 0, nil
	}
	var deleted int64
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		result, err := tx.ExecContext(ctx,
			"DELETE FROM clipboard_entries WHERE expires_at IS NOT NULL AND expires_at <= ?", now)
		if err != nil {
			return err
		}
		deleted, err = result.RowsAffected()
		return err
	})
	if err != nil {
		return 0, err
	}
	if deleted > 0 && s.events != nil {
		for _, ownerID := range owners {
			s.events.Publish(ownerID)
		}
	}
	return int(deleted), nil
}
