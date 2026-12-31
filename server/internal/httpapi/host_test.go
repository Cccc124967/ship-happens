package httpapi

import (
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"testing"

	"transit/internal/config"
)

// 反代通常只转发 `$host`（不带端口），而浏览器的 Origin 带着地址栏里的端口。
// 两边都按主机名比较，才能在 8443 上正常登录而不必改反代配置。
func TestAllowRequestIgnoresPort(t *testing.T) {
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
	cfg.PublicOrigin = "https://file.example.com:8443"
	cfg.PreviewOrigin = "https://view.example.com:8443"
	origin, err := url.Parse(cfg.PublicOrigin)
	if err != nil {
		t.Fatal(err)
	}
	api := &API{cfg: cfg, host: strings.ToLower(origin.Hostname())}

	cases := []struct {
		name   string
		host   string
		origin string
		want   int
	}{
		{"proxy drops port, browser keeps it", "file.example.com", "https://file.example.com:8443", http.StatusOK},
		{"proxy forwards port too", "file.example.com:8443", "https://file.example.com:8443", http.StatusOK},
		{"foreign origin", "file.example.com", "https://evil.example.com:8443", http.StatusForbidden},
		{"foreign host", "evil.example.com", "https://evil.example.com:8443", http.StatusNotFound},
	}
	for _, test := range cases {
		t.Run(test.name, func(t *testing.T) {
			r := httptest.NewRequest(http.MethodPost, "https://file.example.com/api/v1/login", nil)
			r.Host = test.host
			r.Header.Set("Origin", test.origin)
			w := httptest.NewRecorder()
			allowed := api.allowRequest(w, r)
			if allowed != (test.want == http.StatusOK) {
				t.Fatalf("allowRequest = %v, want %v", allowed, test.want == http.StatusOK)
			}
			if w.Code != test.want {
				t.Fatalf("status = %d, want %d", w.Code, test.want)
			}
		})
	}
}

func TestHostOnly(t *testing.T) {
	cases := map[string]string{
		"File.Example.COM":      "file.example.com",
		"file.example.com:8443": "file.example.com",
		"file.example.com:443":  "file.example.com",
		"[2001:db8::1]:8443":    "2001:db8::1",
		"[2001:db8::1]":         "2001:db8::1",
		"2001:db8::1":           "2001:db8::1",
	}
	for input, want := range cases {
		if got := hostOnly(input); got != want {
			t.Errorf("hostOnly(%q) = %q, want %q", input, got, want)
		}
	}
}
