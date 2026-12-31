// Package admin serves both the local root-only control socket (transitctl)
// and the focused HTTP /api/v1/admin endpoints backed by the same audited
// operations. Cross-account file mutations, account deletion, and host disk
// fsck stay strictly on the local root Unix socket.
package admin

import (
	"encoding/json"
	"fmt"
	"strconv"
	"strings"
	"time"
)

// Command names accepted on the control socket.
const (
	CmdInviteNew    = "invite.new"
	CmdUserReset    = "user.reset"
	CmdUserList     = "user.list"
	CmdUserShow     = "user.show"
	CmdUserQuota    = "user.quota"
	CmdUserLimit    = "user.limit"
	CmdUserRole     = "user.role"
	CmdUserFreeze   = "user.freeze"
	CmdUserUnfreeze = "user.unfreeze"
	CmdUserBan      = "user.ban"
	CmdUserUnban    = "user.unban"
	CmdUserDelete   = "user.delete"
	CmdIPList       = "ip.list"
	CmdIPBan        = "ip.ban"
	CmdIPUnban      = "ip.unban"
	CmdFsck         = "fsck.run"
)

// Request is one control command.
type Request struct {
	Command string          `json:"command"`
	Args    json.RawMessage `json:"args,omitempty"`
}

// Response carries either the command result or a single human-readable error.
type Response struct {
	OK    bool            `json:"ok"`
	Data  json.RawMessage `json:"data,omitempty"`
	Error string          `json:"error,omitempty"`
}

type InviteArgs struct {
	Expires string `json:"expires,omitempty"`
	Reason  string `json:"reason,omitempty"`
}

type UserArgs struct {
	Username string `json:"username"`
}

type QuotaArgs struct {
	Username   string `json:"username"`
	QuotaBytes int64  `json:"quota_bytes"`
	Reason     string `json:"reason"`
}

type RateLimitArgs struct {
	Username         string `json:"username"`
	UploadLimitBPS   int64  `json:"upload_limit_bps"`
	DownloadLimitBPS int64  `json:"download_limit_bps"`
	Reason           string `json:"reason"`
}

type RoleArgs struct {
	Username string `json:"username"`
	Role     string `json:"role"`
	Reason   string `json:"reason"`
}

type FreezeArgs struct {
	Username string `json:"username"`
	Reason   string `json:"reason"`
}

type UnfreezeArgs struct {
	Username string `json:"username"`
	Reason   string `json:"reason"`
}

type DeleteUserArgs struct {
	Username string `json:"username"`
	Reason   string `json:"reason"`
}

type IPArgs struct {
	IP     string `json:"ip"`
	Days   int    `json:"days,omitempty"`
	Reason string `json:"reason,omitempty"`
}

type CodeResult struct {
	ID        string `json:"id,omitempty"`
	Code      string `json:"code"`
	ExpiresAt int64  `json:"expires_at"`
}

// UserView is the account summary visible to administrators (no private filenames).
type UserView struct {
	ID                int64  `json:"id"`
	Username          string `json:"username"`
	Role              string `json:"role"`
	Status            string `json:"status"` // active, frozen, banned
	FrozenAt          int64  `json:"frozen_at,omitempty"`
	FrozenReason      string `json:"frozen_reason,omitempty"`
	QuotaBytes        int64  `json:"quota_bytes"`
	UsedBytes         int64  `json:"used_bytes"`
	UploadLimitBPS    int64  `json:"upload_limit_bps"`
	DownloadLimitBPS  int64  `json:"download_limit_bps"`
	Files             int64  `json:"files"`
	Folders           int64  `json:"folders,omitempty"`
	PublicFiles       int64  `json:"public_files,omitempty"`
	ActiveShares      int64  `json:"active_shares,omitempty"`
	ActiveSessions    int64  `json:"active_sessions,omitempty"`
	LoginDays         int64  `json:"login_days"`
	UploadCount       int64  `json:"upload_count"`
	UploadBytes       int64  `json:"upload_bytes"`
	DownloadCount     int64  `json:"download_count"`
	DownloadBytes     int64  `json:"download_bytes"`
	TotalTrafficBytes int64  `json:"total_traffic_bytes"`
	Traffic7dBytes    int64  `json:"traffic_7d_bytes"`
	Traffic30dBytes   int64  `json:"traffic_30d_bytes"`
	CreatedAt         int64  `json:"created_at"`
	LastLogin         int64  `json:"last_login"`
}

type UserList struct {
	Items []UserView `json:"items"`
}

type UserFilter struct {
	Query    string
	Status   string
	Role     string
	Inactive string
	Sort     string
	Cursor   string
	Limit    int
}

type IPView struct {
	Key         string `json:"key"`
	Strikes     int    `json:"strikes"`
	LastStrike  int64  `json:"last_strike"`
	BannedUntil int64  `json:"banned_until"`
	Reason      string `json:"reason"`
}

type IPList struct {
	Items []IPView `json:"items"`
}

type FsckArgs struct {
	Apply bool `json:"apply"`
}

// Overview summarizes site-wide accounts, storage, traffic, and security state.
type Overview struct {
	UsersTotal        int64  `json:"users_total"`
	UsersActive       int64  `json:"users_active"`
	UsersFrozen       int64  `json:"users_frozen"`
	UsersBanned       int64  `json:"users_banned"`
	AdminsTotal       int64  `json:"admins_total"`
	ActiveSessions    int64  `json:"active_sessions"`
	FilesTotal        int64  `json:"files_total"`
	UsedBytes         int64  `json:"used_bytes"`
	PublicTotal       int64  `json:"public_total"`
	ActiveShares      int64  `json:"active_shares"`
	DiskTotalBytes    uint64 `json:"disk_total_bytes"`
	DiskFreeBytes     uint64 `json:"disk_free_bytes"`
	BannedIPs         int64  `json:"banned_ips"`
	StrikeRecords     int64  `json:"strike_records"`
	UploadCount       int64  `json:"upload_count"`
	UploadBytes       int64  `json:"upload_bytes"`
	DownloadCount     int64  `json:"download_count"`
	DownloadBytes     int64  `json:"download_bytes"`
	TotalTrafficBytes int64  `json:"total_traffic_bytes"`
	Traffic7dBytes    int64  `json:"traffic_7d_bytes"`
	Traffic30dBytes   int64  `json:"traffic_30d_bytes"`
	BackupEnabled     bool   `json:"backup_enabled"`
}

// ConfigView exposes read-only operational settings from config.toml.
type ConfigView struct {
	PublicOrigin          string `json:"public_origin"`
	PreviewOrigin         string `json:"preview_origin"`
	CookieSecure          bool   `json:"cookie_secure"`
	DefaultQuotaBytes     int64  `json:"default_quota_bytes"`
	MinFreeDiskBytes      int64  `json:"min_free_disk_bytes"`
	MaxFileSizeBytes      int64  `json:"max_file_size_bytes"`
	UploadConcurrency     int    `json:"upload_concurrency"`
	DownloadConcurrency   int    `json:"download_concurrency"`
	IdleUploadTimeoutSec  int64  `json:"idle_upload_timeout_seconds"`
	RetentionDefaultSec   int64  `json:"retention_default_seconds"`
	RetentionMaxSec       int64  `json:"retention_max_seconds"`
	SessionTTLSec         int64  `json:"session_ttl_seconds"`
	PasswordMinLen        int    `json:"password_min_len"`
	InviteTTLSec          int64  `json:"invite_ttl_seconds"`
	ResetTTLSec           int64  `json:"reset_ttl_seconds"`
	ShareMaxExpirySec     int64  `json:"share_max_expiry_seconds"`
	PickupCodeLen         int    `json:"pickup_code_len"`
	PreviewURLTTLSec      int64  `json:"preview_url_ttl_seconds"`
	PreviewVideoTTLSec    int64  `json:"preview_video_ttl_seconds"`
	RateControlPer10s     int    `json:"rate_control_per_10s"`
	RateLoginFailPer15m   int    `json:"rate_login_fail_per15m"`
	RatePickupFailPer15m  int    `json:"rate_pickup_fail_per15m"`
	RateScanPerMin        int    `json:"rate_scan_per_min"`
	BanLANExempt          bool   `json:"ban_lan_exempt"`
	BackupEnabled         bool   `json:"backup_enabled"`
	BackupIntervalSec     int64  `json:"backup_interval_seconds"`
	BackupKeep            int    `json:"backup_keep"`
	TransfersRetentionSec int64  `json:"transfers_retention_seconds"`
}

// InviteView describes one invitation record without exposing its code or hash.
type InviteView struct {
	ID        string `json:"id"`
	Status    string `json:"status"` // active, used, expired
	CreatedAt int64  `json:"created_at"`
	ExpiresAt int64  `json:"expires_at"`
	UsedAt    *int64 `json:"used_at"`
}

// CodeTarget identifies the account bound to a password reset code.
type CodeTarget struct {
	ID       int64  `json:"id"`
	Username string `json:"username"`
}

// CodeView describes one invite or password reset code record without exposing
// its plaintext value or hash.
type CodeView struct {
	Kind      string      `json:"kind"` // invite, reset
	ID        string      `json:"id"`
	Target    *CodeTarget `json:"target"`
	Status    string      `json:"status"` // active, used, expired, revoked
	CreatedAt int64       `json:"created_at"`
	ExpiresAt int64       `json:"expires_at"`
	UsedAt    *int64      `json:"used_at"`
	RevokedAt *int64      `json:"revoked_at"`
}

// CodeKey identifies one code record by its composite (kind, id) key.
type CodeKey struct {
	Kind string
	ID   string
}

// TrafficPoint is one time bucket in the admin upload/download traffic series.
type TrafficPoint struct {
	Start         int64  `json:"start"`
	UploadBytes   *int64 `json:"upload_bytes"`
	DownloadBytes *int64 `json:"download_bytes"`
}

// TrafficSeries is the directional upload/download traffic response.
type TrafficSeries struct {
	Days            int            `json:"days"`
	TZOffsetMinutes int            `json:"tz_offset_minutes"`
	Bucket          string         `json:"bucket"` // hour, day
	Start           int64          `json:"start"`
	End             int64          `json:"end"`
	Complete        bool           `json:"complete"`
	UploadBytes     *int64         `json:"upload_bytes"`
	DownloadBytes   *int64         `json:"download_bytes"`
	TotalBytes      *int64         `json:"total_bytes"`
	Points          []TrafficPoint `json:"points"`
}

// SystemMetrics is a cached lightweight snapshot of service process vitals.
type SystemMetrics struct {
	CPUPercent    *float64 `json:"cpu_percent"`
	RSSBytes      *int64   `json:"rss_bytes"`
	TemperatureC  *float64 `json:"temperature_c"`
	UptimeSeconds *int64   `json:"uptime_seconds"`
	SampledAt     int64    `json:"sampled_at"`
}

// AuditEntry is one row from root_audit.
type AuditEntry struct {
	ID     int64  `json:"id"`
	At     int64  `json:"at"`
	Actor  string `json:"actor"`
	Action string `json:"action"`
	Target string `json:"target"`
	Reason string `json:"reason"`
	Result string `json:"result"`
}

// ParseDuration accepts Go duration syntax plus a trailing day unit such as "7d".
func ParseDuration(text string) (time.Duration, error) {
	text = strings.TrimSpace(text)
	if strings.HasSuffix(text, "d") {
		days, err := strconv.ParseFloat(strings.TrimSuffix(text, "d"), 64)
		if err != nil || days <= 0 {
			return 0, fmt.Errorf("invalid duration %q", text)
		}
		return time.Duration(days * float64(24*time.Hour)), nil
	}
	duration, err := time.ParseDuration(text)
	if err != nil || duration <= 0 {
		return 0, fmt.Errorf("invalid duration %q", text)
	}
	return duration, nil
}
