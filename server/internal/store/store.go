// Package store owns SQLite connections and transactional schema migrations.
package store

import (
	"context"
	"database/sql"
	_ "embed"
	"errors"
	"fmt"
	"net/url"
	"os"
	"path/filepath"

	_ "modernc.org/sqlite"
	"transit/internal/filetype"
)

//go:embed migrations/001_initial.sql
var initialSchema string

//go:embed migrations/002_upload_retention.sql
var uploadRetention string

//go:embed migrations/003_clipboard.sql
var clipboardSchema string

//go:embed migrations/004_preferences.sql
var preferencesSchema string

//go:embed migrations/005_folders.sql
var folderSchema string

//go:embed migrations/006_file_media.sql
var fileMediaSchema string

//go:embed migrations/007_stats_and_admin.sql
var statsAndAdminSchema string

//go:embed migrations/008_file_kind.sql
var fileKindSchema string

//go:embed migrations/009_login_days_ban_ratelimit.sql
var loginDaysBanRateLimitSchema string

//go:embed migrations/010_file_risk.sql
var fileRiskSchema string

//go:embed migrations/011_public_anonymous.sql
var publicAnonymousSchema string

//go:embed migrations/012_code_revocation.sql
var codeRevocationSchema string

//go:embed migrations/013_upload_retention_and_clip_expiry.sql
var uploadRetentionAndClipExpirySchema string

type Store struct {
	reader *sql.DB
	writer *sql.DB
}

func Open(ctx context.Context, dataDir string) (*Store, error) {
	directory, err := filepath.Abs(dataDir)
	if err != nil {
		return nil, err
	}
	if err = os.MkdirAll(directory, 0700); err != nil {
		return nil, err
	}
	if err = os.Chmod(directory, 0700); err != nil {
		return nil, err
	}
	path := filepath.Join(directory, "transit.db")
	if info, err := os.Lstat(path); err == nil && !info.Mode().IsRegular() {
		return nil, fmt.Errorf("database must be a regular file")
	} else if err != nil && !errors.Is(err, os.ErrNotExist) {
		return nil, err
	}
	file, err := os.OpenFile(path, os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return nil, err
	}
	if err = file.Chmod(0600); err != nil {
		file.Close()
		return nil, err
	}
	if err = file.Close(); err != nil {
		return nil, err
	}

	writer, err := openPool(ctx, path, false)
	if err != nil {
		return nil, err
	}
	s := &Store{writer: writer}
	if err = s.migrate(ctx); err != nil {
		writer.Close()
		return nil, err
	}
	s.reader, err = openPool(ctx, path, true)
	if err != nil {
		writer.Close()
		return nil, err
	}
	return s, nil
}

func openPool(ctx context.Context, path string, readOnly bool) (*sql.DB, error) {
	query := url.Values{"mode": {"rw"}, "_txlock": {"immediate"}}
	for _, pragma := range []string{"busy_timeout(5000)", "journal_mode(WAL)", "foreign_keys(1)", "synchronous(NORMAL)"} {
		query.Add("_pragma", pragma)
	}
	count := 1
	if readOnly {
		count = 4
		query.Add("_pragma", "query_only(1)")
	}
	uri := url.URL{Scheme: "file", Path: filepath.ToSlash(path), RawQuery: query.Encode()}
	db, err := sql.Open("sqlite", uri.String())
	if err != nil {
		return nil, err
	}
	db.SetMaxOpenConns(count)
	db.SetMaxIdleConns(count)
	if err = db.PingContext(ctx); err != nil {
		db.Close()
		return nil, err
	}
	return db, nil
}

func (s *Store) Reader() *sql.DB { return s.reader }

func (s *Store) Write(ctx context.Context, fn func(*sql.Tx) error) error {
	tx, err := s.writer.BeginTx(ctx, nil)
	if err != nil {
		return err
	}
	defer tx.Rollback()
	if err = fn(tx); err != nil {
		return err
	}
	return tx.Commit()
}

// VacuumInto writes a compacted copy of the database to target. VACUUM cannot
// run inside a transaction, so it takes the writer connection directly.
func (s *Store) VacuumInto(ctx context.Context, target string) error {
	_, err := s.writer.ExecContext(ctx, "VACUUM INTO ?", target)
	return err
}

func (s *Store) migrate(ctx context.Context) error {
	return s.Write(ctx, func(tx *sql.Tx) error {
		var version int
		if err := tx.QueryRowContext(ctx, "PRAGMA user_version").Scan(&version); err != nil {
			return err
		}
		switch version {
		case 0:
			if _, err := tx.ExecContext(ctx, initialSchema); err != nil {
				return err
			}
			fallthrough
		case 1:
			if _, err := tx.ExecContext(ctx, uploadRetention); err != nil {
				return err
			}
			fallthrough
		case 2:
			if _, err := tx.ExecContext(ctx, clipboardSchema); err != nil {
				return err
			}
			fallthrough
		case 3:
			if _, err := tx.ExecContext(ctx, preferencesSchema); err != nil {
				return err
			}
			fallthrough
		case 4:
			if _, err := tx.ExecContext(ctx, folderSchema); err != nil {
				return err
			}
			fallthrough
		case 5:
			if _, err := tx.ExecContext(ctx, fileMediaSchema); err != nil {
				return err
			}
			fallthrough
		case 6:
			if _, err := tx.ExecContext(ctx, statsAndAdminSchema); err != nil {
				return err
			}
			fallthrough
		case 7:
			if _, err := tx.ExecContext(ctx, fileKindSchema); err != nil {
				return err
			}
			if err := backfillFileKinds(ctx, tx); err != nil {
				return err
			}
			fallthrough
		case 8:
			if _, err := tx.ExecContext(ctx, loginDaysBanRateLimitSchema); err != nil {
				return err
			}
			fallthrough
		case 9:
			if _, err := tx.ExecContext(ctx, fileRiskSchema); err != nil {
				return err
			}
			if err := backfillFileRisks(ctx, tx); err != nil {
				return err
			}
			fallthrough
		case 10:
			if _, err := tx.ExecContext(ctx, publicAnonymousSchema); err != nil {
				return err
			}
			fallthrough
		case 11:
			if _, err := tx.ExecContext(ctx, codeRevocationSchema); err != nil {
				return err
			}
			fallthrough
		case 12:
			if _, err := tx.ExecContext(ctx, uploadRetentionAndClipExpirySchema); err != nil {
				return err
			}
			return nil
		case 13:
			return nil
		default:
			return fmt.Errorf("unsupported database schema version %d", version)
		}
	})
}

func (s *Store) Close() error {
	return errors.Join(s.reader.Close(), s.writer.Close())
}

func backfillFileKinds(ctx context.Context, tx *sql.Tx) error {
	rows, err := tx.QueryContext(ctx, "SELECT id, name, content_type FROM files")
	if err != nil {
		return err
	}
	type item struct{ id, kind string }
	var updates []item
	for rows.Next() {
		var id, name, ct string
		if err := rows.Scan(&id, &name, &ct); err != nil {
			rows.Close()
			return err
		}
		if kind := filetype.Classify(name, ct); kind != filetype.Other {
			updates = append(updates, item{id: id, kind: kind})
		}
	}
	if err := rows.Close(); err != nil {
		return err
	}
	if err := rows.Err(); err != nil {
		return err
	}
	for _, u := range updates {
		if _, err := tx.ExecContext(ctx, "UPDATE files SET kind = ? WHERE id = ?", u.kind, u.id); err != nil {
			return err
		}
	}
	return nil
}

func backfillFileRisks(ctx context.Context, tx *sql.Tx) error {
	rows, err := tx.QueryContext(ctx, "SELECT id, name, content_type, kind FROM files")
	if err != nil {
		return err
	}
	type item struct{ id, kind, risk string }
	var updates []item
	for rows.Next() {
		var id, name, ct, oldKind string
		if err := rows.Scan(&id, &name, &ct, &oldKind); err != nil {
			rows.Close()
			return err
		}
		kind, risk := filetype.ClassifyWithRisk(name, ct)
		if kind != oldKind || risk != "" {
			updates = append(updates, item{id: id, kind: kind, risk: risk})
		}
	}
	if err := rows.Close(); err != nil {
		return err
	}
	if err := rows.Err(); err != nil {
		return err
	}
	for _, u := range updates {
		if _, err := tx.ExecContext(ctx, "UPDATE files SET kind = ?, risk = ? WHERE id = ?", u.kind, u.risk, u.id); err != nil {
			return err
		}
	}
	return nil
}
