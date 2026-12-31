//go:build linux

package httpapi

import (
	"bytes"
	"context"
	"encoding/json"
	"io"
	"net/http"
	"net/http/httptest"
	"testing"
	"time"

	"transit/internal/auth"
	"transit/internal/config"
	"transit/internal/files"
	"transit/internal/filetype"
	"transit/internal/guard"
	"transit/internal/media"
	"transit/internal/preview"
	"transit/internal/sharing"
	"transit/internal/storage"
	"transit/internal/store"
	"transit/internal/thumbs"
	"transit/internal/transfer"
	"transit/internal/upload"
)

func TestFileKindClassificationFilterAndRename(t *testing.T) {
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

	server := httptest.NewServer(New(cfg, Deps{
		Accounts:   accounts,
		Protection: guard.New(cfg, db),
		Uploads:    upload.New(cfg, db, disk),
		Files:      files.New(cfg, db, disk),
		Public:     sharing.NewPublic(cfg, db, disk),
		Shares:     sharing.New(cfg, db, disk),
		Streaming:  transfer.New(),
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
	if r := jsonCall("POST", "/api/v1/register", `{"username":"alice","password":"test-password-123","invite_code":"`+invite+`"}`, ""); r.StatusCode != 201 {
		t.Fatalf("register: %d", r.StatusCode)
	}
	loginResp := jsonCall("POST", "/api/v1/login", `{"username":"alice","password":"test-password-123"}`, "")
	var login auth.Login
	_ = json.NewDecoder(loginResp.Body).Decode(&login)
	tok := login.Token

	uploadBytes := func(name string, payload []byte) files.File {
		t.Helper()
		reqBody, _ := json.Marshal(map[string]any{"name": name, "size": len(payload)})
		resp := jsonCall("POST", "/api/v1/uploads", string(reqBody), tok)
		if resp.StatusCode != 201 {
			t.Fatalf("create upload %s: %d", name, resp.StatusCode)
		}
		var created upload.Upload
		_ = json.NewDecoder(resp.Body).Decode(&created)
		patch := call("PATCH", "/api/v1/uploads/"+created.ID, bytes.NewReader(payload), tok, map[string]string{
			"Upload-Offset": "0",
			"Content-Type":  "application/offset+octet-stream",
		})
		if patch.StatusCode != 204 {
			t.Fatalf("patch %s: %d", name, patch.StatusCode)
		}
		id := patch.Header.Get("X-File-Id")
		get := call("GET", "/api/v1/files/"+id, nil, tok, nil)
		if get.StatusCode != 200 {
			t.Fatalf("get %s: %d", name, get.StatusCode)
		}
		var f files.File
		_ = json.NewDecoder(get.Body).Decode(&f)
		return f
	}

	// Minimal ZIP local file header -> http.DetectContentType returns application/zip.
	zipBytes := append([]byte{'P', 'K', 0x03, 0x04}, bytes.Repeat([]byte{0}, 32)...)
	docx := uploadBytes("report.docx", zipBytes)
	code := uploadBytes("main.go", []byte("package main\nfunc main() {}\n"))
	model := uploadBytes("bracket.prt", []byte{0x00, 0x01, 0x02, 0x03, 0x04, 0x05})
	txt := uploadBytes("notes.txt", []byte("hello world\n"))
	pic := uploadBytes("pic.png", makeSmallPNG(t))

	if docx.ContentType != "application/zip" || docx.Kind != filetype.Document {
		t.Fatalf("docx = %+v, want zip/document", docx)
	}
	if code.Kind != filetype.Code || model.Kind != filetype.Model || txt.Kind != filetype.Text || pic.Kind != filetype.Image {
		t.Fatalf("unexpected kinds: code=%s model=%s txt=%s pic=%s", code.Kind, model.Kind, txt.Kind, pic.Kind)
	}

	// Rename notes.txt -> config.yaml updates kind to code without altering content_type.
	ren := jsonCall("PATCH", "/api/v1/files/"+txt.ID, `{"name":"config.yaml"}`, tok)
	if ren.StatusCode != 200 {
		t.Fatalf("rename: %d", ren.StatusCode)
	}
	var renamed files.File
	_ = json.NewDecoder(ren.Body).Decode(&renamed)
	if renamed.Kind != filetype.Code || renamed.ContentType != txt.ContentType {
		t.Fatalf("renamed = %+v, want kind=code content_type=%s", renamed, txt.ContentType)
	}

	// Filter /api/v1/files?kind=code,model with pagination.
	p1 := call("GET", "/api/v1/files?kind=code,model&limit=2", nil, tok, nil)
	if p1.StatusCode != 200 {
		t.Fatalf("filter p1: %d", p1.StatusCode)
	}
	var page1 struct {
		Items      []files.File `json:"items"`
		NextCursor *string      `json:"next_cursor"`
	}
	_ = json.NewDecoder(p1.Body).Decode(&page1)
	if len(page1.Items) != 2 || page1.NextCursor == nil {
		t.Fatalf("page1 = %+v", page1)
	}
	// Using a kind-scoped cursor with a different kind filter must fail cleanly with 400.
	if bad := call("GET", "/api/v1/files?kind=image&cursor="+*page1.NextCursor, nil, tok, nil); bad.StatusCode != 400 {
		t.Fatalf("mismatched kind cursor = %d, want 400", bad.StatusCode)
	}
	if bad := call("GET", "/api/v1/files?kind=not_a_kind", nil, tok, nil); bad.StatusCode != 400 {
		t.Fatalf("invalid kind = %d, want 400", bad.StatusCode)
	}
	p2 := call("GET", "/api/v1/files?kind=code,model&limit=2&cursor="+*page1.NextCursor, nil, tok, nil)
	if p2.StatusCode != 200 {
		t.Fatalf("filter p2: %d", p2.StatusCode)
	}
	var page2 struct {
		Items      []files.File `json:"items"`
		NextCursor *string      `json:"next_cursor"`
	}
	_ = json.NewDecoder(p2.Body).Decode(&page2)
	if len(page2.Items) != 1 || page2.NextCursor != nil {
		t.Fatalf("page2 = %+v", page2)
	}

	// /api/v1/me/stats includes files_by_kind breakdown.
	stResp := call("GET", "/api/v1/me/stats", nil, tok, nil)
	var st auth.AccountStats
	_ = json.NewDecoder(stResp.Body).Decode(&st)
	counts := map[string]int64{}
	for _, ks := range st.FilesByKind {
		counts[ks.Kind] = ks.Count
	}
	if counts[filetype.Code] != 2 || counts[filetype.Document] != 1 || counts[filetype.Model] != 1 || counts[filetype.Image] != 1 {
		t.Fatalf("unexpected files_by_kind: %+v", st.FilesByKind)
	}

	// Public area ?kind= filter + Entry.Kind.
	if r := call("PUT", "/api/v1/files/"+docx.ID+"/public", nil, tok, nil); r.StatusCode != 200 {
		t.Fatalf("publish docx: %d", r.StatusCode)
	}
	if r := call("PUT", "/api/v1/files/"+pic.ID+"/public", nil, tok, nil); r.StatusCode != 200 {
		t.Fatalf("publish pic: %d", r.StatusCode)
	}
	pubResp := call("GET", "/api/v1/public?kind=document", nil, tok, nil)
	if pubResp.StatusCode != 200 {
		t.Fatalf("public kind filter: %d", pubResp.StatusCode)
	}
	var pubPage struct {
		Items []sharing.Entry `json:"items"`
	}
	_ = json.NewDecoder(pubResp.Body).Decode(&pubPage)
	if len(pubPage.Items) != 1 || pubPage.Items[0].ID != docx.ID || pubPage.Items[0].Kind != filetype.Document {
		t.Fatalf("unexpected public filtered items: %+v", pubPage.Items)
	}

	// Pickup share info exposes Kind when unlocked.
	shResp := jsonCall("POST", "/api/v1/files/"+docx.ID+"/shares", `{"requires_code":false}`, tok)
	var createdShare sharing.Created
	_ = json.NewDecoder(shResp.Body).Decode(&createdShare)
	insResp := call("GET", "/api/v1/s/"+createdShare.Token, nil, "", nil)
	var info sharing.Info
	_ = json.NewDecoder(insResp.Body).Decode(&info)
	if info.Kind != filetype.Document {
		t.Fatalf("share info kind = %q, want document", info.Kind)
	}
}

func TestSpoofedExecutableAndMismatchBlockedFromPreviewThumbMedia(t *testing.T) {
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
	previews, err := preview.New(cfg, dir)
	if err != nil {
		t.Fatal(err)
	}
	server := httptest.NewServer(New(cfg, Deps{
		Accounts:   accounts,
		Protection: guard.New(cfg, db),
		Uploads:    upload.New(cfg, db, disk),
		Files:      files.New(cfg, db, disk),
		Public:     sharing.NewPublic(cfg, db, disk),
		Shares:     sharing.New(cfg, db, disk),
		Preview:    previews,
		Streaming:  transfer.New(),
		Thumbs:     thumbs.New(disk),
		Media:      media.New(db, disk),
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

	invite, _ := accounts.NewInvite(ctx, time.Hour)
	jsonCall("POST", "/api/v1/register", `{"username":"alice","password":"test-password-123","invite_code":"`+invite+`"}`, "")
	loginResp := jsonCall("POST", "/api/v1/login", `{"username":"alice","password":"test-password-123"}`, "")
	var login auth.Login
	_ = json.NewDecoder(loginResp.Body).Decode(&login)
	tok := login.Token

	uploadBytes := func(name string, payload []byte) files.File {
		t.Helper()
		reqBody, _ := json.Marshal(map[string]any{"name": name, "size": len(payload)})
		resp := jsonCall("POST", "/api/v1/uploads", string(reqBody), tok)
		var created upload.Upload
		_ = json.NewDecoder(resp.Body).Decode(&created)
		patch := call("PATCH", "/api/v1/uploads/"+created.ID, bytes.NewReader(payload), tok, map[string]string{
			"Upload-Offset": "0",
			"Content-Type":  "application/offset+octet-stream",
		})
		id := patch.Header.Get("X-File-Id")
		get := call("GET", "/api/v1/files/"+id, nil, tok, nil)
		var f files.File
		_ = json.NewDecoder(get.Body).Decode(&f)
		return f
	}

	// 1. Windows PE disguised as avatar.png -> executable + spoofed, thumb/media=204, preview=415
	pe := make([]byte, 0x90)
	pe[0], pe[1], pe[0x3C] = 'M', 'Z', 0x80
	copy(pe[0x80:], []byte{'P', 'E', 0, 0})
	spoofPE := uploadBytes("avatar.png", pe)
	if spoofPE.Kind != filetype.Executable || spoofPE.Risk != filetype.RiskSpoofed {
		t.Fatalf("spoofPE = %+v, want executable/spoofed", spoofPE)
	}
	if r := call("GET", "/api/v1/files/"+spoofPE.ID+"/thumb", nil, tok, nil); r.StatusCode != 204 {
		t.Fatalf("spoofed thumb = %d, want 204", r.StatusCode)
	}
	if r := call("GET", "/api/v1/files/"+spoofPE.ID+"/media", nil, tok, nil); r.StatusCode != 204 {
		t.Fatalf("spoofed media = %d, want 204", r.StatusCode)
	}
	if r := call("POST", "/api/v1/files/"+spoofPE.ID+"/preview-url", nil, tok, nil); r.StatusCode != 415 {
		t.Fatalf("spoofed preview = %d, want 415", r.StatusCode)
	}

	// Public area also exposes risk and blocks public media/preview.
	if r := call("PUT", "/api/v1/files/"+spoofPE.ID+"/public", nil, tok, nil); r.StatusCode != 200 {
		t.Fatalf("publish spoofPE = %d", r.StatusCode)
	} else {
		var pub sharing.Entry
		_ = json.NewDecoder(r.Body).Decode(&pub)
		if pub.Risk != filetype.RiskSpoofed {
			t.Fatalf("public entry risk = %q, want spoofed", pub.Risk)
		}
	}
	if r := call("GET", "/api/v1/public/"+spoofPE.ID+"/media", nil, tok, nil); r.StatusCode != 204 {
		t.Fatalf("public spoofed media = %d, want 204", r.StatusCode)
	}
	if r := call("POST", "/api/v1/public/"+spoofPE.ID+"/preview-url", nil, tok, nil); r.StatusCode != 415 {
		t.Fatalf("public spoofed preview = %d, want 415", r.StatusCode)
	}

	// 2. macOS Mach-O disguised as contract.pdf & Linux ELF disguised as photo.jpg
	macho := uploadBytes("contract.pdf", []byte{0xCF, 0xFA, 0xED, 0xFE, 0x0C, 0x00, 0x00, 0x01})
	elf := uploadBytes("photo.jpg", []byte{0x7F, 'E', 'L', 'F', 2, 1, 1, 0})
	if macho.Kind != filetype.Executable || macho.Risk != filetype.RiskSpoofed {
		t.Fatalf("macho spoof = %+v", macho)
	}
	if elf.Kind != filetype.Executable || elf.Risk != filetype.RiskSpoofed {
		t.Fatalf("elf spoof = %+v", elf)
	}

	// 3. Valid PNG named hack.png.exe -> double_ext -> blocked from preview/thumb!
	dbl := uploadBytes("hack.png.exe", makeSmallPNG(t))
	if dbl.Kind != filetype.Executable || dbl.Risk != filetype.RiskDoubleExt {
		t.Fatalf("double_ext = %+v", dbl)
	}
	if r := call("POST", "/api/v1/files/"+dbl.ID+"/preview-url", nil, tok, nil); r.StatusCode != 415 {
		t.Fatalf("double_ext preview = %d, want 415", r.StatusCode)
	}

	// 4. Real PNG renamed to .pdf -> mismatch + preview blocked!
	okPNG := uploadBytes("real.png", makeSmallPNG(t))
	if okPNG.Risk != "" {
		t.Fatalf("real.png unexpected risk: %q", okPNG.Risk)
	}
	ren := jsonCall("PATCH", "/api/v1/files/"+okPNG.ID, `{"name":"fake.pdf"}`, tok)
	var renamed files.File
	_ = json.NewDecoder(ren.Body).Decode(&renamed)
	if renamed.Risk != filetype.RiskMismatch || renamed.Kind != filetype.Image {
		t.Fatalf("renamed mismatch = %+v, want kind=image risk=mismatch", renamed)
	}
	if r := call("POST", "/api/v1/files/"+okPNG.ID+"/preview-url", nil, tok, nil); r.StatusCode != 415 {
		t.Fatalf("mismatched rename preview = %d, want 415", r.StatusCode)
	}
}
