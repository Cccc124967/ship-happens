package config

import (
	"fmt"
	"io"
	"net/netip"
	"os"
	"strings"

	"github.com/BurntSushi/toml"
)

const DefaultPath = "/etc/transit/config.toml"

type Config struct {
	PublicOrigin   string          `toml:"public_origin"`
	PreviewOrigin  string          `toml:"preview_origin"`
	Bind           string          `toml:"bind"`
	DataDir        string          `toml:"data_dir"`
	BackupDir      string          `toml:"backup_dir"`
	CtlSocket      string          `toml:"ctl_socket"`
	TrustedProxies []netip.Prefix  `toml:"trusted_proxies"`
	CookieSecure   bool            `toml:"cookie_secure"`
	Retention      RetentionConfig `toml:"retention"`
	Quota          QuotaConfig     `toml:"quota"`
	Auth           AuthConfig      `toml:"auth"`
	Codes          CodesConfig     `toml:"codes"`
	Transfer       TransferConfig  `toml:"transfer"`
	Rate           RateConfig      `toml:"rate"`
	Ban            BanConfig       `toml:"ban"`
	Share          ShareConfig     `toml:"share"`
	Preview        PreviewConfig   `toml:"preview"`
	Backup         BackupConfig    `toml:"backup"`
	Log            LogConfig       `toml:"log"`
}

type RetentionConfig struct {
	Default Duration `toml:"default"`
	Max     Duration `toml:"max"`
}

type QuotaConfig struct {
	DefaultBytes int64    `toml:"default_bytes"`
	MinFreeDisk  ByteSize `toml:"min_free_disk"`
}

type AuthConfig struct {
	SessionTTL     Duration `toml:"session_ttl"`
	PasswordMinLen int      `toml:"password_min_len"`
}

type CodesConfig struct {
	InviteTTL Duration `toml:"invite_ttl"`
	ResetTTL  Duration `toml:"reset_ttl"`
}

type TransferConfig struct {
	MaxFileSize         ByteSize `toml:"max_file_size"`
	UploadConcurrency   int      `toml:"upload_concurrency"`
	DownloadConcurrency int      `toml:"download_concurrency"`
	IdleUploadTimeout   Duration `toml:"idle_upload_timeout"`
}

type RateConfig struct {
	ControlPer10s    int `toml:"control_per_10s"`
	LoginFailPer15m  int `toml:"login_fail_per_15m"`
	PickupFailPer15m int `toml:"pickup_fail_per_15m"`
	ScanPerMin       int `toml:"scan_per_min"`
}

type BanConfig struct {
	Steps      []Duration `toml:"steps"`
	Decay      Duration   `toml:"decay"`
	IPv6Prefix int        `toml:"ipv6_prefix"`
	LANExempt  bool       `toml:"lan_exempt"`
}

type ShareConfig struct {
	MaxExpiry      Duration `toml:"max_expiry"`
	PickupCodeLen  int      `toml:"pickup_code_len"`
	PickupFailLock int      `toml:"pickup_fail_lock"`
	PickupLockFor  Duration `toml:"pickup_lock_for"`
}

type PreviewConfig struct {
	URLTTL      Duration `toml:"url_ttl"`
	VideoURLTTL Duration `toml:"video_url_ttl"`
}

type BackupConfig struct {
	Enabled  bool     `toml:"enabled"`
	Interval Duration `toml:"interval"`
	Keep     int      `toml:"keep"`
}

type LogConfig struct {
	TransfersRetention Duration `toml:"transfers_retention"`
}

// Load reads a TOML file, applies defaults for omitted options, and validates the result.
func Load(path string) (Config, error) {
	file, err := os.Open(path)
	if err != nil {
		return Config{}, fmt.Errorf("open config: %w", err)
	}
	defer file.Close()

	cfg, err := decode(file)
	if err != nil {
		return Config{}, fmt.Errorf("config %q: %w", path, err)
	}
	return cfg, nil
}

func decode(reader io.Reader) (Config, error) {
	cfg := defaults()
	metadata, err := toml.NewDecoder(reader).Decode(&cfg)
	if err != nil {
		return Config{}, err
	}

	if unknown := metadata.Undecoded(); len(unknown) > 0 {
		names := make([]string, 0, len(unknown))
		for _, key := range unknown {
			names = append(names, key.String())
		}
		return Config{}, fmt.Errorf("unknown settings: %s", strings.Join(names, ", "))
	}

	if err := cfg.validate(); err != nil {
		return Config{}, err
	}
	return cfg, nil
}
