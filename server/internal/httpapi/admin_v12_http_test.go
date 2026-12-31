//go:build linux

package httpapi

import (
	"bytes"
	"context"
	"encoding/json"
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
	"transit/internal/guard"
	"transit/internal/maintenance"
	"transit/internal/sharing"
	"transit/internal/storage"
	"transit/internal/store"
	"transit/internal/transfer"
	"transit/internal/upload"
)

func TestAdminV12TrafficSystemAndUnifiedCodes(t *testing.T) {
	ctx := context.Background()
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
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
	hub := events.New()
	streaming := transfer.New()
	uploads := upload.New(cfg, db, disk)
	hk := maintenance.New(cfg, db, disk)
	control := admin.New(cfg, db, accounts, hk).WithRuntime(disk, streaming, hub, uploads)

	server := httptest.NewServer(New(cfg, Deps{
		Accounts:   accounts,
		Protection: guard.New(cfg, db),
		Uploads:    uploads,
		Files:      files.New(cfg, db, disk),
		Public:     sharing.NewPublic(cfg, db, disk),
		Shares:     sharing.New(cfg, db, disk),
		Streaming:  streaming,
		Admin:      control,
		Events:     hub,
	}))
	t.Cleanup(server.Close)

	call := func(method, path, payload, token string) *http.Response {
		t.Helper()
		var body io.Reader
		if payload != "" {
			body = bytes.NewBufferString(payload)
		}
		r, err := http.NewRequest(method, server.URL+path, body)
		if err != nil {
			t.Fatal(err)
		}
		r.Host = "transit.example.com"
		if token != "" {
			r.Header.Set("Authorization", "Bearer "+token)
		}
		if payload != "" {
			r.Header.Set("Content-Type", "application/json")
		}
		resp, err := server.Client().Do(r)
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { resp.Body.Close() })
		return resp
	}

	registerAndLogin := func(username string) (string, int64) {
		t.Helper()
		inv, err := accounts.NewInvite(ctx, time.Hour)
		if err != nil {
			t.Fatal(err)
		}
		reg := call("POST", "/api/v1/register", `{"username":"`+username+`","password":"correct horse battery","invite_code":"`+inv+`"}`, "")
		if reg.StatusCode != 201 {
			t.Fatalf("register %s: %s", username, reg.Status)
		}
		var u auth.User
		if err := json.NewDecoder(reg.Body).Decode(&u); err != nil {
			t.Fatal(err)
		}
		lg := call("POST", "/api/v1/login", `{"username":"`+username+`","password":"correct horse battery"}`, "")
		if lg.StatusCode != 200 {
			t.Fatalf("login %s: %s", username, lg.Status)
		}
		var out struct {
			Token string `json:"token"`
		}
		if err := json.NewDecoder(lg.Body).Decode(&out); err != nil {
			t.Fatal(err)
		}
		return out.Token, u.ID
	}

	aliceTok, _ := registerAndLogin("alice")
	bobTok, bobID := registerAndLogin("bob")

	// Promote alice to admin and re-login.
	if _, err := control.SetUserRole(ctx, "root", 0, 1, "admin", "bootstrap"); err != nil {
		t.Fatal(err)
	}
	lg := call("POST", "/api/v1/login", `{"username":"alice","password":"correct horse battery"}`, "")
	var loginRes struct {
		Token string `json:"token"`
	}
	if err := json.NewDecoder(lg.Body).Decode(&loginRes); err != nil {
		t.Fatal(err)
	}
	adminTok := loginRes.Token
	_ = aliceTok

	// 1. Auth & role enforcement on all 4 new endpoints.
	for _, ep := range []struct{ method, path string }{
		{"GET", "/api/v1/admin/traffic?days=7&tz_offset_minutes=480"},
		{"GET", "/api/v1/admin/system"},
		{"GET", "/api/v1/admin/codes"},
		{"DELETE", "/api/v1/admin/reset-codes/00000000000000000000000000000001"},
	} {
		if r := call(ep.method, ep.path, "", ""); r.StatusCode != 401 {
			t.Fatalf("anon %s %s = %d, want 401", ep.method, ep.path, r.StatusCode)
		}
		if r := call(ep.method, ep.path, "", bobTok); r.StatusCode != 403 {
			t.Fatalf("non-admin %s %s = %d, want 403", ep.method, ep.path, r.StatusCode)
		}
	}

	// 2. /admin/traffic validation & response shape.
	if r := call("GET", "/api/v1/admin/traffic", "", adminTok); r.StatusCode != 400 {
		t.Fatalf("missing traffic params = %d, want 400", r.StatusCode)
	}
	if r := call("GET", "/api/v1/admin/traffic?days=3&tz_offset_minutes=480", "", adminTok); r.StatusCode != 400 {
		t.Fatalf("bad traffic days = %d, want 400", r.StatusCode)
	}
	if r := call("GET", "/api/v1/admin/traffic?days=7&tz_offset_minutes=900", "", adminTok); r.StatusCode != 400 {
		t.Fatalf("bad traffic tz = %d, want 400", r.StatusCode)
	}
	trResp := call("GET", "/api/v1/admin/traffic?days=1&tz_offset_minutes=480", "", adminTok)
	if trResp.StatusCode != 200 {
		b, _ := io.ReadAll(trResp.Body)
		t.Fatalf("traffic = %s %s", trResp.Status, b)
	}
	var series admin.TrafficSeries
	if err := json.NewDecoder(trResp.Body).Decode(&series); err != nil {
		t.Fatal(err)
	}
	if series.Days != 1 || series.Bucket != "hour" || len(series.Points) != 24 || !series.Complete || series.TotalBytes == nil {
		t.Fatalf("unexpected traffic series: %+v", series)
	}

	// 3. /admin/system returns valid vitals snapshot without leaking sensor paths.
	sysResp := call("GET", "/api/v1/admin/system", "", adminTok)
	if sysResp.StatusCode != 200 {
		t.Fatalf("system = %s", sysResp.Status)
	}
	sysRaw, _ := io.ReadAll(sysResp.Body)
	if strings.Contains(string(sysRaw), "/sys/") || strings.Contains(string(sysRaw), "/proc/") {
		t.Fatalf("system leaked host path: %s", sysRaw)
	}
	var vitals admin.SystemMetrics
	if err := json.Unmarshal(sysRaw, &vitals); err != nil {
		t.Fatal(err)
	}
	if vitals.SampledAt <= 0 || vitals.RSSBytes == nil || *vitals.RSSBytes <= 0 || vitals.UptimeSeconds == nil || *vitals.UptimeSeconds < 0 {
		t.Fatalf("unexpected vitals: %+v", vitals)
	}

	// 4. Unified codes lifecycle: invite & reset issue, revoke, re-issue, consume, paginate, batch key refresh.
	issueInvite := func() admin.CodeResult {
		r := call("POST", "/api/v1/admin/invites", `{"expires_in":"24h","reason":"v12 test"}`, adminTok)
		if r.StatusCode != 201 {
			t.Fatalf("issue invite = %s", r.Status)
		}
		var out admin.CodeResult
		if err := json.NewDecoder(r.Body).Decode(&out); err != nil {
			t.Fatal(err)
		}
		return out
	}
	issueReset := func(uid int64) admin.CodeResult {
		r := call("POST", "/api/v1/admin/users/"+strconv.FormatInt(uid, 10)+"/reset-code", `{"reason":"v12 reset"}`, adminTok)
		if r.StatusCode != 201 {
			t.Fatalf("issue reset = %s", r.Status)
		}
		var out admin.CodeResult
		if err := json.NewDecoder(r.Body).Decode(&out); err != nil {
			t.Fatal(err)
		}
		return out
	}

	invUsed := issueInvite()
	invRevoked := issueInvite()
	invActive := issueInvite()

	// Consume invUsed via registration -> used.
	if r := call("POST", "/api/v1/register", `{"username":"carol","password":"correct horse battery","invite_code":"`+invUsed.Code+`"}`, ""); r.StatusCode != 201 {
		t.Fatalf("register with invUsed = %s", r.Status)
	}
	// Revoking an already used invite -> 409 conflict.
	if r := call("DELETE", "/api/v1/admin/invites/"+invUsed.ID, `{"reason":"late"}`, adminTok); r.StatusCode != 409 {
		t.Fatalf("revoke used invite = %d, want 409", r.StatusCode)
	}
	// Revoke invRevoked -> 204; subsequent register must fail; second revoke -> 409.
	if r := call("DELETE", "/api/v1/admin/invites/"+invRevoked.ID, `{"reason":"mistake"}`, adminTok); r.StatusCode != 204 {
		t.Fatalf("revoke active invite = %d, want 204", r.StatusCode)
	}
	if r := call("POST", "/api/v1/register", `{"username":"dave","password":"correct horse battery","invite_code":"`+invRevoked.Code+`"}`, ""); r.StatusCode != 400 {
		t.Fatalf("register with revoked invite = %d, want 400", r.StatusCode)
	}
	if r := call("DELETE", "/api/v1/admin/invites/"+invRevoked.ID, `{}`, adminTok); r.StatusCode != 409 {
		t.Fatalf("double revoke invite = %d, want 409", r.StatusCode)
	}

	// Legacy /admin/invites must NOT include revoked invites (keeps FileStationAdmin compatible).
	legResp := call("GET", "/api/v1/admin/invites?status=all&limit=100", "", adminTok)
	var leg struct {
		Items []admin.InviteView `json:"items"`
	}
	if err := json.NewDecoder(legResp.Body).Decode(&leg); err != nil {
		t.Fatal(err)
	}
	for _, it := range leg.Items {
		if it.ID == invRevoked.ID || it.Status == "revoked" {
			t.Fatalf("legacy /admin/invites must not expose revoked invite: %+v", it)
		}
	}

	// Reset codes: issue rst1 (will be superseded by rst2), rst2 (will be manually revoked), rst3 (will be used).
	rst1 := issueReset(bobID)
	rst2 := issueReset(bobID) // supersedes rst1 -> rst1 becomes revoked while staying in history!
	// Verify rst1 is rejected on password reset.
	if r := call("POST", "/api/v1/password/reset", `{"username":"bob","reset_code":"`+rst1.Code+`","new_password":"new correct horse battery"}`, ""); r.StatusCode != 400 {
		t.Fatalf("superseded reset code = %d, want 400", r.StatusCode)
	}
	// Manually revoke rst2 -> 204, rejected on reset, double revoke -> 409.
	if r := call("DELETE", "/api/v1/admin/reset-codes/"+rst2.ID, `{"reason":"manual"}`, adminTok); r.StatusCode != 204 {
		t.Fatalf("revoke reset code = %d, want 204", r.StatusCode)
	}
	if r := call("POST", "/api/v1/password/reset", `{"username":"bob","reset_code":"`+rst2.Code+`","new_password":"new correct horse battery"}`, ""); r.StatusCode != 400 {
		t.Fatalf("revoked reset code = %d, want 400", r.StatusCode)
	}
	// Issue rst3 and consume it -> used; late revoke of rst1 must NOT affect rst3 or rst2; revoking used rst3 -> 409.
	rst3 := issueReset(bobID)
	if r := call("DELETE", "/api/v1/admin/reset-codes/"+rst1.ID, `{}`, adminTok); r.StatusCode != 409 {
		t.Fatalf("late revoke of old reset = %d, want 409", r.StatusCode)
	}
	if r := call("POST", "/api/v1/password/reset", `{"username":"bob","reset_code":"`+rst3.Code+`","new_password":"new correct horse battery"}`, ""); r.StatusCode != 204 {
		t.Fatalf("reset with rst3 = %d, want 204", r.StatusCode)
	}
	if r := call("DELETE", "/api/v1/admin/reset-codes/"+rst3.ID, `{}`, adminTok); r.StatusCode != 409 {
		t.Fatalf("revoke used reset = %d, want 409", r.StatusCode)
	}
	// Issue rst4 after rst3 was used: rst3 MUST remain used (not overwritten to revoked!).
	rst4 := issueReset(bobID)

	// 5. Paginate ALL codes with limit=2 across same-second rows -> zero duplicates, zero omissions, no plaintext leakage.
	seen := map[string]admin.CodeView{}
	cursor := ""
	for page := 0; page < 20; page++ {
		path := "/api/v1/admin/codes?limit=2"
		if cursor != "" {
			path += "&cursor=" + url.QueryEscape(cursor)
		}
		r := call("GET", path, "", adminTok)
		if r.StatusCode != 200 {
			b, _ := io.ReadAll(r.Body)
			t.Fatalf("codes page %d = %s %s", page, r.Status, b)
		}
		raw, _ := io.ReadAll(r.Body)
		for _, secret := range []string{invUsed.Code, invRevoked.Code, invActive.Code, rst1.Code, rst2.Code, rst3.Code, rst4.Code} {
			if strings.Contains(string(raw), secret) {
				t.Fatalf("plaintext code leaked in /admin/codes")
			}
		}
		var out struct {
			Items      []admin.CodeView `json:"items"`
			NextCursor *string          `json:"next_cursor"`
		}
		if err := json.Unmarshal(raw, &out); err != nil {
			t.Fatal(err)
		}
		for _, it := range out.Items {
			k := it.Kind + ":" + it.ID
			if _, dup := seen[k]; dup {
				t.Fatalf("duplicate code across pages: %s", k)
			}
			seen[k] = it
		}
		if out.NextCursor == nil || *out.NextCursor == "" {
			break
		}
		cursor = *out.NextCursor
	}

	expectState := func(kind, id, wantStatus string) {
		t.Helper()
		it, ok := seen[kind+":"+id]
		if !ok {
			t.Fatalf("missing %s:%s in paginated /admin/codes", kind, id)
		}
		if it.Status != wantStatus {
			t.Fatalf("%s:%s status = %q, want %q", kind, id, it.Status, wantStatus)
		}
		if kind == "invite" && it.Target != nil {
			t.Fatalf("invite must have null target, got %+v", it.Target)
		}
		if kind == "reset" && (it.Target == nil || it.Target.ID != bobID || it.Target.Username != "bob") {
			t.Fatalf("reset target = %+v, want bob/%d", it.Target, bobID)
		}
	}
	expectState("invite", invUsed.ID, "used")
	expectState("invite", invRevoked.ID, "revoked")
	expectState("invite", invActive.ID, "active")
	expectState("reset", rst1.ID, "revoked")
	expectState("reset", rst2.ID, "revoked")
	expectState("reset", rst3.ID, "used")
	expectState("reset", rst4.ID, "active")

	// 6. Filter combinations & invalid enums.
	if r := call("GET", "/api/v1/admin/codes?kind=bogus", "", adminTok); r.StatusCode != 400 {
		t.Fatalf("bad kind = %d, want 400", r.StatusCode)
	}
	if r := call("GET", "/api/v1/admin/codes?status=bogus", "", adminTok); r.StatusCode != 400 {
		t.Fatalf("bad status = %d, want 400", r.StatusCode)
	}
	revRstResp := call("GET", "/api/v1/admin/codes?kind=reset&status=revoked", "", adminTok)
	var revRst struct {
		Items []admin.CodeView `json:"items"`
	}
	if err := json.NewDecoder(revRstResp.Body).Decode(&revRst); err != nil {
		t.Fatal(err)
	}
	if len(revRst.Items) != 2 {
		t.Fatalf("revoked resets = %d, want 2", len(revRst.Items))
	}

	// 7. Batch refresh by repeated key={kind}:{id}.
	keyURL := "/api/v1/admin/codes?key=reset:" + rst3.ID + "&key=invite:" + invRevoked.ID + "&key=reset:00000000000000000000000000000000"
	kResp := call("GET", keyURL, "", adminTok)
	if kResp.StatusCode != 200 {
		b, _ := io.ReadAll(kResp.Body)
		t.Fatalf("key lookup = %s %s", kResp.Status, b)
	}
	var kOut struct {
		Items      []admin.CodeView `json:"items"`
		NextCursor *string          `json:"next_cursor"`
	}
	if err := json.NewDecoder(kResp.Body).Decode(&kOut); err != nil {
		t.Fatal(err)
	}
	if len(kOut.Items) != 2 || kOut.NextCursor != nil {
		t.Fatalf("key lookup items=%d next=%v, want 2 nil", len(kOut.Items), kOut.NextCursor)
	}
	// Bad key format -> 400.
	if r := call("GET", "/api/v1/admin/codes?key=badformat", "", adminTok); r.StatusCode != 400 {
		t.Fatalf("bad key = %d, want 400", r.StatusCode)
	}
}
