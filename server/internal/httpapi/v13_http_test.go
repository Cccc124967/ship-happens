//go:build linux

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
	"transit/internal/clipboard"
	"transit/internal/config"
	"transit/internal/events"
	"transit/internal/files"
	"transit/internal/guard"
	"transit/internal/storage"
	"transit/internal/store"
	"transit/internal/upload"
)

func TestV13UploadRetentionSecondsAndClipboardExpiryHTTP(t *testing.T) {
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
	uploads := upload.New(cfg, db, disk)
	library := files.New(cfg, db, disk)
	clips := clipboard.New(db)
	hub := events.New()

	server := httptest.NewServer(New(cfg, Deps{
		Accounts:   accounts,
		Protection: guard.New(cfg, db),
		Uploads:    uploads,
		Files:      library,
		Clipboard:  clips,
		Events:     hub,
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
	jsonCall := func(method, path, payload, token string) *http.Response {
		return call(method, path, bytes.NewBufferString(payload), token, map[string]string{"Content-Type": "application/json"})
	}

	invite, err := accounts.NewInvite(ctx, time.Hour)
	if err != nil {
		t.Fatal(err)
	}
	if r := jsonCall("POST", "/api/v1/register", `{"username":"alice","password":"correct horse battery","invite_code":"`+invite+`"}`, ""); r.StatusCode != 201 {
		t.Fatalf("register: %s", r.Status)
	}
	lg := jsonCall("POST", "/api/v1/login", `{"username":"alice","password":"correct horse battery"}`, "")
	var loginOut struct {
		Token string `json:"token"`
	}
	if err := json.NewDecoder(lg.Body).Decode(&loginOut); err != nil {
		t.Fatal(err)
	}
	tok := loginOut.Token

	// 1. GET /api/v1/limits advertises clipboard_retention: true.
	limResp := call("GET", "/api/v1/limits", nil, tok, nil)
	if limResp.StatusCode != 200 {
		t.Fatalf("limits: %s", limResp.Status)
	}
	var lim map[string]any
	if err := json.NewDecoder(limResp.Body).Decode(&lim); err != nil {
		t.Fatal(err)
	}
	if lim["clipboard_retention"] != true {
		t.Fatalf("limits.clipboard_retention = %v, want true", lim["clipboard_retention"])
	}

	// 2. Upload files with 24h, 168h, 720h, and persistent; verify upload_retention_seconds persists across rename & retention toggles.
	uploadFile := func(name, extraJSON string) string {
		t.Helper()
		payload := []byte("hello world")
		req := `{"name":"` + name + `","size":` + strconv.Itoa(len(payload)) + extraJSON + `}`
		cr := jsonCall("POST", "/api/v1/uploads", req, tok)
		if cr.StatusCode != 201 {
			b, _ := io.ReadAll(cr.Body)
			t.Fatalf("create upload %s: %s %s", name, cr.Status, b)
		}
		var up struct {
			ID string `json:"id"`
		}
		if err := json.NewDecoder(cr.Body).Decode(&up); err != nil {
			t.Fatal(err)
		}
		pr := call("PATCH", "/api/v1/uploads/"+up.ID, bytes.NewReader(payload), tok, map[string]string{"Upload-Offset": "0"})
		if pr.StatusCode != 204 {
			t.Fatalf("patch %s: %s", name, pr.Status)
		}
		return pr.Header.Get("X-File-Id")
	}

	id24h := uploadFile("d1.txt", `,"retention":"temporary","expires_in":"24h"`)
	id7d := uploadFile("d7.txt", `,"retention":"temporary","expires_in":"168h"`)
	id30d := uploadFile("d30.txt", `,"retention":"temporary","expires_in":"720h"`)
	idPerm := uploadFile("perm.txt", `,"retention":"persistent"`)

	// Insert one legacy file with NULL upload_retention_seconds to verify field omission!
	legacyID := "0123456789abcdef0123456789abcdef"
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.ExecContext(ctx,
			"INSERT INTO files(id,owner_id,name,size,sha256,content_type,kind,risk,expires_at,created_at,updated_at) VALUES(?,1,'legacy.txt',5,zeroblob(32),'text/plain','text','',?,1,1)",
			legacyID, time.Now().Add(24*time.Hour).Unix())
		return err
	}); err != nil {
		t.Fatal(err)
	}

	checkRet := func(fileID string, want *int64) {
		t.Helper()
		r := call("GET", "/api/v1/files/"+fileID, nil, tok, nil)
		if r.StatusCode != 200 {
			t.Fatalf("get %s: %s", fileID, r.Status)
		}
		raw, _ := io.ReadAll(r.Body)
		var m map[string]any
		if err := json.Unmarshal(raw, &m); err != nil {
			t.Fatal(err)
		}
		val, present := m["upload_retention_seconds"]
		if want == nil {
			if present {
				t.Fatalf("%s expected upload_retention_seconds omitted, got %v", fileID, val)
			}
			return
		}
		if !present || int64(val.(float64)) != *want {
			t.Fatalf("%s upload_retention_seconds = %v (present=%v), want %d", fileID, val, present, *want)
		}
	}
	v86400, v604800, v2592000, v0 := int64(86400), int64(604800), int64(2592000), int64(0)
	checkRet(id24h, &v86400)
	checkRet(id7d, &v604800)
	checkRet(id30d, &v2592000)
	checkRet(idPerm, &v0)
	checkRet(legacyID, nil)

	// Rename and toggle retention on id24h -> upload_retention_seconds MUST stay 86400!
	if r := jsonCall("PATCH", "/api/v1/files/"+id24h, `{"name":"d1-renamed.txt","retention":"persistent"}`, tok); r.StatusCode != 200 {
		t.Fatalf("patch persistent: %s", r.Status)
	}
	checkRet(id24h, &v86400)
	if r := jsonCall("PATCH", "/api/v1/files/"+id24h, `{"retention":"temporary"}`, tok); r.StatusCode != 200 {
		t.Fatalf("patch back temporary: %s", r.Status)
	}
	checkRet(id24h, &v86400)

	// 3. Clipboard HTTP: temporary, persistent, legacy, invalid 400, expired hidden & 404 on delete.
	cTmpResp := jsonCall("POST", "/api/v1/clipboard", `{"content":"timed text","retention":"temporary","expires_in":"24h"}`, tok)
	if cTmpResp.StatusCode != 201 {
		b, _ := io.ReadAll(cTmpResp.Body)
		t.Fatalf("create timed clip: %s %s", cTmpResp.Status, b)
	}
	var cTmp clipboard.Entry
	if err := json.NewDecoder(cTmpResp.Body).Decode(&cTmp); err != nil {
		t.Fatal(err)
	}
	if cTmp.ExpiresAt == nil || *cTmp.ExpiresAt != cTmp.CreatedAt+86400 {
		t.Fatalf("timed clip = %+v", cTmp)
	}

	cPermResp := jsonCall("POST", "/api/v1/clipboard", `{"content":"perm text","retention":"persistent"}`, tok)
	if cPermResp.StatusCode != 201 {
		t.Fatalf("create perm clip: %s", cPermResp.Status)
	}
	cLegResp := jsonCall("POST", "/api/v1/clipboard", `{"content":"legacy text"}`, tok)
	if cLegResp.StatusCode != 201 {
		t.Fatalf("create legacy clip: %s", cLegResp.Status)
	}

	for _, badBody := range []string{
		`{"content":"bad","retention":"temporary"}`,
		`{"content":"bad","retention":"temporary","expires_in":"12h"}`,
		`{"content":"bad","retention":"persistent","expires_in":"24h"}`,
		`{"content":"bad","expires_in":"24h"}`,
		`{"content":"bad","retention":"unknown"}`,
	} {
		if r := jsonCall("POST", "/api/v1/clipboard", badBody, tok); r.StatusCode != 400 {
			t.Fatalf("bad clipboard %s = %d, want 400", badBody, r.StatusCode)
		}
	}

	// Expire cTmp in DB to simulate elapsed time -> GET excludes it, DELETE returns 404.
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.ExecContext(ctx, "UPDATE clipboard_entries SET expires_at = ? WHERE id = ?", time.Now().Unix()-1, cTmp.ID)
		return err
	}); err != nil {
		t.Fatal(err)
	}
	listResp := call("GET", "/api/v1/clipboard", nil, tok, nil)
	var listOut struct {
		Items []clipboard.Entry `json:"items"`
	}
	if err := json.NewDecoder(listResp.Body).Decode(&listOut); err != nil {
		t.Fatal(err)
	}
	if len(listOut.Items) != 2 {
		t.Fatalf("active clips = %d, want 2", len(listOut.Items))
	}
	if r := call("DELETE", "/api/v1/clipboard/"+cTmp.ID, nil, tok, nil); r.StatusCode != 404 {
		t.Fatalf("delete expired clip = %d, want 404", r.StatusCode)
	}
}
