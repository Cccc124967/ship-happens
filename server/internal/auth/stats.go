package auth

import (
	"context"
	"database/sql"
	"errors"
	"log"
	"time"
)

// KindStat counts active files and bytes within one file kind.
type KindStat struct {
	Kind  string `json:"kind"`
	Count int64  `json:"count"`
	Bytes int64  `json:"bytes"`
}

// AccountStats is the lifetime and current usage summary for one account.
type AccountStats struct {
	UserID            int64      `json:"user_id"`
	CreatedAt         int64      `json:"created_at"`
	LastLogin         int64      `json:"last_login"`
	LoginDays         int64      `json:"login_days"`
	QuotaBytes        int64      `json:"quota_bytes"`
	UsedBytes         int64      `json:"used_bytes"`
	UploadLimitBPS    int64      `json:"upload_limit_bps"`
	DownloadLimitBPS  int64      `json:"download_limit_bps"`
	FilesCount        int64      `json:"files_count"`
	FoldersCount      int64      `json:"folders_count"`
	PublicCount       int64      `json:"public_count"`
	SharesCount       int64      `json:"shares_count"`
	UploadCount       int64      `json:"upload_count"`
	UploadBytes       int64      `json:"upload_bytes"`
	DownloadCount     int64      `json:"download_count"`
	DownloadBytes     int64      `json:"download_bytes"`
	TotalTrafficBytes int64      `json:"total_traffic_bytes"`
	Traffic7dBytes    int64      `json:"traffic_7d_bytes"`
	Traffic30dBytes   int64      `json:"traffic_30d_bytes"`
	FilesByKind       []KindStat `json:"files_by_kind"`
}

// Stats returns the lifetime statistics and active resource counts for userID.
func (s *Service) Stats(ctx context.Context, userID int64) (AccountStats, error) {
	nowTime := s.now()
	now := nowTime.Unix()
	since7d := nowTime.Add(-7 * 24 * time.Hour).Unix()
	since30d := nowTime.Add(-30 * 24 * time.Hour).Unix()
	var stats AccountStats
	err := s.db.Reader().QueryRowContext(ctx, `SELECT
  u.id, u.created_at, COALESCE(u.last_login, 0), u.login_days, u.quota_bytes, u.used_bytes,
  u.upload_limit_bps, u.download_limit_bps,
  u.upload_count, u.upload_bytes, u.download_count, u.download_bytes,
  (SELECT COALESCE(SUM(t.actual), 0) FROM transfers t WHERE t.user_id = u.id AND t.result = 'done' AND t.at >= ?),
  (SELECT COALESCE(SUM(t.actual), 0) FROM transfers t WHERE t.user_id = u.id AND t.result = 'done' AND t.at >= ?),
  (SELECT COUNT(*) FROM files f WHERE f.owner_id = u.id AND (f.expires_at IS NULL OR f.expires_at > ?)),
  (SELECT COUNT(*) FROM folders d WHERE d.owner_id = u.id),
  (SELECT COUNT(*) FROM public_posts p JOIN files f ON f.id = p.file_id
    WHERE f.owner_id = u.id AND (f.expires_at IS NULL OR f.expires_at > ?)),
  (SELECT COUNT(*) FROM shares sh JOIN files f ON f.id = sh.file_id
    WHERE f.owner_id = u.id AND sh.revoked_at IS NULL AND sh.expires_at > ? AND (f.expires_at IS NULL OR f.expires_at > ?))
  FROM users u WHERE u.id = ?`,
		since7d, since30d, now, now, now, now, userID).
		Scan(&stats.UserID, &stats.CreatedAt, &stats.LastLogin, &stats.LoginDays, &stats.QuotaBytes, &stats.UsedBytes,
			&stats.UploadLimitBPS, &stats.DownloadLimitBPS,
			&stats.UploadCount, &stats.UploadBytes, &stats.DownloadCount, &stats.DownloadBytes,
			&stats.Traffic7dBytes, &stats.Traffic30dBytes,
			&stats.FilesCount, &stats.FoldersCount, &stats.PublicCount, &stats.SharesCount)
	if errors.Is(err, sql.ErrNoRows) {
		return AccountStats{}, ErrSession
	}
	if err != nil {
		return AccountStats{}, err
	}
	stats.TotalTrafficBytes = stats.UploadBytes + stats.DownloadBytes
	stats.FilesByKind = []KindStat{}
	rows, err := s.db.Reader().QueryContext(ctx, `SELECT kind, COUNT(*), COALESCE(SUM(size), 0)
  FROM files WHERE owner_id = ? AND (expires_at IS NULL OR expires_at > ?)
  GROUP BY kind ORDER BY COUNT(*) DESC, kind ASC`, userID, now)
	if err != nil {
		return AccountStats{}, err
	}
	defer rows.Close()
	for rows.Next() {
		var ks KindStat
		if err := rows.Scan(&ks.Kind, &ks.Count, &ks.Bytes); err != nil {
			return AccountStats{}, err
		}
		stats.FilesByKind = append(stats.FilesByKind, ks)
	}
	if err := rows.Err(); err != nil {
		return AccountStats{}, err
	}
	return stats, nil
}

// RecordPreview appends a preview transfer row and adds sent bytes to the
// viewer's lifetime download_bytes without incrementing download_count.
func (s *Service) RecordPreview(ctx context.Context, userID int64, ip, ipKey, fileID, fileName string, declared, actual int64, elapsed time.Duration) {
	if actual <= 0 {
		return
	}
	err := s.db.Write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.ExecContext(ctx, `INSERT INTO transfers(at, user_id, ip, ip_key, kind, file_id, file_name, declared, actual, duration_ms, result)
			VALUES(?,?,?,?, 'preview', ?,?,?,?,?, 'done')`,
			s.now().Unix(), userID, ip, ipKey, fileID, fileName, declared, actual, elapsed.Milliseconds()); err != nil {
			return err
		}
		_, err := tx.ExecContext(ctx,
			"UPDATE users SET download_bytes = download_bytes + ? WHERE id = ?",
			actual, userID)
		return err
	})
	if err != nil {
		log.Printf("record preview for %s: %v", fileID, err)
	}
}

// RecordUploadTransfer appends a completed upload row to transfers so admin
// traffic logs include uploads alongside downloads. Account upload_count and
// upload_bytes are updated atomically during upload finalization.
func (s *Service) RecordUploadTransfer(ctx context.Context, userID int64, ip, ipKey, fileID, fileName string, size int64) {
	err := s.db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.ExecContext(ctx, `INSERT INTO transfers(at, user_id, ip, ip_key, kind, file_id, file_name, declared, actual, duration_ms, result)
			VALUES(?,?,?,?, 'upload', ?,?,?,?, 0, 'done')`,
			s.now().Unix(), userID, ip, ipKey, fileID, fileName, size, size)
		return err
	})
	if err != nil {
		log.Printf("record upload transfer for %s: %v", fileID, err)
	}
}
