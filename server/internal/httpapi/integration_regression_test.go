package httpapi

import (
	"context"
	"database/sql"
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"

	"transit/internal/auth"
	"transit/internal/config"
	"transit/internal/files"
	"transit/internal/folders"
	"transit/internal/guard"
	"transit/internal/notices"
	"transit/internal/preview"
	"transit/internal/sharing"
	"transit/internal/storage"
	"transit/internal/store"
	"transit/internal/upload"
)

type integrationFixture struct {
	db         *store.Store
	accounts   *auth.Service
	protection *guard.Guard
	handler    http.Handler
	login      auth.Login
}

func newIntegrationFixture(t *testing.T) *integrationFixture {
	t.Helper()
	ctx := context.Background()
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
	cfg.Transfer.UploadConcurrency = 1
	cfg.Transfer.DownloadConcurrency = 1
	cfg.Quota.MinFreeDisk = 0
	dir := t.TempDir()
	db, err := store.Open(ctx, dir)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { db.Close() })
	disk, err := storage.New(dir)
	if err != nil {
		t.Fatal(err)
	}
	accounts, err := auth.New(db, cfg)
	if err != nil {
		t.Fatal(err)
	}
	invite, err := accounts.NewInvite(ctx, time.Hour)
	if err != nil {
		t.Fatal(err)
	}
	if _, err = accounts.Register(ctx, "reviewer", "test-password-123", invite); err != nil {
		t.Fatal(err)
	}
	login, err := accounts.Login(ctx, "reviewer", "test-password-123", "")
	if err != nil {
		t.Fatal(err)
	}
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.Exec("INSERT INTO users(username,username_key,pw_hash,quota_bytes,created_at) VALUES('outsider','outsider','unused',1000,1)")
		return err
	}); err != nil {
		t.Fatal(err)
	}
	protection := guard.New(cfg, db)
	signer, err := preview.New(cfg, dir)
	if err != nil {
		t.Fatal(err)
	}
	handler := New(cfg, Deps{Accounts: accounts, Protection: protection, Uploads: upload.New(cfg, db, disk), Files: files.New(cfg, db, disk), Folders: folders.New(db), Public: sharing.NewPublic(cfg, db, disk), Shares: sharing.New(cfg, db, disk), Preview: signer, Notices: notices.New(db)})
	return &integrationFixture{db, accounts, protection, handler, login}
}

func (f *integrationFixture) call(method, path, payload string) *httptest.ResponseRecorder {
	if strings.HasPrefix(path, "/") {
		path = "https://transit.example.com" + path
	}
	r := httptest.NewRequest(method, path, strings.NewReader(payload))
	r.RemoteAddr = "127.0.0.1:12345"
	r.Header.Set("Authorization", "Bearer "+f.login.Token)
	if method == "PATCH" {
		r.Header.Set("Upload-Offset", "0")
	}
	w := httptest.NewRecorder()
	f.handler.ServeHTTP(w, r)
	return w
}

func requireStatus(t *testing.T, w *httptest.ResponseRecorder, status int) {
	t.Helper()
	if w.Code != status {
		t.Fatalf("status = %d, want %d: %s", w.Code, status, w.Body)
	}
}

func TestTransferLimitsAtHTTPEndpoints(t *testing.T) {
	f := newIntegrationFixture(t)
	create := func() string {
		w := f.call("POST", "/api/v1/uploads", `{"name":"sample.png","size":32}`)
		requireStatus(t, w, 201)
		var u upload.Upload
		if err := json.Unmarshal(w.Body.Bytes(), &u); err != nil {
			t.Fatal(err)
		}
		return u.ID
	}
	first := create()
	w := f.call("POST", "/api/v1/uploads", `{"name":"other.png","size":32}`)
	requireStatus(t, w, 429)
	if !strings.Contains(w.Body.String(), "upload_concurrency") {
		t.Fatal(w.Body)
	}
	requireStatus(t, f.call("DELETE", "/api/v1/uploads/"+first, ""), 204)
	id := create()
	requireStatus(t, f.call("PATCH", "/api/v1/uploads/"+id, string(pngPayload())), 204)
	next := create() // Finalization frees the slot, too.
	requireStatus(t, f.call("DELETE", "/api/v1/uploads/"+next, ""), 204)
	requireStatus(t, f.call("PUT", "/api/v1/files/"+id+"/public", ""), 200)
	w = f.call("POST", "/api/v1/files/"+id+"/shares", `{"requires_code":false,"expires_in":"24h"}`)
	requireStatus(t, w, 201)
	var sh sharing.Created
	if err := json.Unmarshal(w.Body.Bytes(), &sh); err != nil {
		t.Fatal(err)
	}
	w = f.call("POST", "/api/v1/files/"+id+"/preview-url", "")
	requireStatus(t, w, 200)
	var signed struct {
		URL string `json:"url"`
	}
	if err := json.Unmarshal(w.Body.Bytes(), &signed); err != nil {
		t.Fatal(err)
	}
	paths := []string{"/api/v1/files/" + id + "/content", "/api/v1/public/" + id + "/content", "/api/v1/s/" + sh.Token + "/content", signed.URL}
	release, decision := f.protection.AcquireDownload(f.login.User.ID)
	if decision != nil {
		t.Fatal(decision)
	}
	for _, path := range paths {
		requireStatus(t, f.call("GET", path, ""), 429)
	}
	release()
	for _, path := range paths {
		requireStatus(t, f.call("GET", path, ""), 200)
		requireStatus(t, f.call("HEAD", path, ""), 200)
	}
	// Failed reads must not leak the account's slot.
	requireStatus(t, f.call("GET", "/api/v1/files/00000000000000000000000000000000/content", ""), 404)
	requireStatus(t, f.call("GET", paths[0], ""), 200)
}

func TestWrongCurrentPasswordKeepsSession(t *testing.T) {
	f := newIntegrationFixture(t)
	w := f.call("POST", "/api/v1/password", `{"current_password":"typo","new_password":"new-password-123"}`)
	requireStatus(t, w, 403)
	if !strings.Contains(w.Body.String(), "invalid_password") {
		t.Fatal(w.Body)
	}
	requireStatus(t, f.call("GET", "/api/v1/me", ""), 200)
}

func TestRevokeAllOtherSessionsAcrossPages(t *testing.T) {
	f := newIntegrationFixture(t)
	ctx := context.Background()
	other, err := f.accounts.Login(ctx, "reviewer", "test-password-123", "")
	if err != nil {
		t.Fatal(err)
	}
	// Populate more than one API page without repeatedly hashing passwords.
	if err := f.db.Write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.Exec("INSERT INTO sessions(token_hash,id,user_id,created_at,expires_at) SELECT 'foreign','foreign',id,1,? FROM users WHERE username='outsider'", time.Now().Add(time.Hour).Unix()); err != nil {
			return err
		}
		for i := 0; i < 105; i++ {
			if _, err := tx.Exec("INSERT INTO sessions(token_hash,id,user_id,created_at,expires_at) VALUES(?,?,?,?,?)", []byte(fmt.Sprint("seed", i)), fmt.Sprintf("%032x", i), f.login.User.ID, time.Now().Unix(), time.Now().Add(time.Hour).Unix()); err != nil {
				return err
			}
		}
		return nil
	}); err != nil {
		t.Fatal(err)
	}
	// A database failure must not report success or partially revoke devices.
	if err := f.db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.Exec("CREATE TRIGGER reject_revoke BEFORE DELETE ON sessions BEGIN SELECT RAISE(ABORT, 'injected failure'); END")
		return err
	}); err != nil {
		t.Fatal(err)
	}
	requireStatus(t, f.call("DELETE", "/api/v1/sessions", ""), 500)
	if _, _, err := f.accounts.Authenticate(ctx, other.Token); err != nil {
		t.Fatal("failed batch changed sessions", err)
	}
	if err := f.db.Write(ctx, func(tx *sql.Tx) error { _, err := tx.Exec("DROP TRIGGER reject_revoke"); return err }); err != nil {
		t.Fatal(err)
	}
	requireStatus(t, f.call("DELETE", "/api/v1/sessions", ""), 204)
	requireStatus(t, f.call("GET", "/api/v1/me", ""), 200)
	if _, _, err = f.accounts.Authenticate(ctx, other.Token); err == nil {
		t.Fatal("other device still authenticated")
	}
	var count int
	if err = f.db.Reader().QueryRow("SELECT count(*) FROM sessions WHERE user_id=?", f.login.User.ID).Scan(&count); err != nil || count != 1 {
		t.Fatalf("sessions=%d, err=%v", count, err)
	}
	if err := f.db.Reader().QueryRow("SELECT count(*) FROM sessions WHERE id='foreign'").Scan(&count); err != nil || count != 1 {
		t.Fatal("affected another account's session", err)
	}
}

func TestNoticePaginationAndMarkAll(t *testing.T) {
	f := newIntegrationFixture(t)
	ctx := context.Background()
	if err := f.db.Write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.Exec("INSERT INTO notices(user_id,at,message) SELECT id,100,'private notice' FROM users WHERE username='outsider'"); err != nil {
			return err
		}
		for i := 0; i < 105; i++ {
			if _, err := tx.Exec("INSERT INTO notices(user_id,at,message) VALUES(?,100,?)", f.login.User.ID, fmt.Sprint(i)); err != nil {
				return err
			}
		}
		return nil
	}); err != nil {
		t.Fatal(err)
	}
	seen := map[int64]bool{}
	cursor := ""
	for {
		w := f.call("GET", "/api/v1/notices?limit=50&cursor="+cursor, "")
		requireStatus(t, w, 200)
		var page struct {
			Items []notices.Notice `json:"items"`
			Next  string           `json:"next_cursor"`
		}
		if err := json.Unmarshal(w.Body.Bytes(), &page); err != nil {
			t.Fatal(err)
		}
		for _, n := range page.Items {
			if seen[n.ID] {
				t.Fatal("duplicate notice")
			}
			seen[n.ID] = true
		}
		if page.Next == "" {
			break
		}
		cursor = page.Next
	}
	if len(seen) != 105 {
		t.Fatalf("loaded %d notices", len(seen))
	}
	requireStatus(t, f.call("GET", "/api/v1/notices?cursor=bad", ""), 400)
	requireStatus(t, f.call("POST", "/api/v1/notices/read-all", ""), 204)
	w := f.call("GET", "/api/v1/me", "")
	requireStatus(t, w, 200)
	var user auth.User
	if err := json.Unmarshal(w.Body.Bytes(), &user); err != nil {
		t.Fatal(err)
	}
	if user.UnreadNotices != 0 {
		t.Fatalf("unread=%d", user.UnreadNotices)
	}
	requireStatus(t, f.call("POST", "/api/v1/notices/read-all", ""), 204)
	var foreignUnread int
	if err := f.db.Reader().QueryRow("SELECT count(*) FROM notices WHERE user_id<>? AND read_at IS NULL", f.login.User.ID).Scan(&foreignUnread); err != nil || foreignUnread != 1 {
		t.Fatal("affected another account's notice", err)
	}
}
