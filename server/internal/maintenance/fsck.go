//go:build linux

package maintenance

import (
	"context"
	"errors"
	"io/fs"
	"log"
	"path/filepath"
	"sort"
	"strconv"

	"transit/internal/storage"
)

const maxIssues = 100

// Issue is one discrepancy found by Fsck.
type Issue struct {
	Kind   string `json:"kind"` // orphan, missing, size
	ID     string `json:"id"`
	Detail string `json:"detail,omitempty"`
}

// FsckReport is the outcome of an integrity scan.
type FsckReport struct {
	Scanned     int     `json:"scanned"`
	Orphans     int     `json:"orphans"`
	Missing     int     `json:"missing"`
	Mismatched  int     `json:"mismatched"`
	Quarantined int     `json:"quarantined"`
	Applied     bool    `json:"applied"`
	Truncated   bool    `json:"truncated"`
	Issues      []Issue `json:"issues"`
}

// Fsck compares file records with the files on disk. It only reports by
// default; with apply set, files nobody references are moved to quarantine.
func (s *Store) Fsck(ctx context.Context, apply bool) (FsckReport, error) {
	report := FsckReport{Applied: apply, Issues: []Issue{}}

	rows, err := s.db.Reader().QueryContext(ctx, "SELECT id, size FROM files")
	if err != nil {
		return report, err
	}
	defer rows.Close()
	recorded := make(map[string]int64)
	for rows.Next() {
		var id string
		var size int64
		if err := rows.Scan(&id, &size); err != nil {
			return report, err
		}
		recorded[id] = size
	}
	if err := rows.Err(); err != nil {
		return report, err
	}

	present := make(map[string]int64)
	root := filepath.Join(s.disk.Root(), "files")
	err = filepath.WalkDir(root, func(path string, entry fs.DirEntry, err error) error {
		if err != nil {
			if errors.Is(err, fs.ErrNotExist) {
				return nil
			}
			return err
		}
		if entry.IsDir() || ctx.Err() != nil {
			return nil
		}
		name := entry.Name()
		if !storage.ValidID(name) {
			return nil
		}
		info, err := entry.Info()
		if err != nil {
			return err
		}
		present[name] = info.Size()
		return nil
	})
	if err != nil {
		return report, err
	}

	report.Scanned = len(recorded)
	add := func(issue Issue) {
		if len(report.Issues) >= maxIssues {
			report.Truncated = true
			return
		}
		report.Issues = append(report.Issues, issue)
	}
	for id, size := range recorded {
		onDisk, ok := present[id]
		switch {
		case !ok:
			report.Missing++
			add(Issue{Kind: "missing", ID: id})
		case onDisk != size:
			report.Mismatched++
			add(Issue{Kind: "size", ID: id, Detail: "db has " + strconv.FormatInt(size, 10) + ", disk has " + strconv.FormatInt(onDisk, 10)})
		}
	}

	var orphans []string
	for id := range present {
		if _, ok := recorded[id]; !ok {
			orphans = append(orphans, id)
		}
	}
	sort.Strings(orphans)
	for _, id := range orphans {
		report.Orphans++
		add(Issue{Kind: "orphan", ID: id})
	}

	if apply {
		for _, id := range orphans {
			if err := s.disk.Quarantine(id); err != nil {
				log.Printf("maintenance: quarantine %s: %v", id, err)
				continue
			}
			report.Quarantined++
		}
	}

	sort.Slice(report.Issues, func(i, j int) bool {
		if report.Issues[i].Kind != report.Issues[j].Kind {
			return report.Issues[i].Kind < report.Issues[j].Kind
		}
		return report.Issues[i].ID < report.Issues[j].ID
	})
	return report, nil
}
