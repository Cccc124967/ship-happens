//go:build linux

package httpapi

import (
	"bytes"
	"context"
	"database/sql"
	"encoding/json"
	"image"
	"image/png"
	"io"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strconv"
	"strings"
	"testing"
	"time"

	"transit/internal/admin"
	"transit/internal/auth"
	"transit/internal/config"
	"transit/internal/events"
	"transit/internal/files"
	"transit/internal/folders"
	"transit/internal/guard"
	"transit/internal/maintenance"
	"transit/internal/notices"
	"transit/internal/preview"
	"transit/internal/sharing"
	"transit/internal/storage"
	"transit/internal/store"
	"transit/internal/transfer"
	"transit/internal/upload"
)

func makeSmallPNG(t *testing.T) []byte {
	t.Helper()
	var buf bytes.Buffer
	if err := png.Encode(&buf, image.NewRGBA(image.Rect(0, 0, 16, 16))); err != nil {
		t.Fatal(err)
	}
	return buf.Bytes()
}

func TestAccountStatsAndAdminHTTPFlow(t *testing.T) {
	ctx := context.Background()
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
	dir := t.TempDir()
	cfg.DataDir = dir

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
	previews, err := preview.New(cfg, dir)
	if err != nil {
		t.Fatal(err)
	}
	uploads := upload.New(cfg, db, disk)
	library := files.New(cfg, db, disk)
	streaming := transfer.New()
	hub := events.New()
	t.Cleanup(hub.Close)
	housekeeping := maintenance.New(cfg, db, disk)
	adminSvc := admin.New(cfg, db, accounts, housekeeping).WithRuntime(disk, streaming, hub, uploads)

	server := httptest.NewServer(New(cfg, Deps{
		Accounts:   accounts,
		Protection: guard.New(cfg, db),
		Uploads:    uploads,
		Files:      library,
		Folders:    folders.New(db),
		Public:     sharing.NewPublic(cfg, db, disk),
		Shares:     sharing.New(cfg, db, disk),
		Preview:    previews,
		Streaming:  streaming,
		Notices:    notices.New(db),
		Admin:      adminSvc,
		Events:     hub,
	}))
	t.Cleanup(server.Close)

	callHost := func(host, method, path string, body io.Reader, token string, headers map[string]string) *http.Response {
		t.Helper()
		r, err := http.NewRequest(method, server.URL+path, body)
		if err != nil {
			t.Fatal(err)
		}
		r.Host = host
		if token != "" {
			r.Header.Set("Authorization", "Bearer "+token)
		}
		for k, v := range headers {
			r.Header.Set(k, v)
		}
		resp, err := server.Client().Do(r)
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { resp.Body.Close() })
		return resp
	}
	call := func(method, path string, body io.Reader, token string, headers map[string]string) *http.Response {
		return callHost("transit.example.com", method, path, body, token, headers)
	}
	jsonCall := func(method, path, payload, token string) *http.Response {
		return call(method, path, bytes.NewBufferString(payload), token, map[string]string{"Content-Type": "application/json"})
	}
	registerAndLogin := func(username string) (int64, string) {
		t.Helper()
		invite, err := accounts.NewInvite(ctx, time.Hour)
		if err != nil {
			t.Fatal(err)
		}
		reg := jsonCall("POST", "/api/v1/register",
			`{"username":"`+username+`","password":"test-password-123","invite_code":"`+invite+`"}`, "")
		if reg.StatusCode != 201 {
			t.Fatalf("register %s: %d", username, reg.StatusCode)
		}
		var u auth.User
		if err := json.NewDecoder(reg.Body).Decode(&u); err != nil {
			t.Fatal(err)
		}
		resp := jsonCall("POST", "/api/v1/login", `{"username":"`+username+`","password":"test-password-123"}`, "")
		if resp.StatusCode != 200 {
			t.Fatalf("login %s: %d", username, resp.StatusCode)
		}
		var res auth.Login
		if err := json.NewDecoder(resp.Body).Decode(&res); err != nil {
			t.Fatal(err)
		}
		return u.ID, res.Token
	}
	loginRaw := func(username, password string) (int, string, auth.Login) {
		t.Helper()
		resp := jsonCall("POST", "/api/v1/login", `{"username":"`+username+`","password":"`+password+`"}`, "")
		raw, _ := io.ReadAll(resp.Body)
		var res auth.Login
		if resp.StatusCode == 200 {
			_ = json.Unmarshal(raw, &res)
		}
		var errPayload struct {
			Error struct {
				Code string `json:"code"`
			} `json:"error"`
		}
		_ = json.Unmarshal(raw, &errPayload)
		return resp.StatusCode, errPayload.Error.Code, res
	}
	uploadFile := func(token, name string, payload []byte) string {
		t.Helper()
		reqBody, _ := json.Marshal(map[string]any{"name": name, "size": len(payload)})
		resp := jsonCall("POST", "/api/v1/uploads", string(reqBody), token)
		if resp.StatusCode != 201 {
			t.Fatalf("create upload: %d", resp.StatusCode)
		}
		var created upload.Upload
		_ = json.NewDecoder(resp.Body).Decode(&created)
		patch := call("PATCH", "/api/v1/uploads/"+created.ID, bytes.NewReader(payload), token, map[string]string{
			"Upload-Offset": "0",
			"Content-Type":  "application/offset+octet-stream",
		})
		if patch.StatusCode != 204 {
			t.Fatalf("patch upload: %d", patch.StatusCode)
		}
		return patch.Header.Get("X-File-Id")
	}

	aliceID, aliceTok := registerAndLogin("alice")
	bobID, bobTok := registerAndLogin("bob")
	carolID, carolTok := registerAndLogin("carol")

	// ---- 1. Lifetime stats + 7d/30d traffic + login_days roll-over ----
	pngData := makeSmallPNG(t)
	pngLen := int64(len(pngData))
	fileID := uploadFile(carolTok, "pic.png", pngData)

	if r := call("GET", "/api/v1/files/"+fileID+"/content", nil, carolTok, nil); r.StatusCode != 200 {
		t.Fatalf("full download: %d", r.StatusCode)
	} else {
		_, _ = io.ReadAll(r.Body)
	}
	if r := call("GET", "/api/v1/files/"+fileID+"/content", nil, carolTok, map[string]string{"Range": "bytes=0-31"}); r.StatusCode != 206 {
		t.Fatalf("range 0 download: %d", r.StatusCode)
	} else {
		_, _ = io.ReadAll(r.Body)
	}
	if r := call("GET", "/api/v1/files/"+fileID+"/content", nil, carolTok, map[string]string{"Range": "bytes=32-63"}); r.StatusCode != 206 {
		t.Fatalf("range mid download: %d", r.StatusCode)
	} else {
		_, _ = io.ReadAll(r.Body)
	}

	prevResp := call("POST", "/api/v1/files/"+fileID+"/preview-url", nil, carolTok, nil)
	var prevPayload struct {
		URL string `json:"url"`
	}
	_ = json.NewDecoder(prevResp.Body).Decode(&prevPayload)
	parsedPrev, _ := url.Parse(prevPayload.URL)
	if r := callHost(parsedPrev.Host, "GET", parsedPrev.RequestURI(), nil, "", nil); r.StatusCode != 200 {
		t.Fatalf("serve preview: %d", r.StatusCode)
	} else {
		_, _ = io.ReadAll(r.Body)
	}

	// Simulate an active session crossing into a new UTC day -> login_days increments from 1 to 2.
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.Exec("UPDATE users SET last_login_day = '2020-01-01' WHERE id = ?", carolID)
		return err
	}); err != nil {
		t.Fatal(err)
	}
	if r := call("GET", "/api/v1/me", nil, carolTok, nil); r.StatusCode != 200 {
		t.Fatalf("me next day: %d", r.StatusCode)
	}

	if r := call("DELETE", "/api/v1/files/"+fileID, nil, carolTok, nil); r.StatusCode != 204 {
		t.Fatalf("delete file: %d", r.StatusCode)
	}

	statsResp := call("GET", "/api/v1/me/stats", nil, carolTok, nil)
	var st auth.AccountStats
	_ = json.NewDecoder(statsResp.Body).Decode(&st)
	wantDownBytes := pngLen + 32 + 32 + pngLen
	wantTotal := pngLen + wantDownBytes
	if st.LoginDays != 2 || st.UploadCount != 1 || st.UploadBytes != pngLen ||
		st.DownloadCount != 2 || st.DownloadBytes != wantDownBytes ||
		st.TotalTrafficBytes != wantTotal || st.Traffic7dBytes != wantTotal || st.Traffic30dBytes != wantTotal {
		t.Fatalf("unexpected carol stats: %+v (want total=%d)", st, wantTotal)
	}

	// ---- 2. Single active admin session invariant ----
	if r := call("GET", "/api/v1/admin/overview", nil, "", nil); r.StatusCode != 401 {
		t.Fatalf("unauth admin overview = %d, want 401", r.StatusCode)
	}
	if r := call("GET", "/api/v1/admin/overview", nil, carolTok, nil); r.StatusCode != 403 {
		t.Fatalf("non-admin overview = %d, want 403", r.StatusCode)
	}
	if _, err := adminSvc.SetUserRole(ctx, "root", 0, aliceID, "admin", "bootstrap"); err != nil {
		t.Fatal(err)
	}
	if r := call("GET", "/api/v1/me", nil, aliceTok, nil); r.StatusCode != 401 {
		t.Fatalf("promoted user old session should be 401, got %d", r.StatusCode)
	}
	code, _, loginA1 := loginRaw("alice", "test-password-123")
	if code != 200 || loginA1.User.Role != "admin" {
		t.Fatalf("alice login1: %d", code)
	}
	code, _, loginA2 := loginRaw("alice", "test-password-123")
	if code != 200 {
		t.Fatalf("alice login2: %d", code)
	}
	if r := call("GET", "/api/v1/me", nil, loginA1.Token, nil); r.StatusCode != 401 {
		t.Fatalf("alice session 1 not kicked: %d", r.StatusCode)
	}
	if r := jsonCall("PATCH", "/api/v1/admin/users/"+strconv.FormatInt(bobID, 10)+"/role",
		`{"role":"admin","reason":"co-admin"}`, loginA2.Token); r.StatusCode != 200 {
		t.Fatalf("promote bob: %d", r.StatusCode)
	}
	if r := call("GET", "/api/v1/me", nil, bobTok, nil); r.StatusCode != 401 {
		t.Fatalf("bob old session not revoked: %d", r.StatusCode)
	}
	code, _, loginB1 := loginRaw("bob", "test-password-123")
	if code != 200 {
		t.Fatalf("bob login: %d", code)
	}
	if r := call("GET", "/api/v1/me", nil, loginA2.Token, nil); r.StatusCode != 401 {
		t.Fatalf("alice session not kicked by bob: %d", r.StatusCode)
	}
	adminTok := loginB1.Token

	// ---- 3. Hard boundary: cross-account file / user-delete / fsck / backup / transfers are NOT exposed on HTTP ----
	carolPath := "/api/v1/admin/users/" + strconv.FormatInt(carolID, 10)
	for _, probe := range []struct{ method, path string }{
		{"GET", carolPath + "/files"},
		{"DELETE", "/api/v1/admin/files/" + fileID},
		{"DELETE", "/api/v1/admin/public/" + fileID},
		{"DELETE", carolPath},
		{"GET", "/api/v1/admin/transfers"},
		{"POST", "/api/v1/admin/fsck"},
		{"GET", "/api/v1/admin/backups"},
		{"POST", "/api/v1/admin/backup"},
	} {
		r := call(probe.method, probe.path, nil, adminTok, nil)
		if r.StatusCode != 404 && r.StatusCode != 405 {
			t.Fatalf("forbidden HTTP surface %s %s returned %d, want 404/405", probe.method, probe.path, r.StatusCode)
		}
	}

	// ---- 4. Freeze vs Ban + Unban + Rate Limit + Quota + Codes + IP + Audit ----
	if r := jsonCall("PATCH", carolPath+"/quota", `{"quota_bytes":4096000,"reason":"vip"}`, adminTok); r.StatusCode != 200 {
		t.Fatalf("quota = %d", r.StatusCode)
	}
	// Set real server-side download rate limit (128 KiB/s) on carol and verify enforcement.
	rlResp := jsonCall("PATCH", carolPath+"/rate-limit",
		`{"upload_limit_bps":262144,"download_limit_bps":131072,"reason":"fair use"}`, adminTok)
	if rlResp.StatusCode != 200 {
		t.Fatalf("rate-limit = %d", rlResp.StatusCode)
	}
	var carolView admin.UserView
	_ = json.NewDecoder(rlResp.Body).Decode(&carolView)
	if carolView.UploadLimitBPS != 262144 || carolView.DownloadLimitBPS != 131072 || carolView.LoginDays != 2 {
		t.Fatalf("unexpected carolView after rate-limit: %+v", carolView)
	}

	blobID := uploadFile(carolTok, "paced.bin", bytes.Repeat([]byte("Z"), 64*1024))
	dlStart := time.Now()
	dlResp := call("GET", "/api/v1/files/"+blobID+"/content", nil, carolTok, nil)
	if dlResp.StatusCode != 200 {
		t.Fatalf("throttled download = %d", dlResp.StatusCode)
	}
	_, _ = io.ReadAll(dlResp.Body)
	if elapsed := time.Since(dlStart); elapsed < 250*time.Millisecond {
		t.Fatalf("throttled 64KiB download at 128KiB/s finished too fast: %v", elapsed)
	}
	// Clear rate limits back to 0.
	if r := jsonCall("PATCH", carolPath+"/rate-limit",
		`{"upload_limit_bps":0,"download_limit_bps":0,"reason":"lifted"}`, adminTok); r.StatusCode != 200 {
		t.Fatalf("clear rate-limit = %d", r.StatusCode)
	}

	// Freeze -> account_frozen -> unfreeze -> ok.
	if r := jsonCall("POST", carolPath+"/freeze", `{"reason":"review"}`, adminTok); r.StatusCode != 200 {
		t.Fatalf("freeze = %d", r.StatusCode)
	}
	if status, errCode, _ := loginRaw("carol", "test-password-123"); status != 403 || errCode != "account_frozen" {
		t.Fatalf("frozen login = %d/%s, want 403/account_frozen", status, errCode)
	}
	if r := jsonCall("POST", carolPath+"/unfreeze", `{"reason":"ok"}`, adminTok); r.StatusCode != 200 {
		t.Fatalf("unfreeze = %d", r.StatusCode)
	}

	// Ban -> status=banned + account_banned -> overview counts banned -> unban -> login works.
	banResp := jsonCall("POST", carolPath+"/ban", `{"reason":"tos violation"}`, adminTok)
	if banResp.StatusCode != 200 {
		t.Fatalf("ban = %d", banResp.StatusCode)
	}
	var bannedView admin.UserView
	_ = json.NewDecoder(banResp.Body).Decode(&bannedView)
	if bannedView.Status != "banned" {
		t.Fatalf("bannedView.Status = %q, want banned", bannedView.Status)
	}
	if status, errCode, _ := loginRaw("carol", "test-password-123"); status != 403 || errCode != "account_banned" {
		t.Fatalf("banned login = %d/%s, want 403/account_banned", status, errCode)
	}
	ovResp := call("GET", "/api/v1/admin/overview", nil, adminTok, nil)
	var ov admin.Overview
	_ = json.NewDecoder(ovResp.Body).Decode(&ov)
	if ov.UsersBanned != 1 || ov.UsersFrozen != 0 || ov.Traffic7dBytes <= 0 {
		t.Fatalf("unexpected overview: %+v", ov)
	}
	bannedListResp := call("GET", "/api/v1/admin/users?status=banned", nil, adminTok, nil)
	var bannedList struct {
		Items []admin.UserView `json:"items"`
	}
	_ = json.NewDecoder(bannedListResp.Body).Decode(&bannedList)
	if len(bannedList.Items) != 1 || bannedList.Items[0].Username != "carol" {
		t.Fatalf("unexpected banned filter list: %+v", bannedList.Items)
	}
	if r := jsonCall("POST", carolPath+"/unban", `{"reason":"appeal granted"}`, adminTok); r.StatusCode != 200 {
		t.Fatalf("unban = %d", r.StatusCode)
	}
	if status, _, _ := loginRaw("carol", "test-password-123"); status != 200 {
		t.Fatalf("unbanned login = %d, want 200", status)
	}

	// Reset code, notices, invites, IP bans, audit.
	if r := jsonCall("POST", carolPath+"/reset-code", `{"reason":"forgot"}`, adminTok); r.StatusCode != 201 {
		t.Fatalf("reset-code = %d", r.StatusCode)
	}
	if r := jsonCall("POST", carolPath+"/notice", `{"message":"hello"}`, adminTok); r.StatusCode != 201 {
		t.Fatalf("notice = %d", r.StatusCode)
	}
	if r := jsonCall("POST", "/api/v1/admin/notices/broadcast", `{"message":"announcement"}`, adminTok); r.StatusCode != 201 {
		t.Fatalf("broadcast = %d", r.StatusCode)
	}
	invResp := jsonCall("POST", "/api/v1/admin/invites", `{"expires_in":"24h","reason":"friend"}`, adminTok)
	if invResp.StatusCode != 201 {
		t.Fatalf("create invite = %d", invResp.StatusCode)
	}
	var inv admin.CodeResult
	_ = json.NewDecoder(invResp.Body).Decode(&inv)
	if r := call("GET", "/api/v1/admin/invites?status=active", nil, adminTok, nil); r.StatusCode != 200 {
		t.Fatalf("list invites = %d", r.StatusCode)
	} else if b, _ := io.ReadAll(r.Body); strings.Contains(string(b), inv.Code) {
		t.Fatal("list invites leaked code")
	}
	if r := call("DELETE", "/api/v1/admin/invites/"+inv.ID, nil, adminTok, nil); r.StatusCode != 204 {
		t.Fatalf("revoke invite = %d", r.StatusCode)
	}
	if r := jsonCall("POST", "/api/v1/admin/ips/ban", `{"ip":"203.0.113.88","days":3,"reason":"spam"}`, adminTok); r.StatusCode != 200 {
		t.Fatalf("ban ip = %d", r.StatusCode)
	}
	if r := jsonCall("POST", "/api/v1/admin/ips/unban", `{"ip":"203.0.113.88","reason":"cleared"}`, adminTok); r.StatusCode != 200 {
		t.Fatalf("unban ip = %d", r.StatusCode)
	}
	if r := call("GET", "/api/v1/admin/audit?actor=admin:bob&limit=10", nil, adminTok, nil); r.StatusCode != 200 {
		t.Fatalf("audit = %d", r.StatusCode)
	}
	if r := call("GET", "/api/v1/admin/config", nil, adminTok, nil); r.StatusCode != 200 {
		t.Fatalf("config = %d", r.StatusCode)
	}
}
