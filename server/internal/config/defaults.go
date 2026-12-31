package config

import "time"

const (
	maxRetention        = 30 * 24 * time.Hour
	maxShareAge         = 30 * 24 * time.Hour
	minPasswordLength   = 12
	minPickupCodeLength = 32
)

func defaults() Config {
	return Config{
		Bind:         "0.0.0.0:8080",
		DataDir:      "/data",
		BackupDir:    "/backup",
		CtlSocket:    "/run/transit/ctl.sock",
		CookieSecure: true,
		Retention: RetentionConfig{
			Default: Duration{maxRetention},
			Max:     Duration{maxRetention},
		},
		Quota: QuotaConfig{
			DefaultBytes: 30 << 30,
			MinFreeDisk:  5 << 30,
		},
		Auth: AuthConfig{
			SessionTTL:     Duration{7 * 24 * time.Hour},
			PasswordMinLen: minPasswordLength,
		},
		Codes: CodesConfig{
			InviteTTL: Duration{7 * 24 * time.Hour},
			ResetTTL:  Duration{24 * time.Hour},
		},
		Transfer: TransferConfig{
			MaxFileSize:         8 << 30,
			UploadConcurrency:   2,
			DownloadConcurrency: 3,
			IdleUploadTimeout:   Duration{24 * time.Hour},
		},
		Rate: RateConfig{
			ControlPer10s:    50,
			LoginFailPer15m:  5,
			PickupFailPer15m: 5,
			ScanPerMin:       20,
		},
		Ban: BanConfig{
			Steps:      []Duration{{time.Minute}, {10 * time.Minute}, {7 * 24 * time.Hour}},
			Decay:      Duration{24 * time.Hour},
			IPv6Prefix: 64,
			LANExempt:  true,
		},
		Share: ShareConfig{
			MaxExpiry:      Duration{maxShareAge},
			PickupCodeLen:  minPickupCodeLength,
			PickupFailLock: 10,
			PickupLockFor:  Duration{time.Hour},
		},
		Preview: PreviewConfig{
			URLTTL:      Duration{5 * time.Minute},
			VideoURLTTL: Duration{2 * time.Hour},
		},
		Backup: BackupConfig{
			Enabled:  true,
			Interval: Duration{24 * time.Hour},
			Keep:     7,
		},
		Log: LogConfig{
			TransfersRetention: Duration{90 * 24 * time.Hour},
		},
	}
}
