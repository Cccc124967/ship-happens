package httpapi

import (
	"context"
	"encoding/json"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"transit/internal/auth"
	"transit/internal/config"
	"transit/internal/guard"
	"transit/internal/store"
)

func TestGuardIntegratesAccountIdentityAndLoginFailures(t *testing.T) {
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
	cfg.Rate.ControlPer10s = 3
	db, err := store.Open(context.Background(), t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	accounts, err := auth.New(db, cfg)
	if err != nil {
		t.Fatal(err)
	}
	invite, err := accounts.NewInvite(context.Background(), time.Hour)
	if err != nil {
		t.Fatal(err)
	}
	if _, err = accounts.Register(context.Background(), "Alice", "password-12345", invite); err != nil {
		t.Fatal(err)
	}
	first, err := accounts.Login(context.Background(), "Alice", "password-12345", "")
	if err != nil {
		t.Fatal(err)
	}
	second, err := accounts.Login(context.Background(), "Alice", "password-12345", "")
	if err != nil {
		t.Fatal(err)
	}
	handler := New(cfg, Deps{Accounts: accounts, Protection: guard.New(cfg, db)})
	request := func(method, path, body, value, ip string) *httptest.ResponseRecorder {
		t.Helper()
		r := httptest.NewRequest(method, path, strings.NewReader(body))
		r.Host = "transit.example.com"
		r.RemoteAddr = "172.18.0.1:1234"
		r.Header.Set("X-Real-IP", ip)
		if value != "" {
			r.Header.Set("Authorization", "Bearer "+value)
		}
		response := httptest.NewRecorder()
		handler.ServeHTTP(response, r)
		return response
	}
	for i, value := range []string{first.Token, second.Token, first.Token, second.Token} {
		ip := "198.51.100.1"
		if i%2 == 1 {
			ip = "198.51.100.2"
		}
		response := request("GET", "/api/v1/me", "", value, ip)
		want := 200
		if i == 3 {
			want = 429
		}
		if response.Code != want {
			t.Fatalf("account request %d got %d body=%s", i, response.Code, response.Body.String())
		}
	}
	// The unknown-path handler consumes control budget even when the path ends in content.
	handler = New(cfg, Deps{Accounts: accounts, Protection: guard.New(cfg, db)})
	for i := 0; i < 4; i++ {
		response := request("GET", "/fake/content", "", first.Token, "203.0.113.1")
		want := 404
		if i == 3 {
			want = 429
		}
		if response.Code != want {
			t.Fatalf("path classification request %d status=%d", i, response.Code)
		}
	}
	cfg.Rate.ControlPer10s = 50
	cfg.Rate.ScanPerMin = 1
	handler = New(cfg, Deps{Accounts: accounts, Protection: guard.New(cfg, db)})
	for i := 0; i < 5; i++ {
		body := `{"username":"Unknown","password":"wrong"}`
		response := request("POST", "/api/v1/login", body, "", "203.0.113.9")
		want := 401
		if i == 4 {
			want = 429
		}
		if response.Code != want {
			t.Fatalf("login failure %d status=%d body=%s", i, response.Code, response.Body.String())
		}
		var payload map[string]any
		if err := json.Unmarshal(response.Body.Bytes(), &payload); err != nil {
			t.Fatal(err)
		}
	}
	var strikes int
	if err := db.Reader().QueryRow("SELECT strikes FROM ip_strikes WHERE ip_key='203.0.113.9'").Scan(&strikes); err != nil || strikes != 1 {
		t.Fatalf("credential failure double counted: %d %v", strikes, err)
	}
}
