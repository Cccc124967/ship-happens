package config

import (
	"fmt"
	"net"
	"net/netip"
	"net/url"
	"strconv"
	"strings"
	"time"
)

func (cfg *Config) validate() error {
	public, publicHost, err := parseOrigin(cfg.PublicOrigin)
	if err != nil {
		return fmt.Errorf("public_origin: %w", err)
	}
	preview, previewHost, err := parseOrigin(cfg.PreviewOrigin)
	if err != nil {
		return fmt.Errorf("preview_origin: %w", err)
	}
	if strings.TrimSuffix(publicHost, ".") == strings.TrimSuffix(previewHost, ".") {
		return fmt.Errorf("preview_origin must use a different hostname from public_origin")
	}
	cfg.PublicOrigin, cfg.PreviewOrigin = public, preview

	host, port, err := net.SplitHostPort(cfg.Bind)
	if err != nil {
		return fmt.Errorf("bind must be a host and port: %w", err)
	}
	if _, err := parsePort(port); err != nil {
		return fmt.Errorf("bind: %w", err)
	}
	if _, err := netip.ParseAddr(host); host != "" && err != nil && !isDNSName(host) {
		return fmt.Errorf("bind has an invalid hostname")
	}
	if strings.TrimSpace(cfg.DataDir) == "" || strings.ContainsRune(cfg.DataDir, 0) {
		return fmt.Errorf("data_dir must be a nonempty path")
	}
	if strings.TrimSpace(cfg.BackupDir) == "" || strings.ContainsRune(cfg.BackupDir, 0) {
		return fmt.Errorf("backup_dir must be a nonempty path")
	}
	if strings.TrimSpace(cfg.CtlSocket) == "" || strings.ContainsRune(cfg.CtlSocket, 0) {
		return fmt.Errorf("ctl_socket must be a nonempty path")
	}

	for index, prefix := range cfg.TrustedProxies {
		if prefix.Addr().Is4In6() {
			if prefix.Bits() < 96 {
				return fmt.Errorf("trusted_proxies[%d]: invalid IPv4-mapped CIDR", index)
			}
			prefix = netip.PrefixFrom(prefix.Addr().Unmap(), prefix.Bits()-96)
		}
		cfg.TrustedProxies[index] = prefix.Masked()
	}

	return cfg.validateLimits()
}

func (cfg Config) validateLimits() error {
	for _, option := range []struct {
		key   string
		value time.Duration
	}{
		{"retention.default", cfg.Retention.Default.Duration},
		{"retention.max", cfg.Retention.Max.Duration},
		{"auth.session_ttl", cfg.Auth.SessionTTL.Duration},
		{"codes.invite_ttl", cfg.Codes.InviteTTL.Duration},
		{"codes.reset_ttl", cfg.Codes.ResetTTL.Duration},
		{"transfer.idle_upload_timeout", cfg.Transfer.IdleUploadTimeout.Duration},
		{"ban.decay", cfg.Ban.Decay.Duration},
		{"share.max_expiry", cfg.Share.MaxExpiry.Duration},
		{"share.pickup_lock_for", cfg.Share.PickupLockFor.Duration},
		{"preview.url_ttl", cfg.Preview.URLTTL.Duration},
		{"preview.video_url_ttl", cfg.Preview.VideoURLTTL.Duration},
		{"backup.interval", cfg.Backup.Interval.Duration},
		{"log.transfers_retention", cfg.Log.TransfersRetention.Duration},
	} {
		if option.value <= 0 {
			return fmt.Errorf("%s must be positive", option.key)
		}
	}

	for _, option := range []struct {
		key   string
		value int64
	}{
		{"quota.default_bytes", cfg.Quota.DefaultBytes},
		{"transfer.max_file_size", int64(cfg.Transfer.MaxFileSize)},
		{"transfer.upload_concurrency", int64(cfg.Transfer.UploadConcurrency)},
		{"transfer.download_concurrency", int64(cfg.Transfer.DownloadConcurrency)},
		{"rate.control_per_10s", int64(cfg.Rate.ControlPer10s)},
		{"rate.login_fail_per_15m", int64(cfg.Rate.LoginFailPer15m)},
		{"rate.pickup_fail_per_15m", int64(cfg.Rate.PickupFailPer15m)},
		{"rate.scan_per_min", int64(cfg.Rate.ScanPerMin)},
		{"share.pickup_fail_lock", int64(cfg.Share.PickupFailLock)},
		{"backup.keep", int64(cfg.Backup.Keep)},
	} {
		if option.value <= 0 {
			return fmt.Errorf("%s must be positive", option.key)
		}
	}

	if cfg.Retention.Max.Duration > maxRetention {
		return fmt.Errorf("retention.max must be at most %s", maxRetention)
	}
	if cfg.Retention.Default.Duration > cfg.Retention.Max.Duration {
		return fmt.Errorf("retention.default must be at most retention.max")
	}
	if cfg.Auth.PasswordMinLen < minPasswordLength {
		return fmt.Errorf("auth.password_min_len must be at least %d", minPasswordLength)
	}
	if cfg.Ban.IPv6Prefix < 1 || cfg.Ban.IPv6Prefix > 128 {
		return fmt.Errorf("ban.ipv6_prefix must be between 1 and 128")
	}
	if len(cfg.Ban.Steps) != 3 {
		return fmt.Errorf("ban.steps must contain exactly three durations")
	}
	var previous time.Duration
	for _, step := range cfg.Ban.Steps {
		if step.Duration <= previous {
			return fmt.Errorf("ban.steps must be positive and strictly increasing")
		}
		previous = step.Duration
	}
	if cfg.Share.MaxExpiry.Duration > maxShareAge {
		return fmt.Errorf("share.max_expiry must be at most %s", maxShareAge)
	}
	if cfg.Share.PickupCodeLen < minPickupCodeLength {
		return fmt.Errorf("share.pickup_code_len must be at least %d", minPickupCodeLength)
	}
	return nil
}

func parseOrigin(value string) (string, string, error) {
	parsed, err := url.Parse(value)
	if err != nil || parsed.Scheme != "https" || parsed.Hostname() == "" ||
		parsed.Path != "" || parsed.User != nil || strings.ContainsAny(value, "?#%") ||
		strings.HasSuffix(parsed.Host, ":") {
		return "", "", fmt.Errorf("expected a complete https origin with no path, query or fragment")
	}

	hostname := strings.ToLower(parsed.Hostname())
	bracketed := strings.HasPrefix(parsed.Host, "[")
	if addr, err := netip.ParseAddr(hostname); err == nil {
		if bracketed != addr.Is6() || addr.Is4In6() {
			return "", "", fmt.Errorf("invalid IP address in origin")
		}
		hostname = addr.String()
	} else if bracketed || !isDNSName(hostname) || hasNumericLastLabel(hostname) {
		return "", "", fmt.Errorf("invalid hostname")
	}

	host := hostname
	if strings.ContainsRune(hostname, ':') {
		host = "[" + hostname + "]"
	}
	if rawPort := parsed.Port(); rawPort != "" {
		port, err := parsePort(rawPort)
		if err != nil {
			return "", "", err
		}
		if port != 443 {
			host = net.JoinHostPort(hostname, strconv.Itoa(int(port)))
		}
	}
	return "https://" + host, hostname, nil
}

func parsePort(value string) (uint64, error) {
	port, err := strconv.ParseUint(value, 10, 16)
	if err != nil || port == 0 {
		return 0, fmt.Errorf("port must be between 1 and 65535")
	}
	return port, nil
}

func isDNSName(host string) bool {
	host = strings.TrimSuffix(host, ".")
	if len(host) > 253 {
		return false
	}
	for _, label := range strings.Split(host, ".") {
		if label == "" || len(label) > 63 || label[0] == '-' || label[len(label)-1] == '-' {
			return false
		}
		for _, char := range strings.ToLower(label) {
			if (char < 'a' || char > 'z') && (char < '0' || char > '9') && char != '-' {
				return false
			}
		}
	}
	return true
}

// Browsers interpret numeric last labels as IPv4. Require the standard
// dotted-decimal spelling so an IPv4 alias cannot be a second origin host.
func hasNumericLastLabel(host string) bool {
	domain := strings.TrimSuffix(host, ".")
	label := domain[strings.LastIndexByte(domain, '.')+1:]
	if strings.HasPrefix(label, "0x") {
		return strings.Trim(label[2:], "0123456789abcdef") == ""
	}
	return strings.Trim(label, "0123456789") == ""
}
