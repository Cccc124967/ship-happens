package httpapi

import (
	"bytes"
	"context"
	"crypto/sha256"
	"database/sql"
	"encoding/hex"
	"encoding/json"
	"io"
	"net/http"
	"net/http/httptest"
	"net/url"
	"slices"
	"strings"
	"testing"
	"time"

	"transit/internal/auth"
	"transit/internal/config"
	"transit/internal/files"
	"transit/internal/guard"
	"transit/internal/storage"
	"transit/internal/store"
	"transit/internal/upload"
)

func TestPrivateAreaHTTPFlow(t *testing.T) {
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
	uploads := upload.New(cfg, db, disk)
	library := files.New(cfg, db, disk)
	invite, err := accounts.NewInvite(ctx, time.Hour)
	if err != nil {
		t.Fatal(err)
	}
	server := httptest.NewServer(New(cfg, Deps{Accounts: accounts, Protection: guard.New(cfg, db), Uploads: uploads, Files: library}))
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
		t.Fatalf("create upload: %s %s", response.Status, body)
	}
	var created upload.Upload
	if err := json.NewDecoder(response.Body).Decode(&created); err != nil {
		t.Fatal(err)
	}
	if response := call("PATCH", "/api/v1/uploads/"+created.ID, bytes.NewReader(payload), token,
		map[string]string{"Upload-Offset": "0"}); response.StatusCode != 204 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("upload bytes: %s %s", response.Status, body)
	}

	// Listing
	response = call("GET", "/api/v1/files", nil, token, nil)
	if response.StatusCode != 200 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("list: %s %s", response.Status, body)
	}
	var listing struct {
		Items      []files.File `json:"items"`
		NextCursor *string      `json:"next_cursor"`
	}
	if err := json.NewDecoder(response.Body).Decode(&listing); err != nil {
		t.Fatal(err)
	}
	if len(listing.Items) != 1 || listing.Items[0].ID != created.ID || listing.Items[0].Name != "note.txt" {
		t.Fatalf("unexpected listing: %+v", listing.Items)
	}
	if listing.NextCursor != nil {
		t.Fatalf("expected a null next_cursor, got %v", listing.NextCursor)
	}
	if response := call("GET", "/api/v1/files?limit=0", nil, token, nil); response.StatusCode != 400 {
		t.Fatalf("expected 400 for limit=0, got %s", response.Status)
	}

	// Detail
	response = call("GET", "/api/v1/files/"+created.ID, nil, token, nil)
	if response.StatusCode != 200 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("detail: %s %s", response.Status, body)
	}
	var detail files.File
	if err := json.NewDecoder(response.Body).Decode(&detail); err != nil {
		t.Fatal(err)
	}
	digest := sha256.Sum256(payload)
	if detail.SHA256 != hex.EncodeToString(digest[:]) {
		t.Fatalf("sha256 mismatch: %q", detail.SHA256)
	}
	if detail.Size != 12 || detail.ContentType != "text/plain; charset=utf-8" {
		t.Fatalf("unexpected detail: %+v", detail)
	}

	// Full download
	response = call("GET", "/api/v1/files/"+created.ID+"/content", nil, token, nil)
	if response.StatusCode != 200 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("download: %s %s", response.Status, body)
	}
	etag := response.Header.Get("ETag")
	if etag != `"`+detail.SHA256+`"` {
		t.Fatalf("etag %q", etag)
	}
	disposition := response.Header.Get("Content-Disposition")
	if !strings.HasPrefix(disposition, "attachment;") || !strings.Contains(disposition, "filename*=UTF-8''note.txt") {
		t.Fatalf("disposition %q", disposition)
	}
	if response.Header.Get("Content-Type") != "text/plain; charset=utf-8" {
		t.Fatalf("content type %q", response.Header.Get("Content-Type"))
	}
	if body, _ := io.ReadAll(response.Body); !bytes.Equal(body, payload) {
		t.Fatalf("downloaded body %q", body)
	}

	// Cached download
	response = call("GET", "/api/v1/files/"+created.ID+"/content", nil, token, map[string]string{"If-None-Match": etag})
	if response.StatusCode != 304 {
		t.Fatalf("expected 304 for a matching etag, got %s", response.Status)
	}

	// Ranged download
	response = call("GET", "/api/v1/files/"+created.ID+"/content", nil, token, map[string]string{"Range": "bytes=0-4"})
	if response.StatusCode != 206 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("range: %s %s", response.Status, body)
	}
	if got := response.Header.Get("Content-Range"); got != "bytes 0-4/12" {
		t.Fatalf("content-range %q", got)
	}
	if body, _ := io.ReadAll(response.Body); string(body) != "hello" {
		t.Fatalf("range body %q", body)
	}

	// Unsatisfiable range
	response = call("GET", "/api/v1/files/"+created.ID+"/content", nil, token, map[string]string{"Range": "bytes=100-200"})
	if response.StatusCode != 416 {
		t.Fatalf("expected 416, got %s", response.Status)
	}

	// Download counts are recorded on real transfers
	response = call("GET", "/api/v1/files/"+created.ID, nil, token, nil)
	if err := json.NewDecoder(response.Body).Decode(&detail); err != nil {
		t.Fatal(err)
	}
	if detail.Downloads != 2 {
		t.Fatalf("expected two recorded downloads, got %d", detail.Downloads)
	}

	// Rename and switch retention
	response = jsonCall("PATCH", "/api/v1/files/"+created.ID, `{"name":"renamed.txt","retention":"persistent"}`, token)
	if response.StatusCode != 200 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("patch: %s %s", response.Status, body)
	}
	var updated files.File
	if err := json.NewDecoder(response.Body).Decode(&updated); err != nil {
		t.Fatal(err)
	}
	if updated.Name != "renamed.txt" || updated.Retention != files.RetentionPersistent || updated.ExpiresAt != nil {
		t.Fatalf("unexpected update result: %+v", updated)
	}
	if response := jsonCall("PATCH", "/api/v1/files/"+created.ID, `{}`, token); response.StatusCode != 400 {
		t.Fatalf("expected 400 for an empty patch, got %s", response.Status)
	}

	// Deletion
	if response := call("DELETE", "/api/v1/files/"+created.ID, nil, token, nil); response.StatusCode != 204 {
		t.Fatalf("delete: %s", response.Status)
	}
	if response := call("GET", "/api/v1/files/"+created.ID, nil, token, nil); response.StatusCode != 404 {
		t.Fatalf("deleted file is still readable: %s", response.Status)
	}
	if response := call("GET", "/api/v1/files/"+created.ID+"/content", nil, token, nil); response.StatusCode != 404 {
		t.Fatalf("deleted content is still readable: %s", response.Status)
	}
	var used int64
	if err := db.Reader().QueryRow("SELECT used_bytes FROM users WHERE username_key = 'ALICE'").Scan(&used); err != nil {
		t.Fatal(err)
	}
	if used != 0 {
		t.Fatalf("quota after delete %d", used)
	}

	// Anonymous access is rejected
	if response := call("GET", "/api/v1/files", nil, "", nil); response.StatusCode != 401 {
		t.Fatalf("anonymous list: %s", response.Status)
	}
}

func TestContentDispositionEncoding(t *testing.T) {
	plain := contentDisposition("report.txt")
	if plain != `attachment; filename="report.txt"; filename*=UTF-8''report.txt` {
		t.Fatalf("plain: %q", plain)
	}
	chinese := contentDisposition("报告 1.txt")
	if !strings.HasPrefix(chinese, "attachment; ") || strings.Contains(chinese, "报告") {
		t.Fatalf("chinese fallback: %q", chinese)
	}
	expected := "%E6%8A%A5%E5%91%8A%201.txt"
	if !strings.Contains(chinese, expected) {
		t.Fatalf("rfc5987 encoding: %q", chinese)
	}
	quoted := contentDisposition(`a"b\c.txt`)
	if !strings.Contains(quoted, `filename="a_b_c.txt"`) {
		t.Fatalf("ascii sanitising: %q", quoted)
	}
}

func TestFileOrderingAcrossPages(t *testing.T) {
	f := newIntegrationFixture(t)
	pdf, imageOld, imageTie, imageNew, text := strings.Repeat("1", 32), strings.Repeat("2", 32),
		strings.Repeat("3", 32), strings.Repeat("4", 32), strings.Repeat("5", 32)
	if err := f.db.Write(context.Background(), func(tx *sql.Tx) error {
		for _, file := range []struct {
			id, mime string
			created  int64
		}{
			{pdf, "application/pdf", 10},
			{imageOld, "image/png", 20},
			{imageTie, "image/png", 20},
			{imageNew, "image/png", 30},
			{text, "text/plain; charset=utf-8", 40},
		} {
			_, err := tx.Exec("INSERT INTO files(id, owner_id, name, size, sha256, content_type, created_at, updated_at) VALUES(?, ?, 'sample', 1, zeroblob(32), ?, ?, ?)",
				file.id, f.login.User.ID, file.mime, file.created, file.created)
			if err != nil {
				return err
			}
		}
		// A row that sorts first must still be filtered out when it belongs to another account.
		_, err := tx.Exec("INSERT INTO files(id, owner_id, name, size, sha256, content_type, created_at, updated_at) SELECT ?, id, 'private', 1, zeroblob(32), 'application/a', 50, 50 FROM users WHERE username='outsider'", strings.Repeat("f", 32))
		return err
	}); err != nil {
		t.Fatal(err)
	}
	list := func(order, cursor string) (string, string) {
		t.Helper()
		w := f.call(http.MethodGet, "/api/v1/files?limit=1&sort="+order+"&cursor="+url.QueryEscape(cursor), "")
		requireStatus(t, w, http.StatusOK)
		var page struct {
			Items []files.File `json:"items"`
			Next  string       `json:"next_cursor"`
		}
		if err := json.Unmarshal(w.Body.Bytes(), &page); err != nil {
			t.Fatal(err)
		}
		if len(page.Items) != 1 {
			t.Fatalf("expected one file, got %d", len(page.Items))
		}
		return page.Items[0].ID, page.Next
	}
	var got []string
	cursor := ""
	for range 5 {
		var id string
		id, cursor = list("type", cursor)
		got = append(got, id)
	}
	if want := []string{pdf, imageNew, imageTie, imageOld, text}; !slices.Equal(got, want) || cursor != "" {
		t.Fatalf("type ordered pages = %v, cursor %q", got, cursor)
	}
	id, dateCursor := list("", "")
	if id != text {
		t.Fatal("default order did not return the newest item first")
	}
	id, _ = list("date", dateCursor)
	if id != imageNew {
		t.Fatal("explicit date order did not accept a default-order cursor")
	}
	_, typeCursor := list("type", "")
	for _, path := range []string{
		"/api/v1/files?sort=name",
		"/api/v1/files?sort=date&cursor=" + url.QueryEscape(typeCursor),
		"/api/v1/files?sort=type&cursor=" + url.QueryEscape(dateCursor),
	} {
		requireStatus(t, f.call(http.MethodGet, path, ""), http.StatusBadRequest)
	}
}
