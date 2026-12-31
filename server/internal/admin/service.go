//go:build linux

package admin

import (
	"context"
	"database/sql"
	"encoding/base64"
	"errors"
	"fmt"
	"log"
	"strconv"
	"strings"
	"time"
	"unicode/utf8"

	"transit/internal/auth"
	"transit/internal/events"
	"transit/internal/maintenance"
	"transit/internal/storage"
	"transit/internal/transfer"
	"transit/internal/upload"
)

var (
	ErrNotFound    = errors.New("resource not found")
	ErrInput       = errors.New("invalid input")
	ErrForbidden   = errors.New("operation not allowed")
	ErrConflict    = errors.New("operation conflict")
	ErrUnavailable = errors.New("service unavailable")
)

const (
	maxAdminPage      = 100
	defaultAdminPage  = 50
	maxReasonRunes    = 500
	maxNoticeBytes    = 2000
	maxInviteDuration = 365 * 24 * time.Hour
)

// WithRuntime attaches optional runtime collaborators (disk stats, active stream
// termination & live rate limiting, SSE notifications, partial upload cleanup).
func (s *Server) WithRuntime(disk *storage.Store, streaming *transfer.Hub, hub *events.Hub, uploads *upload.Service) *Server {
	s.disk = disk
	s.streaming = streaming
	s.events = hub
	s.uploads = uploads
	return s
}

func (s *Server) notifyUser(userID int64) {
	if s.events != nil && userID > 0 {
		s.events.Publish(userID)
	}
}

func normalizeReason(raw string, required bool) (string, error) {
	reason := strings.TrimSpace(raw)
	if reason == "" {
		if required {
			return "", fmt.Errorf("%w: reason is required", ErrInput)
		}
		return "", nil
	}
	if strings.ContainsRune(reason, 0) || !utf8.ValidString(reason) || utf8.RuneCountInString(reason) > maxReasonRunes {
		return "", fmt.Errorf("%w: reason must be valid UTF-8 up to %d characters", ErrInput, maxReasonRunes)
	}
	return reason, nil
}

func validateNoticeMessage(raw string) (string, error) {
	if strings.TrimSpace(raw) == "" {
		return "", fmt.Errorf("%w: message must not be empty", ErrInput)
	}
	if len(raw) > maxNoticeBytes || strings.ContainsRune(raw, 0) || !utf8.ValidString(raw) {
		return "", fmt.Errorf("%w: message must be valid UTF-8 up to %d bytes", ErrInput, maxNoticeBytes)
	}
	return raw, nil
}

func (s *Server) auditActor(ctx context.Context, tx *sql.Tx, actor, action, target, reason string) error {
	if actor == "" {
		actor = "root"
	}
	_, err := tx.ExecContext(ctx, "INSERT INTO root_audit(at, actor, action, target, reason, result) VALUES(?, ?, ?, ?, ?, ?)",
		s.now().Unix(), actor, action, target, reason, "done")
	return err
}

func (s *Server) logAuditActor(actor, action, target, reason string) {
	if actor == "" {
		actor = "root"
	}
	log.Printf("root_audit actor=%s action=%s target=%q reason=%q result=done", actor, action, target, reason)
}

func formatBytesHuman(size int64) string {
	const unit = 1024
	if size < unit {
		return fmt.Sprintf("%d B", size)
	}
	div, exp := int64(unit), 0
	for v := size / unit; v >= unit && exp < 4; v /= unit {
		div *= unit
		exp++
	}
	return fmt.Sprintf("%.1f %ciB", float64(size)/float64(div), "KMGTP"[exp])
}

func formatRateHuman(bps int64) string {
	if bps <= 0 {
		return "不限速"
	}
	return formatBytesHuman(bps) + "/s"
}

// Overview returns site-wide health, storage, user, and traffic totals.
func (s *Server) Overview(ctx context.Context) (Overview, error) {
	nowTime := s.now()
	now := nowTime.Unix()
	since7d := nowTime.Add(-7 * 24 * time.Hour).Unix()
	since30d := nowTime.Add(-30 * 24 * time.Hour).Unix()

	var ov Overview
	if err := s.db.Reader().QueryRowContext(ctx, `SELECT
  COUNT(*),
  COALESCE(SUM(CASE WHEN status='active' THEN 1 ELSE 0 END), 0),
  COALESCE(SUM(CASE WHEN status='frozen' AND lock_kind<>'banned' THEN 1 ELSE 0 END), 0),
  COALESCE(SUM(CASE WHEN status='frozen' AND lock_kind='banned' THEN 1 ELSE 0 END), 0),
  COALESCE(SUM(CASE WHEN role='admin' THEN 1 ELSE 0 END), 0),
  COALESCE(SUM(used_bytes), 0),
  COALESCE(SUM(upload_count), 0),
  COALESCE(SUM(upload_bytes), 0),
  COALESCE(SUM(download_count), 0),
  COALESCE(SUM(download_bytes), 0)
  FROM users`).Scan(
		&ov.UsersTotal, &ov.UsersActive, &ov.UsersFrozen, &ov.UsersBanned, &ov.AdminsTotal,
		&ov.UsedBytes, &ov.UploadCount, &ov.UploadBytes, &ov.DownloadCount, &ov.DownloadBytes,
	); err != nil {
		return Overview{}, err
	}
	ov.TotalTrafficBytes = ov.UploadBytes + ov.DownloadBytes
	ov.BackupEnabled = s.cfg.Backup.Enabled

	if err := s.db.Reader().QueryRowContext(ctx, `SELECT
  (SELECT COUNT(*) FROM sessions s JOIN users u ON u.id = s.user_id WHERE s.expires_at > ? AND u.status = 'active'),
  (SELECT COUNT(*) FROM files WHERE expires_at IS NULL OR expires_at > ?),
  (SELECT COUNT(*) FROM public_posts p JOIN files f ON f.id = p.file_id WHERE f.expires_at IS NULL OR f.expires_at > ?),
  (SELECT COUNT(*) FROM shares sh JOIN files f ON f.id = sh.file_id WHERE sh.revoked_at IS NULL AND sh.expires_at > ? AND (f.expires_at IS NULL OR f.expires_at > ?)),
  (SELECT COUNT(*) FROM ip_strikes WHERE banned_until IS NOT NULL AND banned_until > ?),
  (SELECT COUNT(*) FROM ip_strikes),
  (SELECT COALESCE(SUM(actual), 0) FROM transfers WHERE result = 'done' AND at >= ?),
  (SELECT COALESCE(SUM(actual), 0) FROM transfers WHERE result = 'done' AND at >= ?)`,
		now, now, now, now, now, now, since7d, since30d).Scan(
		&ov.ActiveSessions, &ov.FilesTotal, &ov.PublicTotal, &ov.ActiveShares,
		&ov.BannedIPs, &ov.StrikeRecords, &ov.Traffic7dBytes, &ov.Traffic30dBytes,
	); err != nil {
		return Overview{}, err
	}

	if s.disk != nil {
		if total, free, err := s.disk.Space(); err == nil {
			ov.DiskTotalBytes = total
			ov.DiskFreeBytes = free
		}
	}
	return ov, nil
}

// ConfigView returns a read-only snapshot of active operational limits.
func (s *Server) ConfigView() ConfigView {
	return ConfigView{
		PublicOrigin:          s.cfg.PublicOrigin,
		PreviewOrigin:         s.cfg.PreviewOrigin,
		CookieSecure:          s.cfg.CookieSecure,
		DefaultQuotaBytes:     s.cfg.Quota.DefaultBytes,
		MinFreeDiskBytes:      int64(s.cfg.Quota.MinFreeDisk),
		MaxFileSizeBytes:      int64(s.cfg.Transfer.MaxFileSize),
		UploadConcurrency:     s.cfg.Transfer.UploadConcurrency,
		DownloadConcurrency:   s.cfg.Transfer.DownloadConcurrency,
		IdleUploadTimeoutSec:  int64(s.cfg.Transfer.IdleUploadTimeout.Duration.Seconds()),
		RetentionDefaultSec:   int64(s.cfg.Retention.Default.Duration.Seconds()),
		RetentionMaxSec:       int64(s.cfg.Retention.Max.Duration.Seconds()),
		SessionTTLSec:         int64(s.cfg.Auth.SessionTTL.Duration.Seconds()),
		PasswordMinLen:        s.cfg.Auth.PasswordMinLen,
		InviteTTLSec:          int64(s.cfg.Codes.InviteTTL.Duration.Seconds()),
		ResetTTLSec:           int64(s.cfg.Codes.ResetTTL.Duration.Seconds()),
		ShareMaxExpirySec:     int64(s.cfg.Share.MaxExpiry.Duration.Seconds()),
		PickupCodeLen:         s.cfg.Share.PickupCodeLen,
		PreviewURLTTLSec:      int64(s.cfg.Preview.URLTTL.Duration.Seconds()),
		PreviewVideoTTLSec:    int64(s.cfg.Preview.VideoURLTTL.Duration.Seconds()),
		RateControlPer10s:     s.cfg.Rate.ControlPer10s,
		RateLoginFailPer15m:   s.cfg.Rate.LoginFailPer15m,
		RatePickupFailPer15m:  s.cfg.Rate.PickupFailPer15m,
		RateScanPerMin:        s.cfg.Rate.ScanPerMin,
		BanLANExempt:          s.cfg.Ban.LANExempt,
		BackupEnabled:         s.cfg.Backup.Enabled,
		BackupIntervalSec:     int64(s.cfg.Backup.Interval.Duration.Seconds()),
		BackupKeep:            s.cfg.Backup.Keep,
		TransfersRetentionSec: int64(s.cfg.Log.TransfersRetention.Duration.Seconds()),
	}
}

func (s *Server) scanUserView(scanner interface{ Scan(dest ...any) error }) (UserView, error) {
	var v UserView
	err := scanner.Scan(
		&v.ID, &v.Username, &v.Role, &v.Status, &v.FrozenAt, &v.FrozenReason,
		&v.QuotaBytes, &v.UsedBytes, &v.UploadLimitBPS, &v.DownloadLimitBPS,
		&v.CreatedAt, &v.LastLogin, &v.LoginDays,
		&v.UploadCount, &v.UploadBytes, &v.DownloadCount, &v.DownloadBytes,
		&v.Traffic7dBytes, &v.Traffic30dBytes,
		&v.Files, &v.Folders, &v.PublicFiles, &v.ActiveShares, &v.ActiveSessions,
	)
	if err != nil {
		return UserView{}, err
	}
	v.TotalTrafficBytes = v.UploadBytes + v.DownloadBytes
	return v, nil
}

const userViewSelect = `SELECT
  u.id, u.username, u.role,
  CASE WHEN u.status='frozen' AND u.lock_kind='banned' THEN 'banned' ELSE u.status END,
  COALESCE(u.frozen_at, 0), COALESCE(u.frozen_reason, ''),
  u.quota_bytes, u.used_bytes, u.upload_limit_bps, u.download_limit_bps,
  u.created_at, COALESCE(u.last_login, 0), u.login_days,
  u.upload_count, u.upload_bytes, u.download_count, u.download_bytes,
  (SELECT COALESCE(SUM(t.actual), 0) FROM transfers t WHERE t.user_id = u.id AND t.result = 'done' AND t.at >= ?),
  (SELECT COALESCE(SUM(t.actual), 0) FROM transfers t WHERE t.user_id = u.id AND t.result = 'done' AND t.at >= ?),
  (SELECT COUNT(*) FROM files f WHERE f.owner_id = u.id),
  (SELECT COUNT(*) FROM folders d WHERE d.owner_id = u.id),
  (SELECT COUNT(*) FROM public_posts p JOIN files f ON f.id = p.file_id WHERE f.owner_id = u.id AND (f.expires_at IS NULL OR f.expires_at > ?)),
  (SELECT COUNT(*) FROM shares sh JOIN files f ON f.id = sh.file_id WHERE f.owner_id = u.id AND sh.revoked_at IS NULL AND sh.expires_at > ? AND (f.expires_at IS NULL OR f.expires_at > ?)),
  (SELECT COUNT(*) FROM sessions s WHERE s.user_id = u.id AND s.expires_at > ?)
  FROM users u`

func (s *Server) userViewParams() []any {
	nowTime := s.now()
	now := nowTime.Unix()
	return []any{
		nowTime.Add(-7 * 24 * time.Hour).Unix(),
		nowTime.Add(-30 * 24 * time.Hour).Unix(),
		now, now, now, now,
	}
}

func (s *Server) GetUserByID(ctx context.Context, userID int64) (UserView, error) {
	params := append(s.userViewParams(), userID)
	v, err := s.scanUserView(s.db.Reader().QueryRowContext(ctx, userViewSelect+" WHERE u.id = ?", params...))
	if errors.Is(err, sql.ErrNoRows) {
		return UserView{}, ErrNotFound
	}
	return v, err
}

func (s *Server) GetUserByName(ctx context.Context, username string) (UserView, error) {
	params := append(s.userViewParams(), auth.UsernameKey(username))
	v, err := s.scanUserView(s.db.Reader().QueryRowContext(ctx, userViewSelect+" WHERE u.username_key = ?", params...))
	if errors.Is(err, sql.ErrNoRows) {
		return UserView{}, ErrNotFound
	}
	return v, err
}

func (s *Server) ListUsers(ctx context.Context, filter UserFilter) ([]UserView, string, error) {
	limit := filter.Limit
	if limit <= 0 {
		limit = defaultAdminPage
	}
	if limit > maxAdminPage {
		return nil, "", fmt.Errorf("%w: limit must be between 1 and %d", ErrInput, maxAdminPage)
	}
	offset := 0
	if filter.Cursor != "" {
		raw, err := base64.RawURLEncoding.DecodeString(filter.Cursor)
		parsed, perr := strconv.Atoi(string(raw))
		if err != nil || perr != nil || parsed < 0 {
			return nil, "", fmt.Errorf("%w: invalid cursor", ErrInput)
		}
		offset = parsed
	}

	params := s.userViewParams()
	clauses := []string{}

	if q := strings.TrimSpace(filter.Query); q != "" {
		escaped := strings.NewReplacer(`\`, `\\`, `%`, `\%`, `_`, `\_`).Replace(q)
		clauses = append(clauses, "u.username LIKE ? ESCAPE '\\'")
		params = append(params, "%"+escaped+"%")
	}
	switch filter.Status {
	case "":
	case "active":
		clauses = append(clauses, "u.status = 'active'")
	case "frozen":
		clauses = append(clauses, "u.status = 'frozen' AND u.lock_kind <> 'banned'")
	case "banned":
		clauses = append(clauses, "u.status = 'frozen' AND u.lock_kind = 'banned'")
	default:
		return nil, "", fmt.Errorf("%w: status must be active, frozen, or banned", ErrInput)
	}
	switch filter.Role {
	case "":
	case "user", "admin":
		clauses = append(clauses, "u.role = ?")
		params = append(params, filter.Role)
	default:
		return nil, "", fmt.Errorf("%w: role must be user or admin", ErrInput)
	}
	if filter.Inactive != "" {
		age, err := ParseDuration(filter.Inactive)
		if err != nil {
			return nil, "", fmt.Errorf("%w: inactive: %v", ErrInput, err)
		}
		cutoff := s.now().Add(-age).Unix()
		clauses = append(clauses, "u.status = 'active' AND (u.last_login IS NULL OR u.last_login < ?)")
		params = append(params, cutoff)
	}

	query := userViewSelect
	if len(clauses) > 0 {
		query += " WHERE " + strings.Join(clauses, " AND ")
	}
	switch filter.Sort {
	case "", "id":
		query += " ORDER BY u.id ASC"
	case "used":
		query += " ORDER BY u.used_bytes DESC, u.id ASC"
	case "created":
		query += " ORDER BY u.created_at DESC, u.id DESC"
	case "last_login":
		query += " ORDER BY COALESCE(u.last_login, 0) DESC, u.id ASC"
	case "traffic":
		query += " ORDER BY (u.upload_bytes + u.download_bytes) DESC, u.id ASC"
	case "login_days":
		query += " ORDER BY u.login_days DESC, u.id ASC"
	default:
		return nil, "", fmt.Errorf("%w: sort must be id, used, created, last_login, traffic, or login_days", ErrInput)
	}
	query += " LIMIT ? OFFSET ?"
	params = append(params, limit+1, offset)

	rows, err := s.db.Reader().QueryContext(ctx, query, params...)
	if err != nil {
		return nil, "", err
	}
	defer rows.Close()

	items := make([]UserView, 0, limit)
	for rows.Next() {
		v, err := s.scanUserView(rows)
		if err != nil {
			return nil, "", err
		}
		items = append(items, v)
	}
	if err := rows.Err(); err != nil {
		return nil, "", err
	}
	if len(items) <= limit {
		return items, "", nil
	}
	next := base64.RawURLEncoding.EncodeToString([]byte(strconv.Itoa(offset + limit)))
	return items[:limit], next, nil
}

func (s *Server) SetUserQuota(ctx context.Context, actor string, userID, quotaBytes int64, reason string, notify bool) (UserView, error) {
	if quotaBytes < 0 {
		return UserView{}, fmt.Errorf("%w: quota must be nonnegative", ErrInput)
	}
	reason, err := normalizeReason(reason, true)
	if err != nil {
		return UserView{}, err
	}
	var username string
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		if err := tx.QueryRowContext(ctx, "SELECT username FROM users WHERE id = ?", userID).Scan(&username); err != nil {
			if errors.Is(err, sql.ErrNoRows) {
				return ErrNotFound
			}
			return err
		}
		if _, err := tx.ExecContext(ctx, "UPDATE users SET quota_bytes = ? WHERE id = ?", quotaBytes, userID); err != nil {
			return err
		}
		if notify {
			msg := fmt.Sprintf("配额已调整为 %s（原因：%s）", formatBytesHuman(quotaBytes), reason)
			if _, err := tx.ExecContext(ctx, "INSERT INTO notices(user_id, at, message) VALUES(?, ?, ?)", userID, s.now().Unix(), msg); err != nil {
				return err
			}
		}
		return s.auditActor(ctx, tx, actor, "user.quota", username, reason)
	})
	if err != nil {
		return UserView{}, err
	}
	s.logAuditActor(actor, "user.quota", username, reason)
	s.notifyUser(userID)
	return s.GetUserByID(ctx, userID)
}

// SetUserRateLimit sets per-user server-side upload/download speed limits
// (bytes/sec, 0 = unlimited) and updates active transfers immediately.
func (s *Server) SetUserRateLimit(ctx context.Context, actor string, userID, uploadBPS, downloadBPS int64, reason string, notify bool) (UserView, error) {
	if uploadBPS < 0 || downloadBPS < 0 {
		return UserView{}, fmt.Errorf("%w: rate limits must be nonnegative", ErrInput)
	}
	reason, err := normalizeReason(reason, true)
	if err != nil {
		return UserView{}, err
	}
	var username string
	auditReason := fmt.Sprintf("up=%s down=%s: %s", formatRateHuman(uploadBPS), formatRateHuman(downloadBPS), reason)
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		if err := tx.QueryRowContext(ctx, "SELECT username FROM users WHERE id = ?", userID).Scan(&username); err != nil {
			if errors.Is(err, sql.ErrNoRows) {
				return ErrNotFound
			}
			return err
		}
		if _, err := tx.ExecContext(ctx, "UPDATE users SET upload_limit_bps = ?, download_limit_bps = ? WHERE id = ?",
			uploadBPS, downloadBPS, userID); err != nil {
			return err
		}
		if notify {
			msg := fmt.Sprintf("传输限速已调整：上传 %s，下载 %s（原因：%s）",
				formatRateHuman(uploadBPS), formatRateHuman(downloadBPS), reason)
			if _, err := tx.ExecContext(ctx, "INSERT INTO notices(user_id, at, message) VALUES(?, ?, ?)", userID, s.now().Unix(), msg); err != nil {
				return err
			}
		}
		return s.auditActor(ctx, tx, actor, "user.rate_limit", username, auditReason)
	})
	if err != nil {
		return UserView{}, err
	}
	if s.streaming != nil {
		s.streaming.SetLimits(userID, uploadBPS, downloadBPS)
	}
	s.logAuditActor(actor, "user.rate_limit", username, auditReason)
	s.notifyUser(userID)
	return s.GetUserByID(ctx, userID)
}

func (s *Server) SetUserRole(ctx context.Context, actor string, actorID, targetID int64, role, reason string) (UserView, error) {
	if role != "user" && role != "admin" {
		return UserView{}, fmt.Errorf("%w: role must be user or admin", ErrInput)
	}
	reason, err := normalizeReason(reason, true)
	if err != nil {
		return UserView{}, err
	}
	if actorID > 0 && actorID == targetID {
		return UserView{}, fmt.Errorf("%w: cannot change your own role", ErrForbidden)
	}

	var username, auditReason string
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		var currentRole, status string
		if err := tx.QueryRowContext(ctx, "SELECT username, role, status FROM users WHERE id = ?", targetID).
			Scan(&username, &currentRole, &status); err != nil {
			if errors.Is(err, sql.ErrNoRows) {
				return ErrNotFound
			}
			return err
		}
		if role == "admin" && status != "active" {
			return fmt.Errorf("%w: cannot promote a locked account", ErrConflict)
		}
		if actorID > 0 && currentRole == "admin" && role == "user" {
			var remaining int
			if err := tx.QueryRowContext(ctx,
				"SELECT COUNT(*) FROM users WHERE role = 'admin' AND status = 'active' AND id <> ?", targetID).Scan(&remaining); err != nil {
				return err
			}
			if remaining < 1 {
				return fmt.Errorf("%w: at least one active admin must remain", ErrConflict)
			}
		}
		if _, err := tx.ExecContext(ctx, "UPDATE users SET role = ? WHERE id = ?", role, targetID); err != nil {
			return err
		}
		if role == "admin" && currentRole != "admin" {
			if _, err := tx.ExecContext(ctx, "DELETE FROM sessions WHERE user_id = ?", targetID); err != nil {
				return err
			}
		}
		auditReason = fmt.Sprintf("%s -> %s: %s", currentRole, role, reason)
		return s.auditActor(ctx, tx, actor, "user.role", username, auditReason)
	})
	if err != nil {
		return UserView{}, err
	}
	s.logAuditActor(actor, "user.role", username, auditReason)
	s.notifyUser(targetID)
	return s.GetUserByID(ctx, targetID)
}

func (s *Server) lockUser(ctx context.Context, actor string, actorID, targetID int64, lockKind, action, reason string) (UserView, error) {
	reason, err := normalizeReason(reason, true)
	if err != nil {
		return UserView{}, err
	}
	if actorID > 0 && actorID == targetID {
		return UserView{}, fmt.Errorf("%w: cannot lock your own account", ErrForbidden)
	}
	var (
		username string
		fileIDs  []string
	)
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		var role string
		if err := tx.QueryRowContext(ctx, "SELECT username, role FROM users WHERE id = ?", targetID).
			Scan(&username, &role); err != nil {
			if errors.Is(err, sql.ErrNoRows) {
				return ErrNotFound
			}
			return err
		}
		if actorID > 0 && role == "admin" {
			var remaining int
			if err := tx.QueryRowContext(ctx,
				"SELECT COUNT(*) FROM users WHERE role = 'admin' AND status = 'active' AND id <> ?", targetID).Scan(&remaining); err != nil {
				return err
			}
			if remaining < 1 {
				return fmt.Errorf("%w: cannot lock the last active admin", ErrConflict)
			}
		}
		var qerr error
		if fileIDs, qerr = collectStringIDs(ctx, tx, "SELECT id FROM files WHERE owner_id = ?", targetID); qerr != nil {
			return qerr
		}
		if _, err := tx.ExecContext(ctx,
			"UPDATE users SET status = 'frozen', lock_kind = ?, frozen_at = ?, frozen_reason = ? WHERE id = ?",
			lockKind, s.now().Unix(), reason, targetID); err != nil {
			return err
		}
		if _, err := tx.ExecContext(ctx, "DELETE FROM sessions WHERE user_id = ?", targetID); err != nil {
			return err
		}
		return s.auditActor(ctx, tx, actor, action, username, reason)
	})
	if err != nil {
		return UserView{}, err
	}
	s.logAuditActor(actor, action, username, reason)
	if s.streaming != nil {
		s.streaming.Drop(transfer.ScopeFor(transfer.Owner, strconv.FormatInt(targetID, 10)))
		for _, id := range fileIDs {
			s.streaming.DropFile(id)
		}
	}
	s.notifyUser(targetID)
	return s.GetUserByID(ctx, targetID)
}

func (s *Server) unlockUser(ctx context.Context, actor string, targetID int64, action, defaultReason, reason string) (UserView, error) {
	reason, err := normalizeReason(reason, false)
	if err != nil {
		return UserView{}, err
	}
	if reason == "" {
		reason = defaultReason
	}
	var username string
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		if err := tx.QueryRowContext(ctx, "SELECT username FROM users WHERE id = ?", targetID).Scan(&username); err != nil {
			if errors.Is(err, sql.ErrNoRows) {
				return ErrNotFound
			}
			return err
		}
		if _, err := tx.ExecContext(ctx,
			"UPDATE users SET status = 'active', lock_kind = '', frozen_at = NULL, frozen_reason = NULL WHERE id = ?",
			targetID); err != nil {
			return err
		}
		return s.auditActor(ctx, tx, actor, action, username, reason)
	})
	if err != nil {
		return UserView{}, err
	}
	s.logAuditActor(actor, action, username, reason)
	return s.GetUserByID(ctx, targetID)
}

func (s *Server) FreezeUser(ctx context.Context, actor string, actorID, targetID int64, reason string) (UserView, error) {
	return s.lockUser(ctx, actor, actorID, targetID, "frozen", "user.freeze", reason)
}

func (s *Server) UnfreezeUser(ctx context.Context, actor string, targetID int64, reason string) (UserView, error) {
	return s.unlockUser(ctx, actor, targetID, "user.unfreeze", "account unfrozen", reason)
}

func (s *Server) BanUser(ctx context.Context, actor string, actorID, targetID int64, reason string) (UserView, error) {
	return s.lockUser(ctx, actor, actorID, targetID, "banned", "user.ban", reason)
}

func (s *Server) UnbanUser(ctx context.Context, actor string, targetID int64, reason string) (UserView, error) {
	return s.unlockUser(ctx, actor, targetID, "user.unban", "account unbanned", reason)
}

func (s *Server) IssueResetCode(ctx context.Context, actor string, userID int64, reason string) (CodeResult, error) {
	reason, err := normalizeReason(reason, false)
	if err != nil {
		return CodeResult{}, err
	}
	var username string
	if err := s.db.Reader().QueryRowContext(ctx, "SELECT username FROM users WHERE id = ?", userID).Scan(&username); err != nil {
		if errors.Is(err, sql.ErrNoRows) {
			return CodeResult{}, ErrNotFound
		}
		return CodeResult{}, err
	}
	codeID, code, err := s.accounts.NewResetBy(ctx, actor, reason, username)
	if errors.Is(err, sql.ErrNoRows) {
		return CodeResult{}, ErrNotFound
	}
	if err != nil {
		return CodeResult{}, err
	}
	return CodeResult{ID: codeID, Code: code, ExpiresAt: s.now().Add(s.cfg.Codes.ResetTTL.Duration).Unix()}, nil
}

func (s *Server) RevokeUserSessions(ctx context.Context, actor string, actorID, targetID int64, reason string) (int64, error) {
	reason, err := normalizeReason(reason, false)
	if err != nil {
		return 0, err
	}
	if reason == "" {
		reason = "sessions revoked by admin"
	}
	if actorID > 0 && actorID == targetID {
		return 0, fmt.Errorf("%w: use /logout to end your own session", ErrForbidden)
	}
	var (
		username string
		revoked  int64
	)
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		if err := tx.QueryRowContext(ctx, "SELECT username FROM users WHERE id = ?", targetID).Scan(&username); err != nil {
			if errors.Is(err, sql.ErrNoRows) {
				return ErrNotFound
			}
			return err
		}
		res, err := tx.ExecContext(ctx, "DELETE FROM sessions WHERE user_id = ?", targetID)
		if err != nil {
			return err
		}
		revoked, _ = res.RowsAffected()
		return s.auditActor(ctx, tx, actor, "user.sessions.revoke", username, reason)
	})
	if err != nil {
		return 0, err
	}
	s.logAuditActor(actor, "user.sessions.revoke", username, reason)
	s.notifyUser(targetID)
	return revoked, nil
}

func (s *Server) SendNotice(ctx context.Context, actor string, targetID int64, message string) (int64, error) {
	message, err := validateNoticeMessage(message)
	if err != nil {
		return 0, err
	}
	var (
		username string
		noticeID int64
	)
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		if err := tx.QueryRowContext(ctx, "SELECT username FROM users WHERE id = ?", targetID).Scan(&username); err != nil {
			if errors.Is(err, sql.ErrNoRows) {
				return ErrNotFound
			}
			return err
		}
		res, err := tx.ExecContext(ctx, "INSERT INTO notices(user_id, at, message) VALUES(?, ?, ?)",
			targetID, s.now().Unix(), message)
		if err != nil {
			return err
		}
		noticeID, err = res.LastInsertId()
		if err != nil {
			return err
		}
		return s.auditActor(ctx, tx, actor, "notice.send", username, message)
	})
	if err != nil {
		return 0, err
	}
	s.logAuditActor(actor, "notice.send", username, message)
	s.notifyUser(targetID)
	return noticeID, nil
}

func (s *Server) BroadcastNotice(ctx context.Context, actor, message string) (int64, error) {
	message, err := validateNoticeMessage(message)
	if err != nil {
		return 0, err
	}
	var recipients []int64
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		rows, err := tx.QueryContext(ctx, "SELECT id FROM users WHERE status = 'active'")
		if err != nil {
			return err
		}
		for rows.Next() {
			var uid int64
			if err := rows.Scan(&uid); err != nil {
				rows.Close()
				return err
			}
			recipients = append(recipients, uid)
		}
		rows.Close()
		if err := rows.Err(); err != nil {
			return err
		}
		now := s.now().Unix()
		for _, uid := range recipients {
			if _, err := tx.ExecContext(ctx, "INSERT INTO notices(user_id, at, message) VALUES(?, ?, ?)",
				uid, now, message); err != nil {
				return err
			}
		}
		return s.auditActor(ctx, tx, actor, "notice.broadcast", fmt.Sprintf("%d users", len(recipients)), message)
	})
	if err != nil {
		return 0, err
	}
	s.logAuditActor(actor, "notice.broadcast", fmt.Sprintf("%d users", len(recipients)), message)
	for _, uid := range recipients {
		s.notifyUser(uid)
	}
	return int64(len(recipients)), nil
}

// DeleteUser is host-CLI-only (never exposed over HTTP).
func (s *Server) DeleteUser(ctx context.Context, actor string, targetID int64, reason string) error {
	reason, err := normalizeReason(reason, true)
	if err != nil {
		return err
	}
	var (
		username           string
		fileIDs, uploadIDs []string
	)
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		var role string
		if err := tx.QueryRowContext(ctx, "SELECT username, role FROM users WHERE id = ?", targetID).
			Scan(&username, &role); err != nil {
			if errors.Is(err, sql.ErrNoRows) {
				return ErrNotFound
			}
			return err
		}
		if role == "admin" {
			return fmt.Errorf("%w: demote admin role before deleting account", ErrForbidden)
		}
		var err error
		if fileIDs, err = collectStringIDs(ctx, tx, "SELECT id FROM files WHERE owner_id = ?", targetID); err != nil {
			return err
		}
		if uploadIDs, err = collectStringIDs(ctx, tx, "SELECT id FROM uploads WHERE owner_id = ?", targetID); err != nil {
			return err
		}
		if _, err := tx.ExecContext(ctx, `
			INSERT INTO deletion_queue(file_id, enqueued_at, reason)
			SELECT id, ?, 'host account deletion' FROM files WHERE owner_id = ?
			ON CONFLICT(file_id) DO UPDATE SET enqueued_at = excluded.enqueued_at, reason = excluded.reason`,
			s.now().Unix(), targetID); err != nil {
			return err
		}
		if _, err := tx.ExecContext(ctx, "DELETE FROM users WHERE id = ?", targetID); err != nil {
			return err
		}
		return s.auditActor(ctx, tx, actor, "user.delete", username, reason)
	})
	if err != nil {
		return err
	}
	s.logAuditActor(actor, "user.delete", username, reason)
	if s.streaming != nil {
		s.streaming.Drop(transfer.ScopeFor(transfer.Owner, strconv.FormatInt(targetID, 10)))
		for _, id := range fileIDs {
			s.streaming.DropFile(id)
		}
	}
	if s.uploads != nil {
		for _, id := range uploadIDs {
			s.uploads.Discard(id)
		}
	}
	return nil
}

func collectStringIDs(ctx context.Context, tx *sql.Tx, query string, args ...any) ([]string, error) {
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

func (s *Server) CreateInvite(ctx context.Context, actor, expires, reason string) (CodeResult, error) {
	reason, err := normalizeReason(reason, false)
	if err != nil {
		return CodeResult{}, err
	}
	ttl := s.cfg.Codes.InviteTTL.Duration
	if strings.TrimSpace(expires) != "" {
		parsed, err := ParseDuration(expires)
		if err != nil || parsed > maxInviteDuration {
			return CodeResult{}, fmt.Errorf("%w: invalid expires_in", ErrInput)
		}
		ttl = parsed
	}
	codeID, code, err := s.accounts.NewInviteBy(ctx, actor, reason, ttl)
	if err != nil {
		return CodeResult{}, err
	}
	return CodeResult{ID: codeID, Code: code, ExpiresAt: s.now().Add(ttl).Unix()}, nil
}

func (s *Server) ListInvites(ctx context.Context, status string, limit int) ([]InviteView, error) {
	if limit <= 0 {
		limit = defaultAdminPage
	}
	if limit > maxAdminPage {
		return nil, fmt.Errorf("%w: limit must be between 1 and %d", ErrInput, maxAdminPage)
	}
	now := s.now().Unix()
	// Keep legacy /admin/invites compatible with older clients that only expect
	// active, used, and expired states; revoked invites remain visible via /admin/codes.
	query := "SELECT id, created_at, expires_at, used_at FROM onetime_codes WHERE kind = 'invite' AND revoked_at IS NULL"
	params := []any{}
	switch status {
	case "", "all":
	case "active":
		query += " AND used_at IS NULL AND expires_at > ?"
		params = append(params, now)
	case "used":
		query += " AND used_at IS NOT NULL"
	case "expired":
		query += " AND used_at IS NULL AND expires_at <= ?"
		params = append(params, now)
	default:
		return nil, fmt.Errorf("%w: status must be all, active, used, or expired", ErrInput)
	}
	query += " ORDER BY created_at DESC, id DESC LIMIT ?"
	params = append(params, limit)

	rows, err := s.db.Reader().QueryContext(ctx, query, params...)
	if err != nil {
		return nil, err
	}
	defer rows.Close()

	items := make([]InviteView, 0)
	for rows.Next() {
		var (
			item   InviteView
			usedAt sql.NullInt64
		)
		if err := rows.Scan(&item.ID, &item.CreatedAt, &item.ExpiresAt, &usedAt); err != nil {
			return nil, err
		}
		if usedAt.Valid {
			v := usedAt.Int64
			item.UsedAt = &v
			item.Status = "used"
		} else if item.ExpiresAt <= now {
			item.Status = "expired"
		} else {
			item.Status = "active"
		}
		items = append(items, item)
	}
	return items, rows.Err()
}

func (s *Server) RevokeInvite(ctx context.Context, actor, id, reason string) error {
	return s.revokeCode(ctx, actor, "invite", id, reason)
}

func (s *Server) RevokeResetCode(ctx context.Context, actor, id, reason string) error {
	return s.revokeCode(ctx, actor, "reset", id, reason)
}

func (s *Server) revokeCode(ctx context.Context, actor, kind, id, reason string) error {
	id = strings.TrimSpace(id)
	if id == "" {
		return fmt.Errorf("%w: code id is required", ErrInput)
	}
	reason, err := normalizeReason(reason, false)
	if err != nil {
		return err
	}
	action := kind + ".revoke"
	if reason == "" {
		if kind == "reset" {
			reason = "reset code revoked"
		} else {
			reason = "invite revoked"
		}
	}
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		now := s.now().Unix()
		var (
			usedAt    sql.NullInt64
			revokedAt sql.NullInt64
			expiresAt int64
		)
		err := tx.QueryRowContext(ctx,
			"SELECT used_at, revoked_at, expires_at FROM onetime_codes WHERE id = ? AND kind = ?",
			id, kind).Scan(&usedAt, &revokedAt, &expiresAt)
		if errors.Is(err, sql.ErrNoRows) {
			return ErrNotFound
		}
		if err != nil {
			return err
		}
		if usedAt.Valid {
			return fmt.Errorf("%w: code has already been used", ErrConflict)
		}
		if revokedAt.Valid {
			return fmt.Errorf("%w: code has already been revoked", ErrConflict)
		}
		if expiresAt <= now {
			return fmt.Errorf("%w: code has already expired", ErrConflict)
		}
		result, err := tx.ExecContext(ctx,
			"UPDATE onetime_codes SET revoked_at = ? WHERE id = ? AND kind = ? AND used_at IS NULL AND revoked_at IS NULL AND expires_at > ?",
			now, id, kind, now)
		if err != nil {
			return err
		}
		affected, err := result.RowsAffected()
		if err != nil {
			return err
		}
		if affected != 1 {
			return fmt.Errorf("%w: code is no longer active", ErrConflict)
		}
		return s.auditActor(ctx, tx, actor, action, id, reason)
	})
	if err != nil {
		return err
	}
	s.logAuditActor(actor, action, id, reason)
	return nil
}

func scanCodeView(rows *sql.Rows, now int64) (CodeView, error) {
	var (
		item      CodeView
		userID    sql.NullInt64
		username  sql.NullString
		usedAt    sql.NullInt64
		revokedAt sql.NullInt64
	)
	if err := rows.Scan(&item.Kind, &item.ID, &userID, &username, &item.CreatedAt, &item.ExpiresAt, &usedAt, &revokedAt); err != nil {
		return CodeView{}, err
	}
	if item.Kind == "reset" && userID.Valid {
		item.Target = &CodeTarget{ID: userID.Int64, Username: username.String}
	}
	if usedAt.Valid {
		v := usedAt.Int64
		item.UsedAt = &v
		item.Status = "used"
	} else if revokedAt.Valid {
		v := revokedAt.Int64
		item.RevokedAt = &v
		item.Status = "revoked"
	} else if item.ExpiresAt <= now {
		item.Status = "expired"
	} else {
		item.Status = "active"
	}
	return item, nil
}

func encodeCodeCursor(createdAt int64, kind, id string) string {
	raw := strconv.FormatInt(createdAt, 10) + "|" + kind + "|" + id
	return base64.RawURLEncoding.EncodeToString([]byte(raw))
}

func decodeCodeCursor(cursor string) (int64, string, string, error) {
	decoded, err := base64.RawURLEncoding.DecodeString(cursor)
	if err != nil {
		return 0, "", "", fmt.Errorf("%w: invalid cursor", ErrInput)
	}
	parts := strings.Split(string(decoded), "|")
	if len(parts) != 3 {
		return 0, "", "", fmt.Errorf("%w: invalid cursor", ErrInput)
	}
	createdAt, err := strconv.ParseInt(parts[0], 10, 64)
	if err != nil || (parts[1] != "invite" && parts[1] != "reset") || parts[2] == "" {
		return 0, "", "", fmt.Errorf("%w: invalid cursor", ErrInput)
	}
	return createdAt, parts[1], parts[2], nil
}

// ListCodes returns paginated unified invite + reset code history ordered by
// (created_at DESC, kind DESC, id DESC).
func (s *Server) ListCodes(ctx context.Context, kind, status, cursor string, limit int) ([]CodeView, string, error) {
	if limit <= 0 {
		limit = defaultAdminPage
	}
	if limit > maxAdminPage {
		return nil, "", fmt.Errorf("%w: limit must be between 1 and %d", ErrInput, maxAdminPage)
	}
	now := s.now().Unix()
	query := `SELECT c.kind, c.id, c.user_id, u.username, c.created_at, c.expires_at, c.used_at, c.revoked_at
		FROM onetime_codes c
		LEFT JOIN users u ON u.id = c.user_id
		WHERE 1=1`
	params := []any{}

	switch strings.TrimSpace(kind) {
	case "", "all":
	case "invite", "reset":
		query += " AND c.kind = ?"
		params = append(params, strings.TrimSpace(kind))
	default:
		return nil, "", fmt.Errorf("%w: kind must be all, invite, or reset", ErrInput)
	}

	switch strings.TrimSpace(status) {
	case "", "all":
	case "active":
		query += " AND c.used_at IS NULL AND c.revoked_at IS NULL AND c.expires_at > ?"
		params = append(params, now)
	case "used":
		query += " AND c.used_at IS NOT NULL"
	case "revoked":
		query += " AND c.used_at IS NULL AND c.revoked_at IS NOT NULL"
	case "expired":
		query += " AND c.used_at IS NULL AND c.revoked_at IS NULL AND c.expires_at <= ?"
		params = append(params, now)
	default:
		return nil, "", fmt.Errorf("%w: status must be all, active, used, expired, or revoked", ErrInput)
	}

	if cursor != "" {
		cAt, cKind, cID, err := decodeCodeCursor(cursor)
		if err != nil {
			return nil, "", err
		}
		query += " AND (c.created_at < ? OR (c.created_at = ? AND (c.kind < ? OR (c.kind = ? AND c.id < ?))))"
		params = append(params, cAt, cAt, cKind, cKind, cID)
	}

	query += " ORDER BY c.created_at DESC, c.kind DESC, c.id DESC LIMIT ?"
	params = append(params, limit+1)

	rows, err := s.db.Reader().QueryContext(ctx, query, params...)
	if err != nil {
		return nil, "", err
	}
	defer rows.Close()

	items := make([]CodeView, 0, limit+1)
	for rows.Next() {
		item, err := scanCodeView(rows, now)
		if err != nil {
			return nil, "", err
		}
		items = append(items, item)
	}
	if err := rows.Err(); err != nil {
		return nil, "", err
	}
	next := ""
	if len(items) > limit {
		items = items[:limit]
		last := items[len(items)-1]
		next = encodeCodeCursor(last.CreatedAt, last.Kind, last.ID)
	}
	return items, next, nil
}

// LookupCodes returns the latest state for up to 100 composite (kind, id) keys.
func (s *Server) LookupCodes(ctx context.Context, keys []CodeKey) ([]CodeView, error) {
	if len(keys) == 0 {
		return []CodeView{}, nil
	}
	if len(keys) > maxAdminPage {
		return nil, fmt.Errorf("%w: at most %d keys are allowed", ErrInput, maxAdminPage)
	}
	seen := make(map[CodeKey]struct{}, len(keys))
	unique := make([]CodeKey, 0, len(keys))
	for _, k := range keys {
		if (k.Kind != "invite" && k.Kind != "reset") || k.ID == "" {
			return nil, fmt.Errorf("%w: invalid code key", ErrInput)
		}
		if _, ok := seen[k]; ok {
			continue
		}
		seen[k] = struct{}{}
		unique = append(unique, k)
	}
	clauses := make([]string, len(unique))
	params := make([]any, 0, len(unique)*2)
	for i, k := range unique {
		clauses[i] = "(c.kind = ? AND c.id = ?)"
		params = append(params, k.Kind, k.ID)
	}
	now := s.now().Unix()
	query := `SELECT c.kind, c.id, c.user_id, u.username, c.created_at, c.expires_at, c.used_at, c.revoked_at
		FROM onetime_codes c
		LEFT JOIN users u ON u.id = c.user_id
		WHERE ` + strings.Join(clauses, " OR ") + `
		ORDER BY c.created_at DESC, c.kind DESC, c.id DESC`
	rows, err := s.db.Reader().QueryContext(ctx, query, params...)
	if err != nil {
		return nil, err
	}
	defer rows.Close()

	items := make([]CodeView, 0, len(unique))
	for rows.Next() {
		item, err := scanCodeView(rows, now)
		if err != nil {
			return nil, err
		}
		items = append(items, item)
	}
	return items, rows.Err()
}

func (s *Server) ListIPs(ctx context.Context, bannedOnly bool) (IPList, error) {
	query := `SELECT ip_key, strikes, last_strike, COALESCE(banned_until, 0), COALESCE(last_reason, '') FROM ip_strikes`
	params := []any{}
	if bannedOnly {
		query += " WHERE banned_until IS NOT NULL AND banned_until > ?"
		params = append(params, s.now().Unix())
	}
	query += " ORDER BY COALESCE(banned_until, 0) DESC, last_strike DESC"
	rows, err := s.db.Reader().QueryContext(ctx, query, params...)
	if err != nil {
		return IPList{}, err
	}
	defer rows.Close()
	result := IPList{Items: []IPView{}}
	for rows.Next() {
		var view IPView
		if err := rows.Scan(&view.Key, &view.Strikes, &view.LastStrike, &view.BannedUntil, &view.Reason); err != nil {
			return IPList{}, err
		}
		result.Items = append(result.Items, view)
	}
	return result, rows.Err()
}

func (s *Server) BanIP(ctx context.Context, actor, ipText string, days int, reason string) (IPView, error) {
	key, err := s.ipKey(ipText)
	if err != nil {
		return IPView{}, fmt.Errorf("%w: %v", ErrInput, err)
	}
	if days <= 0 {
		days = 7
	}
	if days > 3650 {
		return IPView{}, fmt.Errorf("%w: days must be at most 3650", ErrInput)
	}
	reason, err = normalizeReason(reason, false)
	if err != nil {
		return IPView{}, err
	}
	if reason == "" {
		reason = "manual ban"
	}
	now := s.now()
	until := now.Add(time.Duration(days) * 24 * time.Hour).Unix()
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.ExecContext(ctx, `INSERT INTO ip_strikes(ip_key, strikes, last_strike, banned_until, last_reason)
  VALUES(?, 3, ?, ?, ?)
  ON CONFLICT(ip_key) DO UPDATE SET strikes=3, last_strike=excluded.last_strike,
    banned_until=excluded.banned_until, last_reason=excluded.last_reason`,
			key, now.Unix(), until, reason); err != nil {
			return err
		}
		return s.auditActor(ctx, tx, actor, "ip.ban", key, reason)
	})
	if err != nil {
		return IPView{}, err
	}
	s.logAuditActor(actor, "ip.ban", key, reason)
	return IPView{Key: key, Strikes: 3, LastStrike: now.Unix(), BannedUntil: until, Reason: reason}, nil
}

func (s *Server) UnbanIP(ctx context.Context, actor, ipText, reason string) (IPView, error) {
	key, err := s.ipKey(ipText)
	if err != nil {
		return IPView{}, fmt.Errorf("%w: %v", ErrInput, err)
	}
	reason, err = normalizeReason(reason, false)
	if err != nil {
		return IPView{}, err
	}
	if reason == "" {
		reason = "manual unban"
	}
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.ExecContext(ctx, "DELETE FROM ip_strikes WHERE ip_key = ?", key); err != nil {
			return err
		}
		return s.auditActor(ctx, tx, actor, "ip.unban", key, reason)
	})
	if err != nil {
		return IPView{}, err
	}
	s.logAuditActor(actor, "ip.unban", key, reason)
	return IPView{Key: key}, nil
}

func (s *Server) ListAudit(ctx context.Context, actorFilter, actionFilter, cursor string, limit int) ([]AuditEntry, string, error) {
	if limit <= 0 {
		limit = defaultAdminPage
	}
	if limit > maxAdminPage {
		return nil, "", fmt.Errorf("%w: limit must be between 1 and %d", ErrInput, maxAdminPage)
	}
	query := "SELECT id, at, actor, action, target, reason, result FROM root_audit WHERE 1=1"
	params := []any{}
	if a := strings.TrimSpace(actorFilter); a != "" {
		query += " AND actor = ?"
		params = append(params, a)
	}
	if act := strings.TrimSpace(actionFilter); act != "" {
		query += " AND action = ?"
		params = append(params, act)
	}
	if cursor != "" {
		at, id, err := parseAtIDCursor(cursor)
		if err != nil {
			return nil, "", err
		}
		query += " AND (at < ? OR (at = ? AND id < ?))"
		params = append(params, at, at, id)
	}
	query += " ORDER BY at DESC, id DESC LIMIT ?"
	params = append(params, limit+1)

	rows, err := s.db.Reader().QueryContext(ctx, query, params...)
	if err != nil {
		return nil, "", err
	}
	defer rows.Close()

	items := make([]AuditEntry, 0, limit)
	for rows.Next() {
		var item AuditEntry
		if err := rows.Scan(&item.ID, &item.At, &item.Actor, &item.Action, &item.Target, &item.Reason, &item.Result); err != nil {
			return nil, "", err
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
	return items[:limit], formatAtIDCursor(last.At, last.ID), nil
}

// RunFsck is host-CLI-only (never exposed over HTTP).
func (s *Server) RunFsck(ctx context.Context, actor string, apply bool) (maintenance.FsckReport, error) {
	if s.housekeeping == nil {
		return maintenance.FsckReport{}, fmt.Errorf("%w: maintenance is not configured", ErrUnavailable)
	}
	if apply {
		const action, target, reason = "fsck.apply", "filesystem", "quarantine unreferenced files"
		if err := s.db.Write(ctx, func(tx *sql.Tx) error {
			return s.auditActor(ctx, tx, actor, action, target, reason)
		}); err != nil {
			return maintenance.FsckReport{}, err
		}
		s.logAuditActor(actor, action, target, reason)
	}
	return s.housekeeping.Fsck(ctx, apply)
}

func parseAtIDCursor(cursor string) (int64, int64, error) {
	raw, err := base64.RawURLEncoding.DecodeString(cursor)
	atText, idText, ok := strings.Cut(string(raw), "|")
	at, atErr := strconv.ParseInt(atText, 10, 64)
	id, idErr := strconv.ParseInt(idText, 10, 64)
	if err != nil || !ok || atErr != nil || idErr != nil || id <= 0 {
		return 0, 0, fmt.Errorf("%w: invalid cursor", ErrInput)
	}
	return at, id, nil
}

func formatAtIDCursor(at, id int64) string {
	return base64.RawURLEncoding.EncodeToString([]byte(strconv.FormatInt(at, 10) + "|" + strconv.FormatInt(id, 10)))
}
