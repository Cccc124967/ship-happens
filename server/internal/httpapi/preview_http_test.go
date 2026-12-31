package httpapi

import (
	"bytes"
	"context"
	"database/sql"
	"encoding/json"
	"net/http/httptest"
	"net/url"
	"strconv"
	"strings"
	"testing"
	"time"

	"transit/internal/auth"
	"transit/internal/config"
	"transit/internal/files"
	"transit/internal/guard"
	"transit/internal/preview"
	"transit/internal/sharing"
	"transit/internal/storage"
	"transit/internal/store"
	"transit/internal/transfer"
	"transit/internal/upload"
)

func TestPreviewHTTPAuthorizationAndRange(t *testing.T) {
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
	defer db.Close()
	disk, err := storage.New(directory)
	if err != nil {
		t.Fatal(err)
	}
	accounts, err := auth.New(db, cfg)
	if err != nil {
		t.Fatal(err)
	}
	signer, err := preview.New(cfg, directory)
	if err != nil {
		t.Fatal(err)
	}
	var owner auth.User
	for _, name := range []string{"alice", "bob"} {
		invite, err := accounts.NewInvite(ctx, time.Hour)
		if err != nil {
			t.Fatal(err)
		}
		user, err := accounts.Register(ctx, name, "test-password-123", invite)
		if err != nil {
			t.Fatal(err)
		}
		if name == "alice" {
			owner = user
		}
	}
	login, err := accounts.Login(ctx, "alice", "test-password-123", "")
	if err != nil {
		t.Fatal(err)
	}
	uploads := upload.New(cfg, db, disk)
	library := files.New(cfg, db, disk)
	public := sharing.NewPublic(cfg, db, disk)
	shares := sharing.New(cfg, db, disk)
	hub := transfer.New()
	protection := guard.New(cfg, db)
	handler := New(cfg, Deps{Accounts: accounts, Protection: protection, Uploads: uploads, Files: library,
		Public: public, Shares: shares, Preview: signer, Streaming: hub})
	payload := pngPayload()
	created, err := uploads.Create(ctx, owner.ID, upload.CreateRequest{Name: "图片.png", Size: int64(len(payload))})
	if err != nil {
		t.Fatal(err)
	}
	completed, err := uploads.Write(ctx, owner.ID, created.ID, 0, bytes.NewReader(payload))
	if err != nil {
		t.Fatal(err)
	}
	fileID := completed.FileID
	call := func(method, address string, headers map[string]string) *httptest.ResponseRecorder {
		t.Helper()
		request := httptest.NewRequest(method, address, nil)
		request.RemoteAddr = "127.0.0.1:12345"
		for key, value := range headers {
			request.Header.Set(key, value)
		}
		response := httptest.NewRecorder()
		handler.ServeHTTP(response, request)
		return response
	}
	check := func(address string, status int) *httptest.ResponseRecorder {
		t.Helper()
		response := call("GET", address, nil)
		if response.Code != status {
			t.Fatalf("preview status = %d, want %d; %s", response.Code, status, response.Body)
		}
		return response
	}
	sign := func(viewer int64, scope, id string) string {
		t.Helper()
		link, err := signer.Sign(id, viewer, scope, "image/png")
		if err != nil {
			t.Fatal(err)
		}
		return link
	}
	// Use the normal issuing endpoint and then fetch the returned URL without cookies.
	issued := call("POST", cfg.PublicOrigin+"/api/v1/files/"+fileID+"/preview-url", map[string]string{"Authorization": "Bearer " + login.Token})
	if issued.Code != 200 {
		t.Fatalf("issue: %d %s", issued.Code, issued.Body)
	}
	var link struct {
		URL string `json:"url"`
	}
	if err := json.Unmarshal(issued.Body.Bytes(), &link); err != nil {
		t.Fatal(err)
	}
	ownerURL := link.URL
	response := check(ownerURL, 200)
	if !bytes.Equal(response.Body.Bytes(), payload) {
		t.Fatal("preview bytes differ")
	}
	for key, value := range map[string]string{"Content-Type": "image/png", "Referrer-Policy": "no-referrer", "Cache-Control": "no-store", "X-Content-Type-Options": "nosniff"} {
		if response.Header().Get(key) != value {
			t.Fatalf("%s=%q", key, response.Header().Get(key))
		}
	}
	if !strings.HasPrefix(response.Header().Get("Content-Disposition"), "inline;") || response.Header().Get("Set-Cookie") != "" {
		t.Fatal("unsafe preview headers")
	}
	ranged := call("GET", ownerURL, map[string]string{"Range": "bytes=0-7"})
	if ranged.Code != 206 || !bytes.Equal(ranged.Body.Bytes(), payload[:8]) {
		t.Fatalf("Range: %d %s", ranged.Code, ranged.Body)
	}
	invalidRange := call("GET", ownerURL, map[string]string{"Range": "bytes=1000-"})
	if invalidRange.Code != 416 {
		t.Fatalf("invalid Range: %d", invalidRange.Code)
	}
	if response := call("HEAD", ownerURL, nil); response.Code != 200 || response.Body.Len() != 0 {
		t.Fatal("HEAD preview failed")
	}
	if response := call("GET", ownerURL, map[string]string{"Range": "bytes=0-7", "If-Range": "\"different\""}); response.Code != 200 {
		t.Fatal("If-Range failed")
	}
	check(cfg.PublicOrigin+strings.TrimPrefix(ownerURL, cfg.PreviewOrigin), 404)
	check(cfg.PreviewOrigin+"/api/v1/me", 404)
	if response := call("POST", cfg.PreviewOrigin+"/api/v1/login", nil); response.Code != 404 {
		t.Fatal("preview host exposes login")
	}
	if response := call("POST", ownerURL, nil); response.Code < 400 {
		t.Fatal("preview host allows writes")
	}
	for key, value := range map[string]string{"e": "1", "u": "2", "k": "public", "n": "tampered", "s": "tampered"} {
		parsed, _ := url.Parse(ownerURL)
		q := parsed.Query()
		q.Set(key, value)
		parsed.RawQuery = q.Encode()
		check(parsed.String(), 403)
	}
	parsed, _ := url.Parse(ownerURL)
	parsed.Path = "/p/" + strings.Repeat("a", 32)
	check(parsed.String(), 403)
	check(ownerURL+"&u="+strconv.FormatInt(owner.ID, 10), 403)
	check(ownerURL+"&broken=%zz", 403)
	check(sign(2, "owner", fileID), 404)
	check(sign(999, "public", fileID), 403)
	publicURL := sign(owner.ID, "public", fileID)
	check(publicURL, 404)
	if _, err := public.Publish(ctx, owner.ID, fileID); err != nil {
		t.Fatal(err)
	}
	check(publicURL, 200)
	// Unpublish interrupts only the public scope; owner previews remain usable.
	publicReader := &closeProbe{}
	ownerReader := &closeProbe{}
	hub.Add(transfer.ScopeFor(transfer.Public, fileID), publicReader)
	hub.Add(transfer.ScopeFor("file", fileID), ownerReader)
	withdrawn := call("DELETE", cfg.PublicOrigin+"/api/v1/files/"+fileID+"/public", map[string]string{"Authorization": "Bearer " + login.Token})
	if withdrawn.Code != 204 || !publicReader.closed || ownerReader.closed {
		t.Fatal("unpublish cut wrong scope")
	}
	check(publicURL, 404)
	check(ownerURL, 200)
	share, err := shares.Create(ctx, owner.ID, fileID, true, "1h")
	if err != nil {
		t.Fatal(err)
	}
	shareURL := sign(owner.ID, transfer.ScopeFor(transfer.Share, strconv.FormatInt(share.ID, 10)), fileID)
	check(shareURL, 403)
	if _, err := shares.Unlock(ctx, owner.ID, share.Token, share.Code); err != nil {
		t.Fatal(err)
	}
	check(shareURL, 200)
	check(sign(2, transfer.ScopeFor(transfer.Share, strconv.FormatInt(share.ID, 10)), fileID), 403)
	shareReader := &closeProbe{}
	hub.Add(transfer.ScopeFor(transfer.Share, strconv.FormatInt(share.ID, 10)), shareReader)
	revoked := call("DELETE", cfg.PublicOrigin+"/api/v1/shares/"+strconv.FormatInt(share.ID, 10), map[string]string{"Authorization": "Bearer " + login.Token})
	if revoked.Code != 204 || !shareReader.closed {
		t.Fatal("revoke did not close share preview")
	}
	check(shareURL, 410)
	change := func(statement string, args ...any) {
		t.Helper()
		if err := db.Write(ctx, func(tx *sql.Tx) error { _, err := tx.ExecContext(ctx, statement, args...); return err }); err != nil {
			t.Fatal(err)
		}
	}
	change("UPDATE files SET expires_at = ? WHERE id = ?", time.Now().Unix()-1, fileID)
	check(ownerURL, 410)
	change("UPDATE files SET expires_at = NULL, content_type = 'text/html' WHERE id = ?", fileID)
	check(ownerURL, 415)
	change("UPDATE files SET content_type = 'image/svg+xml' WHERE id = ?", fileID)
	check(ownerURL, 415)
	change("UPDATE files SET content_type = 'image/png' WHERE id = ?", fileID)
	change("UPDATE users SET status = 'frozen' WHERE id = ?", owner.ID)
	check(ownerURL, 403)
	change("UPDATE users SET status = 'active' WHERE id = ?", owner.ID)
	deleted := call("DELETE", cfg.PublicOrigin+"/api/v1/files/"+fileID, map[string]string{"Authorization": "Bearer " + login.Token})
	if deleted.Code != 204 || !ownerReader.closed {
		t.Fatal("delete did not close file preview")
	}
	check(ownerURL, 404)
	change("DELETE FROM users WHERE id = ?", owner.ID)
	check(ownerURL, 403)
}

type closeProbe struct{ closed bool }

func (p *closeProbe) Close() error { p.closed = true; return nil }
