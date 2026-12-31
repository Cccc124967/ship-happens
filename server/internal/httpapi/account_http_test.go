package httpapi

import (
	"bytes"
	"context"
	"database/sql"
	"encoding/json"
	"io"
	"net/http"
	"net/http/httptest"
	"strconv"
	"testing"
	"time"

	"transit/internal/auth"
	"transit/internal/config"
	"transit/internal/files"
	"transit/internal/guard"
	"transit/internal/notices"
	"transit/internal/storage"
	"transit/internal/store"
	"transit/internal/transfer"
	"transit/internal/upload"
)

func TestNoticesAndAccountDeletion(t *testing.T) {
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
	disk, err := storage.New(directory)
	if err != nil {
		t.Fatal(err)
	}
	accounts, err := auth.New(db, cfg)
	if err != nil {
		t.Fatal(err)
	}
	noticeService := notices.New(db)
	server := httptest.NewServer(New(cfg, Deps{
		Accounts:   accounts,
		Protection: guard.New(cfg, db),
		Uploads:    upload.New(cfg, db, disk),
		Files:      files.New(cfg, db, disk),
		Streaming:  transfer.New(),
		Notices:    noticeService,
	}))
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

	invite, err := accounts.NewInvite(ctx, time.Hour)
	if err != nil {
		t.Fatal(err)
	}
	if response := jsonCall("POST", "/api/v1/register",
		`{"username":"alice","password":"test-password-123","invite_code":"`+invite+`"}`, ""); response.StatusCode != 201 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("register: %s %s", response.Status, body)
	}
	response := jsonCall("POST", "/api/v1/login", `{"username":"alice","password":"test-password-123"}`, "")
	var login auth.Login
	if err := json.NewDecoder(response.Body).Decode(&login); err != nil {
		t.Fatal(err)
	}
	userToken := login.Token

	// A root operator left a notice.
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.Exec("INSERT INTO notices(user_id, at, message) VALUES(?,?,?)", login.User.ID, time.Now().Unix(), "frozen earlier by root")
		return err
	}); err != nil {
		t.Fatal(err)
	}

	response = call("GET", "/api/v1/notices", nil, userToken, nil)
	if response.StatusCode != 200 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("notices: %s %s", response.Status, body)
	}
	var listing struct {
		Items []notices.Notice `json:"items"`
	}
	if err := json.NewDecoder(response.Body).Decode(&listing); err != nil {
		t.Fatal(err)
	}
	if len(listing.Items) != 1 || listing.Items[0].ReadAt != nil {
		t.Fatalf("notices = %+v", listing.Items)
	}
	noticeID := listing.Items[0].ID

	if response := call("POST", "/api/v1/notices/"+strconv.FormatInt(noticeID, 10)+"/read", nil, userToken, nil); response.StatusCode != 204 {
		t.Fatalf("dismiss = %s", response.Status)
	}
	if response := call("POST", "/api/v1/notices/999999/read", nil, userToken, nil); response.StatusCode != 404 {
		t.Fatalf("dismiss missing = %s", response.Status)
	}
	response = call("GET", "/api/v1/me", nil, userToken, nil)
	var me auth.User
	if err := json.NewDecoder(response.Body).Decode(&me); err != nil {
		t.Fatal(err)
	}
	if me.UnreadNotices != 0 {
		t.Fatalf("unread after dismiss = %d", me.UnreadNotices)
	}

	// Upload something so deletion has a file to queue.
	response = jsonCall("POST", "/api/v1/uploads", `{"name":"gone.txt","size":5}`, userToken)
	var created upload.Upload
	if err := json.NewDecoder(response.Body).Decode(&created); err != nil {
		t.Fatal(err)
	}
	if response := call("PATCH", "/api/v1/uploads/"+created.ID, bytes.NewReader([]byte("12345")), userToken,
		map[string]string{"Upload-Offset": "0"}); response.StatusCode != 204 {
		t.Fatalf("upload bytes = %s", response.Status)
	}

	// Wrong confirmation and wrong password are rejected.
	if response := jsonCall("DELETE", "/api/v1/account", `{"password":"test-password-123","confirmation":"nope"}`, userToken); response.StatusCode != 400 {
		t.Fatalf("wrong phrase = %s", response.Status)
	}
	if response := jsonCall("DELETE", "/api/v1/account", `{"password":"wrong-password","confirmation":"delete my account"}`, userToken); response.StatusCode != 403 {
		t.Fatalf("wrong password = %s", response.Status)
	}
	if response := jsonCall("DELETE", "/api/v1/account", `{"password":"test-password-123","confirmation":"delete my account"}`, userToken); response.StatusCode != 204 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("delete account: %s %s", response.Status, body)
	}

	// The session is gone and the files are queued for disk deletion.
	if response := call("GET", "/api/v1/me", nil, userToken, nil); response.StatusCode != 401 {
		t.Fatalf("me after deletion = %s", response.Status)
	}
	var queued int
	if err := db.Reader().QueryRow("SELECT COUNT(*) FROM deletion_queue WHERE file_id = ?", created.ID).Scan(&queued); err != nil {
		t.Fatal(err)
	}
	if queued != 1 {
		t.Fatalf("deletion queue rows = %d", queued)
	}
	var users int
	if err := db.Reader().QueryRow("SELECT COUNT(*) FROM users").Scan(&users); err != nil {
		t.Fatal(err)
	}
	if users != 0 {
		t.Fatalf("users left = %d", users)
	}
}
