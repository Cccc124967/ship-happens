//go:build linux

package httpapi

import (
	"bufio"
	"context"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"transit/internal/auth"
	"transit/internal/config"
	"transit/internal/events"
	"transit/internal/guard"
	"transit/internal/store"
)

func readFrame(t *testing.T, reader *bufio.Reader) string {
	t.Helper()
	var lines []string
	for {
		line, err := reader.ReadString('\n')
		if err != nil {
			t.Fatalf("read event stream: %v", err)
		}
		line = strings.TrimRight(line, "\r\n")
		if line == "" {
			return strings.Join(lines, "\n")
		}
		lines = append(lines, line)
	}
}

func TestEventStreamPushesAccountChanges(t *testing.T) {
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
	db, err := store.Open(ctx, t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()
	accounts, err := auth.New(db, cfg)
	if err != nil {
		t.Fatal(err)
	}
	invite, err := accounts.NewInvite(ctx, time.Hour)
	if err != nil {
		t.Fatal(err)
	}
	user, err := accounts.Register(ctx, "streamer", "stream-password-123", invite)
	if err != nil {
		t.Fatal(err)
	}
	session, err := accounts.Login(ctx, "streamer", "stream-password-123", "")
	if err != nil {
		t.Fatal(err)
	}
	hub := events.New()
	defer hub.Close()
	server := httptest.NewServer(New(cfg, Deps{Accounts: accounts, Protection: guard.New(cfg, db), Events: hub}))
	defer server.Close()

	anonymous, err := http.NewRequestWithContext(ctx, http.MethodGet, server.URL+"/api/v1/events", nil)
	if err != nil {
		t.Fatal(err)
	}
	anonymous.Host = "transit.example.com"
	response, err := server.Client().Do(anonymous)
	if err != nil {
		t.Fatal(err)
	}
	response.Body.Close()
	if response.StatusCode != http.StatusUnauthorized {
		t.Fatalf("anonymous stream got %d", response.StatusCode)
	}

	request, err := http.NewRequestWithContext(ctx, http.MethodGet, server.URL+"/api/v1/events", nil)
	if err != nil {
		t.Fatal(err)
	}
	request.Host = "transit.example.com"
	request.Header.Set("Authorization", "Bearer "+session.Token)
	stream, err := server.Client().Do(request)
	if err != nil {
		t.Fatal(err)
	}
	defer stream.Body.Close()
	if stream.StatusCode != http.StatusOK {
		t.Fatalf("stream got %d", stream.StatusCode)
	}
	if contentType := stream.Header.Get("Content-Type"); !strings.HasPrefix(contentType, "text/event-stream") {
		t.Fatalf("unexpected content type %q", contentType)
	}

	reader := bufio.NewReader(stream.Body)
	if first := readFrame(t, reader); !strings.Contains(first, "event: resync") {
		t.Fatalf("first frame was %q", first)
	}
	hub.Publish(user.ID)
	if next := readFrame(t, reader); !strings.Contains(next, "event: change") {
		t.Fatalf("second frame was %q", next)
	}
}
