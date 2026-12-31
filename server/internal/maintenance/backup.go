//go:build linux

package maintenance

import (
	"context"
	"errors"
	"io/fs"
	"log"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"time"
)

const (
	backupPrefix = "transit-"
	backupSuffix = ".db"
)

// Backup writes a compacted snapshot of the database into cfg.BackupDir and
// prunes older snapshots. It is a no-op when backups are disabled.
func (s *Store) Backup(ctx context.Context) (string, error) {
	if !s.cfg.Backup.Enabled {
		return "", nil
	}
	if err := os.MkdirAll(s.cfg.BackupDir, 0o700); err != nil {
		return "", err
	}
	name := backupPrefix + s.now().UTC().Format("20060102-150405") + backupSuffix
	target := filepath.Join(s.cfg.BackupDir, name)
	temporary := target + ".tmp"
	if err := os.Remove(temporary); err != nil && !errors.Is(err, fs.ErrNotExist) {
		return "", err
	}
	if err := s.db.VacuumInto(ctx, temporary); err != nil {
		os.Remove(temporary)
		return "", err
	}
	if err := os.Chmod(temporary, 0o600); err != nil {
		os.Remove(temporary)
		return "", err
	}
	if err := os.Rename(temporary, target); err != nil {
		os.Remove(temporary)
		return "", err
	}
	if err := s.pruneBackups(); err != nil {
		log.Printf("maintenance: prune backups: %v", err)
	}
	return target, nil
}

// pruneBackups keeps the newest cfg.Backup.Keep snapshots.
func (s *Store) pruneBackups() error {
	entries, err := os.ReadDir(s.cfg.BackupDir)
	if err != nil {
		return err
	}
	var names []string
	for _, entry := range entries {
		name := entry.Name()
		if entry.IsDir() || !strings.HasPrefix(name, backupPrefix) || !strings.HasSuffix(name, backupSuffix) {
			continue
		}
		names = append(names, name)
	}
	sort.Strings(names)
	keep := s.cfg.Backup.Keep
	if keep <= 0 {
		keep = 7
	}
	for len(names) > keep {
		if err := os.Remove(filepath.Join(s.cfg.BackupDir, names[0])); err != nil {
			return err
		}
		names = names[1:]
	}
	return nil
}

// Run drives background housekeeping until ctx is cancelled.
func (s *Store) Run(ctx context.Context) {
	s.sweep(ctx)
	ticker := time.NewTicker(SweepInterval)
	defer ticker.Stop()
	var backup <-chan time.Time
	if s.cfg.Backup.Enabled {
		clock := time.NewTicker(s.cfg.Backup.Interval.Duration)
		defer clock.Stop()
		backup = clock.C
	}
	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
			s.sweep(ctx)
		case <-backup:
			path, err := s.Backup(ctx)
			if err != nil {
				log.Printf("maintenance: backup: %v", err)
			} else if path != "" {
				log.Printf("maintenance: backup written to %s", path)
			}
		}
	}
}

func (s *Store) sweep(ctx context.Context) {
	report, err := s.Collect(ctx)
	if err != nil {
		log.Printf("maintenance: sweep: %v", err)
		return
	}
	if report == (Report{}) {
		return
	}
	log.Printf("maintenance: sweep uploads=%d expired=%d deleted=%d clips=%d pruned=%d quarantined=%d",
		report.Uploads, report.Expired, report.Deleted, report.Clips, report.Pruned, report.Quarantined)
}
