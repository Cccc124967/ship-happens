package httpapi

import (
	"bytes"
	"context"
	"encoding/json"
	"io"
	"net/http"
	"net/http/httptest"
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

// pngPayload is just enough of a PNG signature for DetectContentType.
func pngPayload() []byte {
	payload := make([]byte, 32)
	copy(payload, []byte("\x89PNG\r\n\x1a\n"))
	return payload
}

func TestPublicAndPickupHTTPFlow(t *testing.T) {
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
	previews, err := preview.New(cfg, directory)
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
	login := func(username string) string {
		t.Helper()
		invite, err := accounts.NewInvite(ctx, time.Hour)
		if err != nil {
			t.Fatal(err)
		}
		if response := jsonCall("POST", "/api/v1/register",
			`{"username":"`+username+`","password":"test-password-123","invite_code":"`+invite+`"}`, ""); response.StatusCode != 201 {
			body, _ := io.ReadAll(response.Body)
			t.Fatalf("register %s: %s %s", username, response.Status, body)
		}
		response := jsonCall("POST", "/api/v1/login", `{"username":"`+username+`","password":"test-password-123"}`, "")
		if response.StatusCode != 200 {
			body, _ := io.ReadAll(response.Body)
			t.Fatalf("login %s: %s %s", username, response.Status, body)
		}
		var session auth.Login
		if err := json.NewDecoder(response.Body).Decode(&session); err != nil {
			t.Fatal(err)
		}
		return session.Token
	}
	alice := login("alice")
	bob := login("bob")

	payload := pngPayload()
	response := jsonCall("POST", "/api/v1/uploads", `{"name":"note.png","size":32}`, alice)
	if response.StatusCode != 201 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("create upload: %s %s", response.Status, body)
	}
	var created upload.Upload
	if err := json.NewDecoder(response.Body).Decode(&created); err != nil {
		t.Fatal(err)
	}
	if response := call("PATCH", "/api/v1/uploads/"+created.ID, bytes.NewReader(payload), alice,
		map[string]string{"Upload-Offset": "0"}); response.StatusCode != 204 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("upload bytes: %s %s", response.Status, body)
	}
	fileID := created.ID

	// Publishing
	if response := call("PUT", "/api/v1/files/"+fileID+"/public", nil, alice, nil); response.StatusCode != 200 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("publish: %s %s", response.Status, body)
	}
	response = call("GET", "/api/v1/public", nil, bob, nil)
	if response.StatusCode != 200 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("timeline: %s %s", response.Status, body)
	}
	var timeline struct {
		Items []sharing.Entry `json:"items"`
	}
	if err := json.NewDecoder(response.Body).Decode(&timeline); err != nil {
		t.Fatal(err)
	}
	if len(timeline.Items) != 1 || timeline.Items[0].ID != fileID || timeline.Items[0].Owner != "alice" {
		t.Fatalf("timeline = %+v", timeline.Items)
	}

	response = call("GET", "/api/v1/public/"+fileID+"/content", nil, bob, map[string]string{"Range": "bytes=0-3"})
	if response.StatusCode != 206 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("public range: %s %s", response.Status, body)
	}
	if body, _ := io.ReadAll(response.Body); !bytes.Equal(body, payload[:4]) {
		t.Fatalf("public range body = %q", body)
	}

	// HTML is never previewable, not even for its owner: it would run on the
	// preview origin with the site's cookies in scope.
	htmlBody := []byte("<html><body>hi</body></html>")
	if len(htmlBody) != 28 {
		t.Fatalf("html fixture length = %d", len(htmlBody))
	}
	response = jsonCall("POST", "/api/v1/uploads", `{"name":"page.html","size":28}`, alice)
	if response.StatusCode != 201 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("create html upload: %s %s", response.Status, body)
	}
	var htmlUpload upload.Upload
	if err := json.NewDecoder(response.Body).Decode(&htmlUpload); err != nil {
		t.Fatal(err)
	}
	if response := call("PATCH", "/api/v1/uploads/"+htmlUpload.ID, bytes.NewReader(htmlBody), alice,
		map[string]string{"Upload-Offset": "0"}); response.StatusCode != 204 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("upload html bytes: %s %s", response.Status, body)
	}
	response = jsonCall("POST", "/api/v1/files/"+htmlUpload.ID+"/preview-url", `{}`, alice)
	if response.StatusCode != 415 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("html preview: %s %s", response.Status, body)
	}

	// Preview URLs are only issued for whitelisted types.
	for path, who := range map[string]string{
		"/api/v1/files/" + fileID + "/preview-url":  alice,
		"/api/v1/public/" + fileID + "/preview-url": bob,
	} {
		response := jsonCall("POST", path, `{}`, who)
		if response.StatusCode != 200 {
			body, _ := io.ReadAll(response.Body)
			t.Fatalf("preview %s: %s %s", path, response.Status, body)
		}
		var issued struct {
			URL       string `json:"url"`
			ExpiresIn int64  `json:"expires_in"`
		}
		if err := json.NewDecoder(response.Body).Decode(&issued); err != nil {
			t.Fatal(err)
		}
		if !strings.Contains(issued.URL, "/p/"+fileID) || issued.ExpiresIn <= 0 {
			t.Fatalf("preview url = %+v", issued)
		}
	}

	// Pickup link with a code
	response = jsonCall("POST", "/api/v1/files/"+fileID+"/shares",
		`{"requires_code":true,"expires_in":"1h"}`, alice)
	if response.StatusCode != 201 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("create share: %s %s", response.Status, body)
	}
	var share sharing.Created
	if err := json.NewDecoder(response.Body).Decode(&share); err != nil {
		t.Fatal(err)
	}
	if share.Token == "" || share.Code == "" || share.ID == 0 {
		t.Fatalf("share = %+v", share)
	}

	response = call("GET", "/api/v1/s/"+share.Token, nil, bob, nil)
	if response.StatusCode != 200 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("inspect: %s %s", response.Status, body)
	}
	var info sharing.Info
	if err := json.NewDecoder(response.Body).Decode(&info); err != nil {
		t.Fatal(err)
	}
	if info.Unlocked || !info.RequiresCode || info.Name != "" {
		t.Fatalf("locked info = %+v", info)
	}

	if response := jsonCall("POST", "/api/v1/s/"+share.Token+"/unlock", `{"code":"NOPE"}`, bob); response.StatusCode != 400 {
		t.Fatalf("wrong code status = %s", response.Status)
	}
	if response := jsonCall("POST", "/api/v1/s/"+share.Token+"/unlock", `{"code":"`+share.Code+`"}`, bob); response.StatusCode != 200 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("unlock: %s %s", response.Status, body)
	}
	response = call("GET", "/api/v1/s/"+share.Token, nil, bob, nil)
	if err := json.NewDecoder(response.Body).Decode(&info); err != nil {
		t.Fatal(err)
	}
	if !info.Unlocked || info.Name != "note.png" || info.Size != 32 {
		t.Fatalf("unlocked info = %+v", info)
	}

	response = call("GET", "/api/v1/s/"+share.Token+"/content", nil, bob, nil)
	if response.StatusCode != 200 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("share content: %s %s", response.Status, body)
	}
	if body, _ := io.ReadAll(response.Body); !bytes.Equal(body, payload) {
		t.Fatalf("share content = %q", body)
	}
	if response := jsonCall("POST", "/api/v1/s/"+share.Token+"/preview-url", `{}`, bob); response.StatusCode != 200 {
		body, _ := io.ReadAll(response.Body)
		t.Fatalf("share preview: %s %s", response.Status, body)
	}

	// Anonymous pickup is rejected.
	if response := call("GET", "/api/v1/s/"+share.Token+"/content", nil, "", nil); response.StatusCode != 401 {
		t.Fatalf("anonymous content = %s", response.Status)
	}

	// Revocation is immediate.
	if response := call("DELETE", "/api/v1/shares/"+strconv.FormatInt(share.ID, 10), nil, alice, nil); response.StatusCode != 204 {
		t.Fatalf("revoke = %s", response.Status)
	}
	if response := call("GET", "/api/v1/s/"+share.Token+"/content", nil, bob, nil); response.StatusCode != 410 {
		t.Fatalf("revoked content = %s", response.Status)
	}

	// Unpublishing removes it from the timeline.
	if response := call("DELETE", "/api/v1/files/"+fileID+"/public", nil, alice, nil); response.StatusCode != 204 {
		t.Fatalf("unpublish = %s", response.Status)
	}
	response = call("GET", "/api/v1/public", nil, bob, nil)
	if err := json.NewDecoder(response.Body).Decode(&timeline); err != nil {
		t.Fatal(err)
	}
	if len(timeline.Items) != 0 {
		t.Fatalf("timeline after unpublish = %+v", timeline.Items)
	}
}

func TestAnonymousPublicPublishLifecycle(t *testing.T) {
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
	previews, err := preview.New(cfg, directory)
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
	login := func(username string) string {
		t.Helper()
		invite, err := accounts.NewInvite(ctx, time.Hour)
		if err != nil {
			t.Fatal(err)
		}
		if resp := jsonCall("POST", "/api/v1/register",
			`{"username":"`+username+`","password":"correct horse battery","invite_code":"`+invite+`"}`, ""); resp.StatusCode != 201 {
			t.Fatalf("register %s: %s", username, resp.Status)
		}
		resp := jsonCall("POST", "/api/v1/login", `{"username":"`+username+`","password":"correct horse battery"}`, "")
		if resp.StatusCode != 200 {
			t.Fatalf("login %s: %s", username, resp.Status)
		}
		var out struct {
			Token string `json:"token"`
		}
		if err := json.NewDecoder(resp.Body).Decode(&out); err != nil {
			t.Fatal(err)
		}
		return out.Token
	}

	alice := login("alice")
	bob := login("bob")

	payload := pngPayload()
	resp := jsonCall("POST", "/api/v1/uploads", `{"name":"secret.png","size":`+strconv.Itoa(len(payload))+`}`, alice)
	if resp.StatusCode != 201 {
		t.Fatalf("create upload: %s", resp.Status)
	}
	var up struct {
		ID string `json:"id"`
	}
	if err := json.NewDecoder(resp.Body).Decode(&up); err != nil {
		t.Fatal(err)
	}
	resp = call("PATCH", "/api/v1/uploads/"+up.ID, bytes.NewReader(payload), alice, map[string]string{"Upload-Offset": "0"})
	if resp.StatusCode != 204 {
		t.Fatalf("patch upload: %s", resp.Status)
	}
	fileID := resp.Header.Get("X-File-Id")

	// Non-owner cannot anonymously publish alice's file.
	if r := call("PUT", "/api/v1/files/"+fileID+"/public/anonymous", nil, bob, nil); r.StatusCode != 404 {
		t.Fatalf("non-owner anonymous publish = %s, want 404", r.Status)
	}

	// Owner publishes anonymously with empty body -> 200 receipt with anonymous=true and redacted owner.
	pubResp := call("PUT", "/api/v1/files/"+fileID+"/public/anonymous", nil, alice, nil)
	if pubResp.StatusCode != 200 {
		b, _ := io.ReadAll(pubResp.Body)
		t.Fatalf("anonymous publish = %s %s", pubResp.Status, b)
	}
	rawReceipt, err := io.ReadAll(pubResp.Body)
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(string(rawReceipt), `"alice"`) {
		t.Fatalf("anonymous receipt leaked owner: %s", rawReceipt)
	}
	var receipt sharing.Entry
	if err := json.Unmarshal(rawReceipt, &receipt); err != nil {
		t.Fatal(err)
	}
	if receipt.ID != fileID || !receipt.Anonymous || receipt.Owner != "" || receipt.PublishedAt <= 0 {
		t.Fatalf("unexpected anonymous receipt: %+v", receipt)
	}
	firstPublishedAt := receipt.PublishedAt

	// Owner's private file detail & list show public=true and public_anonymous=true.
	detailResp := call("GET", "/api/v1/files/"+fileID, nil, alice, nil)
	if detailResp.StatusCode != 200 {
		t.Fatalf("file detail = %s", detailResp.Status)
	}
	var priv files.File
	if err := json.NewDecoder(detailResp.Body).Decode(&priv); err != nil {
		t.Fatal(err)
	}
	if !priv.Public || !priv.PublicAnonymous {
		t.Fatalf("private file expected public=true public_anonymous=true, got %+v", priv)
	}

	// Bob reads public timeline: sees anonymous=true, owner="", zero mention of alice.
	tlResp := call("GET", "/api/v1/public", nil, bob, nil)
	if tlResp.StatusCode != 200 {
		t.Fatalf("public list = %s", tlResp.Status)
	}
	rawTimeline, err := io.ReadAll(tlResp.Body)
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(string(rawTimeline), `"alice"`) {
		t.Fatalf("public timeline leaked owner: %s", rawTimeline)
	}
	var timeline struct {
		Items []sharing.Entry `json:"items"`
	}
	if err := json.Unmarshal(rawTimeline, &timeline); err != nil {
		t.Fatal(err)
	}
	if len(timeline.Items) != 1 || !timeline.Items[0].Anonymous || timeline.Items[0].Owner != "" {
		t.Fatalf("unexpected public timeline: %+v", timeline.Items)
	}

	// Bob can download and request preview-url on anonymous public file.
	dlResp := call("GET", "/api/v1/public/"+fileID+"/content", nil, bob, nil)
	if dlResp.StatusCode != 200 {
		t.Fatalf("anonymous public download = %s", dlResp.Status)
	}
	if got, _ := io.ReadAll(dlResp.Body); !bytes.Equal(got, payload) {
		t.Fatalf("anonymous public download mismatch")
	}
	if pr := jsonCall("POST", "/api/v1/public/"+fileID+"/preview-url", `{}`, bob); pr.StatusCode != 200 {
		t.Fatalf("anonymous public preview = %s", pr.Status)
	}

	// Switching anonymous -> named keeps published_at and reveals owner while clearing public_anonymous.
	namedResp := call("PUT", "/api/v1/files/"+fileID+"/public", nil, alice, nil)
	if namedResp.StatusCode != 200 {
		t.Fatalf("switch to named = %s", namedResp.Status)
	}
	var named sharing.Entry
	if err := json.NewDecoder(namedResp.Body).Decode(&named); err != nil {
		t.Fatal(err)
	}
	if named.Anonymous || named.Owner != "alice" || named.PublishedAt != firstPublishedAt {
		t.Fatalf("switch to named unexpected entry: %+v", named)
	}
	detailResp2 := call("GET", "/api/v1/files/"+fileID, nil, alice, nil)
	var priv2 files.File
	if err := json.NewDecoder(detailResp2.Body).Decode(&priv2); err != nil {
		t.Fatal(err)
	}
	if !priv2.Public || priv2.PublicAnonymous {
		t.Fatalf("named private file expected public=true public_anonymous=false, got %+v", priv2)
	}

	// Switching named -> anonymous keeps published_at and redacts owner again.
	anonAgainResp := call("PUT", "/api/v1/files/"+fileID+"/public/anonymous", nil, alice, nil)
	if anonAgainResp.StatusCode != 200 {
		t.Fatalf("switch back to anonymous = %s", anonAgainResp.Status)
	}
	var anonAgain sharing.Entry
	if err := json.NewDecoder(anonAgainResp.Body).Decode(&anonAgain); err != nil {
		t.Fatal(err)
	}
	if !anonAgain.Anonymous || anonAgain.Owner != "" || anonAgain.PublishedAt != firstPublishedAt {
		t.Fatalf("switch back to anonymous unexpected entry: %+v", anonAgain)
	}

	// Owner withdraws anonymous post via DELETE /public -> 204 and both flags cleared.
	if r := call("DELETE", "/api/v1/files/"+fileID+"/public", nil, alice, nil); r.StatusCode != 204 {
		t.Fatalf("withdraw anonymous = %s", r.Status)
	}
	detailResp3 := call("GET", "/api/v1/files/"+fileID, nil, alice, nil)
	var priv3 files.File
	if err := json.NewDecoder(detailResp3.Body).Decode(&priv3); err != nil {
		t.Fatal(err)
	}
	if priv3.Public || priv3.PublicAnonymous {
		t.Fatalf("withdrawn private file expected public=false public_anonymous=false, got %+v", priv3)
	}
	if r := call("GET", "/api/v1/public/"+fileID+"/content", nil, bob, nil); r.StatusCode != 404 {
		t.Fatalf("withdrawn public content = %s, want 404", r.Status)
	}
}
