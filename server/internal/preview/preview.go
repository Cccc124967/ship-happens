//go:build linux

// Package preview signs short-lived preview URLs for the preview origin. A URL
// carries the file, the viewer, the access scope and an expiry, all covered by
// an HMAC so the preview host can validate it without a database lookup of the
// session.
package preview

import (
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"net/url"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"

	"transit/internal/config"
)

const keyLength = 32

var (
	ErrInput          = errors.New("invalid preview input")
	ErrNotPreviewable = errors.New("file type cannot be previewed")
	ErrSignature      = errors.New("invalid or expired preview signature")
)

// previewable keeps the browser-safe types. SVG and HTML are deliberately
// absent: they execute script when served inline.
var previewable = map[string]bool{
	"image/jpeg":      true,
	"image/png":       true,
	"image/gif":       true,
	"image/webp":      true,
	"application/pdf": true,
	"video/mp4":       true,
	"video/webm":      true,
}

// Service signs preview URLs with the per-installation key.
type Service struct {
	origin string
	key    []byte
	cfg    config.Config
	now    func() time.Time
}

// New loads the signing key from <dataDir>/preview.key, creating it on first
// boot with mode 0600.
func New(cfg config.Config, dataDir string) (*Service, error) {
	origin := strings.TrimRight(cfg.PreviewOrigin, "/")
	if origin == "" {
		return nil, fmt.Errorf("%w: preview_origin is required", ErrInput)
	}
	key, err := loadKey(filepath.Join(dataDir, "preview.key"))
	if err != nil {
		return nil, err
	}
	return &Service{cfg: cfg, origin: origin, key: key, now: time.Now}, nil
}

func loadKey(path string) ([]byte, error) {
	data, err := os.ReadFile(path)
	switch {
	case err == nil:
		if len(data) != keyLength {
			return nil, fmt.Errorf("preview key %s must hold %d bytes", path, keyLength)
		}
		return data, nil
	case !errors.Is(err, os.ErrNotExist):
		return nil, err
	}
	key := make([]byte, keyLength)
	if _, err := io.ReadFull(rand.Reader, key); err != nil {
		return nil, err
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o700); err != nil {
		return nil, err
	}
	if err := os.WriteFile(path, key, 0o600); err != nil {
		return nil, err
	}
	return key, nil
}

// Previewable reports whether the content type may be shown inline.
func (s *Service) Previewable(contentType string) bool {
	return previewable[baseType(contentType)]
}

// TTL picks the signed lifetime for the content type: video gets the longer
// window because players issue staggered range requests.
func (s *Service) TTL(contentType string) time.Duration {
	base := baseType(contentType)
	if base == "video/mp4" || base == "video/webm" {
		return s.cfg.Preview.VideoURLTTL.Duration
	}
	return s.cfg.Preview.URLTTL.Duration
}

// Sign returns a complete preview URL for one viewer and one access scope.
// The scope is part of the signature, so a public link can never be replayed
// as an owner link.
func (s *Service) Sign(fileID string, userID int64, scope string, contentType string) (string, error) {
	if !s.Previewable(contentType) {
		return "", ErrNotPreviewable
	}
	expires := s.now().Add(s.TTL(contentType)).Unix()
	nonce, err := randomHex(16)
	if err != nil {
		return "", err
	}
	query := url.Values{}
	query.Set("e", strconv.FormatInt(expires, 10))
	query.Set("u", strconv.FormatInt(userID, 10))
	query.Set("k", scope)
	query.Set("n", nonce)
	query.Set("s", s.mac(fileID, userID, scope, expires, nonce))
	return s.origin + "/p/" + fileID + "?" + query.Encode(), nil
}

// Verify checks a preview request. It is used by the preview host, which has no
// session and trusts only this signature.
func (s *Service) Verify(fileID string, userID int64, scope string, expires int64, nonce, signature string) error {
	if expires <= s.now().Unix() {
		return ErrSignature
	}
	expected := s.mac(fileID, userID, scope, expires, nonce)
	if !hmac.Equal([]byte(expected), []byte(signature)) {
		return ErrSignature
	}
	return nil
}

func (s *Service) mac(fileID string, userID int64, scope string, expires int64, nonce string) string {
	mac := hmac.New(sha256.New, s.key)
	fmt.Fprintf(mac, "%s\n%d\n%s\n%d\n%s", fileID, userID, scope, expires, nonce)
	return base64.RawURLEncoding.EncodeToString(mac.Sum(nil))
}

func baseType(contentType string) string {
	if index := strings.IndexByte(contentType, ';'); index >= 0 {
		contentType = contentType[:index]
	}
	return strings.ToLower(strings.TrimSpace(contentType))
}

func randomHex(size int) (string, error) {
	buffer := make([]byte, size)
	if _, err := io.ReadFull(rand.Reader, buffer); err != nil {
		return "", err
	}
	return hex.EncodeToString(buffer), nil
}
