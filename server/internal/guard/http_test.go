package guard

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync"
	"testing"
	"time"
)

func TestScanEscalationAndBanCoversDataAndHealth(t *testing.T) {
	g, _ := setup(t)
	g.cfg.Ban.LANExempt = false
	mux := http.NewServeMux()
	mux.Handle("/missing", g.ControlHandler(func(*http.Request) (int64, error) { return 0, nil },
		http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) { http.Error(w, "original response", 404) })))
	mux.HandleFunc("/content", func(w http.ResponseWriter, r *http.Request) { w.WriteHeader(200) })
	mux.HandleFunc("/healthz", func(w http.ResponseWriter, r *http.Request) { w.WriteHeader(200) })
	server := httptest.NewServer(g.Middleware(mux))
	defer server.Close()
	for i := 1; i <= 22; i++ {
		response, err := server.Client().Get(server.URL + "/missing")
		if err != nil {
			t.Fatal(err)
		}
		data, err := io.ReadAll(response.Body)
		response.Body.Close()
		if err != nil {
			t.Fatal(err)
		}
		want := 404
		if i >= 20 {
			want = 429
		}
		if i == 22 {
			want = 403
		}
		if response.StatusCode != want {
			t.Fatalf("request %d: status %d, body %s", i, response.StatusCode, data)
		}
		if i >= 20 {
			var payload struct{ Error map[string]any }
			if err := json.Unmarshal(data, &payload); err != nil {
				t.Fatalf("mixed guard/original body: %s", data)
			}
			if response.Header.Get("Retry-After") == "" {
				t.Fatal("missing Retry-After")
			}
			if i == 21 && payload.Error["warning"] == nil {
				t.Fatal("missing second-strike warning")
			}
			if i == 22 && (payload.Error["banned_until"] == nil || !response.Close) {
				t.Fatalf("missing ban expiry or connection close: %s, close=%v", data, response.Close)
			}
		}
	}
	for _, path := range []string{"/content", "/healthz"} {
		response, err := server.Client().Get(server.URL + path)
		if err != nil {
			t.Fatal(err)
		}
		response.Body.Close()
		if response.StatusCode != 403 {
			t.Fatalf("ban bypass via %s: %d", path, response.StatusCode)
		}
	}
}

func TestThreeConcurrentRangeClientsDoNotConsumeControlBudget(t *testing.T) {
	g, db := setup(t)
	identify := func(*http.Request) (int64, error) { return 42, nil }
	payload := bytes.Repeat([]byte("test data "), 1024)
	mux := http.NewServeMux()
	mux.Handle("/content", g.DownloadHandler(identify, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		http.ServeContent(w, r, "file.txt", time.Unix(1, 0), bytes.NewReader(payload))
	})))
	mux.Handle("/control", g.ControlHandler(identify, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) { w.WriteHeader(204) })))
	server := httptest.NewServer(g.Middleware(mux))
	defer server.Close()
	var wait sync.WaitGroup
	failures := make(chan error, 3)
	for i := 0; i < 3; i++ {
		wait.Add(1)
		go func() {
			defer wait.Done()
			for j := 0; j < 25; j++ {
				request, _ := http.NewRequest("GET", server.URL+"/content", nil)
				request.Header.Set("Range", "bytes=10-109")
				response, err := server.Client().Do(request)
				if err != nil {
					failures <- err
					return
				}
				data, err := io.ReadAll(response.Body)
				response.Body.Close()
				if err != nil || response.StatusCode != 206 || !bytes.Equal(data, payload[10:110]) {
					failures <- fmt.Errorf("Range response status=%d bytes=%d error=%v", response.StatusCode, len(data), err)
					return
				}
			}
		}()
	}
	wait.Wait()
	close(failures)
	for err := range failures {
		t.Error(err)
	}
	for i := 0; i < 51; i++ {
		response, err := server.Client().Get(server.URL + "/control")
		if err != nil {
			t.Fatal(err)
		}
		response.Body.Close()
		want := 204
		if i == 50 {
			want = 429
		}
		if response.StatusCode != want {
			t.Fatalf("control budget at %d: %d", i, response.StatusCode)
		}
	}
	var count int
	if err := db.Reader().QueryRow("SELECT COUNT(*) FROM ip_strikes").Scan(&count); err != nil || count != 0 {
		t.Fatalf("Range recorded strikes: %d %v", count, err)
	}
}

func TestDownloadSlotsReleaseOnceAndAcrossAccounts(t *testing.T) {
	g, _ := setup(t)
	var wait sync.WaitGroup
	releases := make(chan func(), 8)
	decisions := make(chan *Decision, 8)
	for i := 0; i < 8; i++ {
		wait.Add(1)
		go func() {
			defer wait.Done()
			release, decision := g.AcquireDownload(1)
			if decision != nil {
				decisions <- decision
				return
			}
			releases <- release
		}()
	}
	wait.Wait()
	close(releases)
	close(decisions)
	if len(releases) != 3 || len(decisions) != 5 {
		t.Fatalf("slots=%d rejected=%d", len(releases), len(decisions))
	}
	other, decision := g.AcquireDownload(2)
	if decision != nil {
		t.Fatal("other account blocked")
	}
	other()
	for release := range releases {
		release()
		release()
	}
	g.mu.Lock()
	remaining := len(g.downloads)
	g.mu.Unlock()
	if remaining != 0 {
		t.Fatalf("slots leaked=%d", remaining)
	}
}

func TestCancelledDownloadReleasesSlotAndFlushWorks(t *testing.T) {
	g, _ := setup(t)
	started := make(chan struct{})
	handler := g.DownloadHandler(func(*http.Request) (int64, error) { return 1, nil },
		http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			w.WriteHeader(200)
			if err := http.NewResponseController(w).Flush(); err != nil {
				t.Error(err)
			}
			close(started)
			<-r.Context().Done()
		}))
	server := httptest.NewServer(g.Middleware(handler))
	defer server.Close()
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	request, _ := http.NewRequestWithContext(ctx, "GET", server.URL, nil)
	response, err := server.Client().Do(request)
	if err != nil {
		t.Fatal(err)
	}
	<-started
	cancel()
	response.Body.Close()
	deadline := time.Now().Add(time.Second)
	for {
		g.mu.Lock()
		active := g.downloads[1]
		g.mu.Unlock()
		if active == 0 {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("cancelled request retained slot")
		}
		time.Sleep(time.Millisecond)
	}
}

func TestDatabaseFailureRejectsRequest(t *testing.T) {
	g, db := setup(t)
	db.Close()
	request := httptest.NewRequest("GET", "/", nil)
	request.RemoteAddr = "127.0.0.1:1234"
	response := httptest.NewRecorder()
	g.Middleware(http.HandlerFunc(func(http.ResponseWriter, *http.Request) { t.Fatal("request passed without ban check") })).ServeHTTP(response, request)
	if response.Code != 503 || !strings.Contains(response.Body.String(), "protection_unavailable") {
		t.Fatalf("%d %s", response.Code, response.Body.String())
	}
}
