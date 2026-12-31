package httpapi

import (
	"bytes"
	"context"
	"database/sql"
	"encoding/json"
	"io"
	"net/http"
	"net/http/httptest"
	"testing"
	"time"

	"transit/internal/auth"
	"transit/internal/config"
	"transit/internal/guard"
	"transit/internal/storage"
	"transit/internal/store"
	"transit/internal/upload"
)

func TestResumableUploadHTTPFlow(t *testing.T) {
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
	t.Cleanup(func() { db.Close() })
	files, err := storage.New(directory)
	if err != nil {
		t.Fatal(err)
	}
	accounts, err := auth.New(db, cfg)
	if err != nil {
		t.Fatal(err)
	}
	uploads := upload.New(cfg, db, files)
	invite, err := accounts.NewInvite(ctx, time.Hour)
	if err != nil {
		t.Fatal(err)
	}
	server := httptest.NewServer(New(cfg, Deps{Accounts: accounts, Protection: guard.New(cfg, db), Uploads: uploads}))
	t.Cleanup(server.Close)

	call := func(method, path string, body io.Reader, token string, headers map[string]string) *http.Response {
		t.Helper()
		r, err := http.NewRequest(method, server.URL+path, body)
		if err != nil {
			t.Fatal(err)
		}
		r.Host = "transit.example.com"
		if token != "" {
			r.Header.Set("Authorization", "Bearer "+token)
		}
		for key, value := range headers {
			r.Header.Set(key, value)
		}
		response, err := server.Client().Do(r)
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { response.Body.Close() })
		return response
	}
	jsonCall := func(method, path, payload, token string) *http.Response {
		return call(method, path, bytes.NewBufferString(payload), token, map[string]string{"Content-Type": "application/json"})
	}

	jsonCall("POST", "/api/v1/register", `{"username":"alice","password":"test-password-123","invite_code":"`+invite+`"}`, "")
	response := jsonCall("POST", "/api/v1/login", `{"username":"alice","password":"test-password-123"}`, "")
	if response.StatusCode != 200 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("login: %s %s", response.Status, body)
	}
	var login auth.Login
	if err := json.NewDecoder(response.Body).Decode(&login); err != nil {
		t.Fatal(err)
	}
	token := login.Token

	payload := []byte("hello world!")
	response = jsonCall("POST", "/api/v1/uploads", `{"name":"note.txt","size":12}`, token)
	if response.StatusCode != 201 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("create: %s %s", response.Status, body)
	}
	var created upload.Upload
	if err := json.NewDecoder(response.Body).Decode(&created); err != nil {
		t.Fatal(err)
	}
	if created.ID == "" || created.Size != int64(len(payload)) || created.Received != 0 {
		t.Fatalf("unexpected session: %+v", created)
	}
	if got := response.Header.Get("Location"); got != "/api/v1/uploads/"+created.ID {
		t.Fatalf("location %q", got)
	}

	response = call("HEAD", "/api/v1/uploads/"+created.ID, nil, token, nil)
	if response.StatusCode != 200 {
		t.Fatalf("head: %s", response.Status)
	}
	if offset, length := response.Header.Get("Upload-Offset"), response.Header.Get("Upload-Length"); offset != "0" || length != "12" {
		t.Fatalf("head headers offset=%q length=%q", offset, length)
	}

	response = call("PATCH", "/api/v1/uploads/"+created.ID, bytes.NewReader(payload[:7]), token,
		map[string]string{"Upload-Offset": "0"})
	if response.StatusCode != 204 || response.Header.Get("Upload-Offset") != "7" {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("partial patch: %s %s", response.Status, body)
	}

	response = call("PATCH", "/api/v1/uploads/"+created.ID, bytes.NewReader(payload[7:]), token,
		map[string]string{"Upload-Offset": "0"})
	if response.StatusCode != 409 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("stale offset: %s %s", response.Status, body)
	}

	response = call("PATCH", "/api/v1/uploads/"+created.ID, bytes.NewReader(payload[7:]), token,
		map[string]string{"Upload-Offset": "7"})
	if response.StatusCode != 204 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("final patch: %s %s", response.Status, body)
	}
	if got := response.Header.Get("X-File-Id"); got != created.ID {
		t.Fatalf("file id %q", got)
	}
	info, err := files.Stat(created.ID)
	if err != nil {
		t.Fatal(err)
	}
	if info.Size() != int64(len(payload)) {
		t.Fatalf("on-disk size %d", info.Size())
	}
	if response := call("HEAD", "/api/v1/uploads/"+created.ID, nil, token, nil); response.StatusCode != 404 {
		t.Fatalf("finished upload is still addressable: %s", response.Status)
	}

	response = jsonCall("POST", "/api/v1/uploads", `{"name":"cancel.bin","size":100}`, token)
	if response.StatusCode != 201 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("create for abort: %s %s", response.Status, body)
	}
	var doomed upload.Upload
	if err := json.NewDecoder(response.Body).Decode(&doomed); err != nil {
		t.Fatal(err)
	}
	if response := call("DELETE", "/api/v1/uploads/"+doomed.ID, nil, token, nil); response.StatusCode != 204 {
		t.Fatalf("abort: %s", response.Status)
	}
	if response := call("DELETE", "/api/v1/uploads/"+doomed.ID, nil, token, nil); response.StatusCode != 404 {
		t.Fatalf("second abort: %s", response.Status)
	}
	var used int64
	if err := db.Reader().QueryRow("SELECT used_bytes FROM users WHERE username_key = 'ALICE'").Scan(&used); err != nil {
		t.Fatal(err)
	}
	if used != int64(len(payload)) {
		t.Fatalf("usage after abort %d", used)
	}

	if err := db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.Exec("UPDATE users SET quota_bytes = 4 WHERE username_key = 'ALICE'")
		return err
	}); err != nil {
		t.Fatal(err)
	}
	if response := jsonCall("POST", "/api/v1/uploads", `{"name":"big.bin","size":8}`, token); response.StatusCode != 403 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("quota rejection: %s %s", response.Status, body)
	}
	if response := jsonCall("POST", "/api/v1/uploads", `{"name":"anon.bin","size":8}`, ""); response.StatusCode != 401 {
		t.Fatalf("anonymous upload: %s", response.Status)
	}
}
