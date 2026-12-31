package config

import (
	"errors"
	"io/fs"
	"net/netip"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
	"time"
)

const validOrigins = `
public_origin = "https://transit.example.com"
preview_origin = "https://view.example.com"
`

func TestExampleConfig(t *testing.T) {
	cfg, err := Load(filepath.Join("..", "..", "config.example.toml"))
	if err != nil {
		t.Fatal(err)
	}
	want := defaults()
	want.PublicOrigin = "https://transit.example.com"
	want.PreviewOrigin = "https://view.example.com"
	want.TrustedProxies = []netip.Prefix{netip.MustParsePrefix("172.18.0.0/16")}
	if !reflect.DeepEqual(cfg, want) {
		t.Errorf("sample differs from defaults\ngot  %+v\nwant %+v", cfg, want)
	}
}

func TestDecodeDefaults(t *testing.T) {
	cfg, err := decode(strings.NewReader(validOrigins))
	if err != nil {
		t.Fatal(err)
	}
	want := defaults()
	want.PublicOrigin = "https://transit.example.com"
	want.PreviewOrigin = "https://view.example.com"
	if !reflect.DeepEqual(cfg, want) {
		t.Errorf("unexpected defaults\ngot  %+v\nwant %+v", cfg, want)
	}
}

func TestDecodeOverrides(t *testing.T) {
	cfg, err := decode(strings.NewReader(`
public_origin = "https://TRANSIT.EXAMPLE.COM:443"
preview_origin = "https://view.example.com:8443"
trusted_proxies = ["192.0.2.10/24", "::ffff:198.51.100.2/120", "2001:db8::2/64"]

[quota]
min_free_disk = "512 MiB"

[transfer]
upload_concurrency = 4

[ban]
steps = ["30s", "2m", "24h"]
lan_exempt = false

[backup]
enabled = false
`))
	if err != nil {
		t.Fatal(err)
	}

	if cfg.PublicOrigin != "https://transit.example.com" || cfg.PreviewOrigin != "https://view.example.com:8443" {
		t.Errorf("unexpected origins: %q and %q", cfg.PublicOrigin, cfg.PreviewOrigin)
	}
	wantProxies := []netip.Prefix{
		netip.MustParsePrefix("192.0.2.0/24"),
		netip.MustParsePrefix("198.51.100.0/24"),
		netip.MustParsePrefix("2001:db8::/64"),
	}
	if !reflect.DeepEqual(cfg.TrustedProxies, wantProxies) {
		t.Errorf("trusted proxies: got %v, want %v", cfg.TrustedProxies, wantProxies)
	}
	if cfg.Quota.MinFreeDisk != 512<<20 || cfg.Quota.DefaultBytes != 30<<30 {
		t.Errorf("unexpected quota configuration: %+v", cfg.Quota)
	}
	if cfg.Transfer.UploadConcurrency != 4 || cfg.Transfer.DownloadConcurrency != 3 {
		t.Errorf("unexpected transfer configuration: %+v", cfg.Transfer)
	}
	wantSteps := []Duration{{30 * time.Second}, {2 * time.Minute}, {24 * time.Hour}}
	if !reflect.DeepEqual(cfg.Ban.Steps, wantSteps) || cfg.Ban.LANExempt {
		t.Errorf("unexpected ban configuration: %+v", cfg.Ban)
	}
	if cfg.Backup.Enabled {
		t.Error("explicit backup.enabled = false did not override the default")
	}
}

func TestDecodeRejectsInvalidSettings(t *testing.T) {
	cases := []struct {
		name  string
		input string
		key   string
	}{
		{"missing origin", "", "public_origin"},
		{"missing preview origin", "public_origin = 'https://transit.example.com'", "preview_origin"},
		{"HTTP origin", strings.Replace(validOrigins, "https://transit", "http://transit", 1), "public_origin"},
		{"trailing slash", strings.Replace(validOrigins, "view.example.com", "view.example.com/", 1), "preview_origin"},
		{"empty fragment", strings.Replace(validOrigins, "view.example.com", "view.example.com#", 1), "preview_origin"},
		{"credentials", strings.Replace(validOrigins, "view.example.com", "user@view.example.com", 1), "preview_origin"},
		{"same host across ports", strings.Replace(validOrigins, "view.example.com", "TRANSIT.example.com.:8443", 1), "preview_origin"},
		{"IPv4 alias", strings.Replace(validOrigins, "view.example.com", "127.1", 1), "preview_origin"},
		{"unbracketed IPv6", strings.Replace(validOrigins, "view.example.com", "2001:db8::1:8443", 1), "preview_origin"},
		{"invalid bind port", validOrigins + "bind = '0.0.0.0:65536'", "bind"},
		{"invalid CIDR", validOrigins + "trusted_proxies = ['192.0.2.1/33']", "trusted_proxies"},
		{"obsolete bandwidth setting", validOrigins + "[transfer]\nbandwidth_limit = '10MiB'", "transfer.bandwidth_limit"},
		{"unitless duration", validOrigins + "[backup]\ninterval = 24", "backup.interval"},
		{"invalid size unit", validOrigins + "[quota]\nmin_free_disk = '5GB'", "quota.min_free_disk"},
		{"overflowing size", validOrigins + "[transfer]\nmax_file_size = '8388608TiB'", "transfer.max_file_size"},
		{"retention exceeds max", validOrigins + "[retention]\nmax = '24h'", "retention.default"},
		{"retention max exceeds plan", validOrigins + "[retention]\nmax = '721h'", "retention.max"},
		{"share exceeds plan", validOrigins + "[share]\nmax_expiry = '721h'", "share.max_expiry"},
		{"zero rate limit", validOrigins + "[rate]\nscan_per_min = 0", "rate.scan_per_min"},
		{"zero concurrency", validOrigins + "[transfer]\nupload_concurrency = 0", "transfer.upload_concurrency"},
		{"ban step count", validOrigins + "[ban]\nsteps = ['1m', '10m']", "ban.steps"},
		{"ban step order", validOrigins + "[ban]\nsteps = ['10m', '1m', '168h']", "ban.steps"},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			_, err := decode(strings.NewReader(tc.input))
			if err == nil || !strings.Contains(err.Error(), tc.key) {
				t.Errorf("got %v, want error mentioning %q", err, tc.key)
			}
		})
	}
}

func TestLoadMissingFile(t *testing.T) {
	_, err := Load(filepath.Join(t.TempDir(), "missing.toml"))
	if !errors.Is(err, fs.ErrNotExist) {
		t.Errorf("got %v, want fs.ErrNotExist", err)
	}
}
