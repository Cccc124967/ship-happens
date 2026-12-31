//go:build linux

package preview

import (
	"errors"
	"net/url"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"

	"transit/internal/config"
)

func setup(t *testing.T) (*Service, config.Config) {
	t.Helper()
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
	service, err := New(cfg, t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	return service, cfg
}

type signed struct {
	fileID    string
	userID    int64
	scope     string
	expires   int64
	nonce     string
	signature string
}

func parse(t *testing.T, link string) signed {
	t.Helper()
	parsed, err := url.Parse(link)
	if err != nil {
		t.Fatal(err)
	}
	query := parsed.Query()
	expires, err := strconv.ParseInt(query.Get("e"), 10, 64)
	if err != nil {
		t.Fatal(err)
	}
	userID, err := strconv.ParseInt(query.Get("u"), 10, 64)
	if err != nil {
		t.Fatal(err)
	}
	return signed{
		fileID:    strings.TrimPrefix(parsed.Path, "/p/"),
		userID:    userID,
		scope:     query.Get("k"),
		expires:   expires,
		nonce:     query.Get("n"),
		signature: query.Get("s"),
	}
}

func (s signed) verify(service *Service) error {
	return service.Verify(s.fileID, s.userID, s.scope, s.expires, s.nonce, s.signature)
}

func TestSignVerifyRoundTrip(t *testing.T) {
	service, cfg := setup(t)
	link, err := service.Sign("0123456789abcdef0123456789abcdef", 7, "owner", "image/png")
	if err != nil {
		t.Fatal(err)
	}
	if !strings.HasPrefix(link, strings.TrimRight(cfg.PreviewOrigin, "/")+"/p/") {
		t.Fatalf("link = %q", link)
	}
	item := parse(t, link)
	if item.scope != "owner" || item.userID != 7 {
		t.Fatalf("item = %+v", item)
	}
	if err := item.verify(service); err != nil {
		t.Fatalf("verify = %v", err)
	}

	// Every signed field is covered by the MAC.
	for name, mutate := range map[string]func(*signed){
		"file":   func(s *signed) { s.fileID = "ffffffffffffffffffffffffffffffff" },
		"user":   func(s *signed) { s.userID = 8 },
		"scope":  func(s *signed) { s.scope = "public" },
		"expiry": func(s *signed) { s.expires += 60 },
		"nonce":  func(s *signed) { s.nonce = "00000000000000000000000000000000" },
	} {
		tampered := item
		mutate(&tampered)
		if err := tampered.verify(service); !errors.Is(err, ErrSignature) {
			t.Fatalf("tampered %s = %v, want ErrSignature", name, err)
		}
	}
}

func TestVerifyRejectsExpired(t *testing.T) {
	service, _ := setup(t)
	link, err := service.Sign("0123456789abcdef0123456789abcdef", 7, "owner", "application/pdf")
	if err != nil {
		t.Fatal(err)
	}
	item := parse(t, link)
	service.now = func() time.Time { return time.Unix(item.expires+1, 0) }
	if err := item.verify(service); !errors.Is(err, ErrSignature) {
		t.Fatalf("expired = %v, want ErrSignature", err)
	}
}

func TestKeyIsPersistentAndPrivate(t *testing.T) {
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
	dataDir := t.TempDir()
	first, err := New(cfg, dataDir)
	if err != nil {
		t.Fatal(err)
	}
	second, err := New(cfg, dataDir)
	if err != nil {
		t.Fatal(err)
	}
	if string(first.key) != string(second.key) {
		t.Fatal("the signing key must survive a restart")
	}
	info, err := os.Stat(filepath.Join(dataDir, "preview.key"))
	if err != nil {
		t.Fatal(err)
	}
	if info.Mode().Perm() != 0o600 {
		t.Fatalf("key mode = %v, want 0600", info.Mode().Perm())
	}

	link, err := first.Sign("0123456789abcdef0123456789abcdef", 1, "owner", "image/webp")
	if err != nil {
		t.Fatal(err)
	}
	if err := parse(t, link).verify(second); err != nil {
		t.Fatalf("signature from a previous process = %v", err)
	}
}

func TestPreviewableAndTTL(t *testing.T) {
	service, cfg := setup(t)
	allowed := []string{"image/jpeg", "image/png", "image/gif", "image/webp", "application/pdf", "video/mp4", "video/webm", "IMAGE/PNG; charset=binary"}
	for _, contentType := range allowed {
		if !service.Previewable(contentType) {
			t.Fatalf("%q should be previewable", contentType)
		}
	}
	for _, contentType := range []string{"image/svg+xml", "text/html", "application/octet-stream", ""} {
		if service.Previewable(contentType) {
			t.Fatalf("%q must not be previewable", contentType)
		}
	}
	if _, err := service.Sign("0123456789abcdef0123456789abcdef", 1, "owner", "text/html"); !errors.Is(err, ErrNotPreviewable) {
		t.Fatalf("sign html = %v, want ErrNotPreviewable", err)
	}
	if got := service.TTL("video/mp4"); got != cfg.Preview.VideoURLTTL.Duration {
		t.Fatalf("video ttl = %v", got)
	}
	if got := service.TTL("image/png"); got != cfg.Preview.URLTTL.Duration {
		t.Fatalf("image ttl = %v", got)
	}
}
