package httpapi

import (
	"context"
	"encoding/json"
	"io"
	"net/http"
	"net/http/httptest"
	"net/netip"
	"strings"
	"testing"
	"time"

	"transit/internal/auth"
	"transit/internal/config"
	"transit/internal/guard"
	"transit/internal/store"
)

func TestAccountHTTPFlowAndRestart(t *testing.T) {
	ctx := context.Background()
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
	directory := t.TempDir()
	db, err := store.Open(ctx, directory)
	if err != nil {
		t.Fatal(err)
	}
	defer func() { db.Close() }()
	accounts, err := auth.New(db, cfg)
	if err != nil {
		t.Fatal(err)
	}
	invite, err := accounts.NewInvite(ctx, 7*24*time.Hour)
	if err != nil {
		t.Fatal(err)
	}
	server := httptest.NewServer(New(cfg, Deps{Accounts: accounts, Protection: guard.New(cfg, db)}))
	defer func() { server.Close() }()
	request := func(method, path, body, token string, cookie *http.Cookie, origin string) *http.Response {
		t.Helper()
		r, err := http.NewRequest(method, server.URL+path, strings.NewReader(body))
		if err != nil {
			t.Fatal(err)
		}
		r.Host = "transit.example.com"
		if token != "" {
			r.Header.Set("Authorization", "Bearer "+token)
		}
		if cookie != nil {
			r.AddCookie(cookie)
		}
		if origin != "" {
			r.Header.Set("Origin", origin)
		}
		response, err := server.Client().Do(r)
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { response.Body.Close() })
		return response
	}
	response := request("POST", "/api/v1/register", `{"username":"Alice","password":"test-password-123","invite_code":"`+invite+`"}`, "", nil, "")
	if response.StatusCode != 201 {
		bytes, _ := io.ReadAll(response.Body)
		t.Fatalf("register: %s %s", response.Status, bytes)
	}
	response = request("POST", "/api/v1/login", `{"username":"ALICE","password":"test-password-123"}`, "", nil, "")
	if response.StatusCode != 200 {
		t.Fatal(response.Status)
	}
	var login auth.Login
	if err = json.NewDecoder(response.Body).Decode(&login); err != nil {
		t.Fatal(err)
	}
	cookies := response.Cookies()
	if len(cookies) != 1 {
		t.Fatalf("cookies: %v", cookies)
	}
	cookie := cookies[0]
	if !cookie.HttpOnly || !cookie.Secure || cookie.Domain != "" || cookie.SameSite != http.SameSiteLaxMode {
		t.Fatalf("cookie flags: %+v", cookie)
	}
	if cookie.MaxAge <= 0 || cookie.Expires.Unix() != login.ExpiresAt {
		t.Fatal("login without remember_me no longer issues a persistent cookie")
	}
	for _, remember := range []bool{false, true} {
		value := "false"
		if remember {
			value = "true"
		}
		before := time.Now()
		result := request("POST", "/api/v1/login", `{"username":"ALICE","password":"test-password-123","remember_me":`+value+`}`, "", nil, cfg.PublicOrigin)
		if result.StatusCode != http.StatusOK {
			t.Fatalf("login with remember_me=%t: %s", remember, result.Status)
		}
		var session auth.Login
		if err := json.NewDecoder(result.Body).Decode(&session); err != nil {
			t.Fatal(err)
		}
		wantTTL := 7 * 24 * time.Hour
		if session.ExpiresAt < before.Add(wantTTL).Unix() || session.ExpiresAt > time.Now().Add(wantTTL).Unix() {
			t.Fatalf("remember_me=%t: unexpected session expiry %d", remember, session.ExpiresAt)
		}
		cookies := result.Cookies()
		if len(cookies) != 1 {
			t.Fatal("login did not issue exactly one session cookie")
		}
		c := cookies[0]
		if c.Name != sessionCookie || c.Path != "/" || !c.HttpOnly || !c.Secure || c.Domain != "" || c.SameSite != http.SameSiteLaxMode {
			t.Fatal("login changed session cookie security attributes")
		}
		if remember {
			if c.MaxAge <= 0 || c.Expires.Unix() != session.ExpiresAt {
				t.Fatal("remembered login did not issue a cookie that expires with the session")
			}
		} else if c.MaxAge != 0 || !c.Expires.IsZero() {
			t.Fatal("ordinary login issued a persistent cookie")
		}
		if me := request("GET", "/api/v1/me", "", "", c, ""); me.StatusCode != http.StatusOK {
			t.Fatalf("remember_me=%t: cookie does not authenticate: %s", remember, me.Status)
		}
	}
	response = request("GET", "/api/v1/me", "", login.Token, nil, "")
	if response.StatusCode != 200 {
		t.Fatal(response.Status)
	}
	response = request("GET", "/api/v1/sessions", "", login.Token, nil, "")
	bytes, _ := io.ReadAll(response.Body)
	if response.StatusCode != 200 || strings.Contains(string(bytes), login.Token) || strings.Contains(string(bytes), "token_hash") {
		t.Fatalf("session list: %s %s", response.Status, bytes)
	}
	response = request("POST", "/api/v1/logout", "", "", cookie, "https://evil.example")
	if response.StatusCode != 403 {
		t.Fatal("cross-origin cookie write accepted")
	}
	response = request("POST", "/api/v1/logout", "", "", cookie, "")
	if response.StatusCode != 403 {
		t.Fatal("cookie write without Origin accepted")
	}

	server.Close()
	if err = db.Close(); err != nil {
		t.Fatal(err)
	}
	db, err = store.Open(ctx, directory)
	if err != nil {
		t.Fatal(err)
	}
	accounts, err = auth.New(db, cfg)
	if err != nil {
		t.Fatal(err)
	}
	server = httptest.NewServer(New(cfg, Deps{Accounts: accounts, Protection: guard.New(cfg, db)}))
	response = request("GET", "/api/v1/me", "", login.Token, nil, "")
	if response.StatusCode != 200 {
		t.Fatal("session failed after process restart")
	}
	response = request("POST", "/api/v1/logout", "", "", cookie, cfg.PublicOrigin)
	if response.StatusCode != 204 {
		t.Fatal(response.Status)
	}
	if cleared := response.Cookies(); len(cleared) != 1 || cleared[0].MaxAge != -1 {
		t.Fatal("logout did not clear cookie")
	}
	response = request("GET", "/api/v1/me", "", login.Token, nil, "")
	if response.StatusCode != 401 {
		t.Fatal("revoked bearer token accepted")
	}
}

func TestHTTPBoundary(t *testing.T) {
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
	cfg.TrustedProxies = []netip.Prefix{netip.MustParsePrefix("192.0.2.0/24")}
	db, err := store.Open(context.Background(), t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	handler := New(cfg, Deps{Protection: guard.New(cfg, db)})
	cases := []struct {
		name, peer, path, host, realIP string
		want                           int
	}{
		{"untrusted", "198.51.100.1:1234", "/api/v1/me", "transit.example.com", "127.0.0.1", 403},
		{"missing header", "192.0.2.1:1234", "/api/v1/me", "transit.example.com", "", 400},
		{"invalid header", "192.0.2.1:1234", "/api/v1/me", "transit.example.com", "1.2.3.4, 5.6.7.8", 400},
		{"preview host", "127.0.0.1:1234", "/api/v1/me", "view.example.com", "", 404},
		{"local health", "127.0.0.1:1234", "/healthz", "127.0.0.1", "untrusted", 200},
		{"remote health", "192.0.2.1:1234", "/healthz", "transit.example.com", "127.0.0.1", 403},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			request := httptest.NewRequest("GET", tc.path, nil)
			request.RemoteAddr, request.Host = tc.peer, tc.host
			if tc.realIP != "" {
				request.Header.Set("X-Real-IP", tc.realIP)
			}
			response := httptest.NewRecorder()
			handler.ServeHTTP(response, request)
			if response.Code != tc.want {
				t.Fatalf("got %d, want %d", response.Code, tc.want)
			}
		})
	}
}

func TestInvalidBodies(t *testing.T) {
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
	db, err := store.Open(context.Background(), t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	handler := New(cfg, Deps{Protection: guard.New(cfg, db)})
	for _, body := range []string{`{"unknown":1}`, `{} {}`, strings.Repeat("x", 65537)} {
		request := httptest.NewRequest("POST", "/api/v1/register", strings.NewReader(body))
		request.Host, request.RemoteAddr = "transit.example.com", "127.0.0.1:1234"
		response := httptest.NewRecorder()
		handler.ServeHTTP(response, request)
		if response.Code != 400 {
			t.Fatalf("invalid body accepted: %d", response.Code)
		}
	}
}
