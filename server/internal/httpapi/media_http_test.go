//go:build linux

package httpapi

import (
	"bytes"
	"context"
	"encoding/json"
	"image"
	"image/color"
	"image/png"
	"io"
	"net/http"
	"net/http/httptest"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"testing"
	"time"

	"transit/internal/auth"
	"transit/internal/config"
	"transit/internal/files"
	"transit/internal/guard"
	"transit/internal/media"
	"transit/internal/sharing"
	"transit/internal/storage"
	"transit/internal/store"
	"transit/internal/thumbs"
	"transit/internal/transfer"
	"transit/internal/upload"
)

func TestMediaMetadataHTTP(t *testing.T) {
	if _, err := exec.LookPath("ffprobe"); err != nil {
		t.Skip("ffprobe is not installed")
	}
	if _, err := exec.LookPath("ffmpeg"); err != nil {
		t.Skip("ffmpeg is not installed")
	}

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

	server := httptest.NewServer(New(cfg, Deps{
		Accounts:   accounts,
		Protection: guard.New(cfg, db),
		Uploads:    upload.New(cfg, db, disk),
		Files:      files.New(cfg, db, disk),
		Public:     sharing.NewPublic(cfg, db, disk),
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
			`{"username":"`+username+`","password":"test-password-123","invite_code":"`+invite+`"}`, ""); resp.StatusCode != 201 {
			t.Fatalf("register %s: %d", username, resp.StatusCode)
		}
		resp := jsonCall("POST", "/api/v1/login", `{"username":"`+username+`","password":"test-password-123"}`, "")
		if resp.StatusCode != 200 {
			t.Fatalf("login %s: %d", username, resp.StatusCode)
		}
		var result struct {
			Token string `json:"token"`
		}
		if err := json.NewDecoder(resp.Body).Decode(&result); err != nil {
			t.Fatal(err)
		}
		return result.Token
	}
	uploadBytes := func(token, name string, payload []byte) string {
		t.Helper()
		reqBody, _ := json.Marshal(map[string]any{"name": name, "size": len(payload)})
		resp := jsonCall("POST", "/api/v1/uploads", string(reqBody), token)
		if resp.StatusCode != 201 {
			t.Fatalf("create upload %s: %d", name, resp.StatusCode)
		}
		var created upload.Upload
		if err := json.NewDecoder(resp.Body).Decode(&created); err != nil {
			t.Fatal(err)
		}
		patch := call("PATCH", "/api/v1/uploads/"+created.ID, bytes.NewReader(payload), token, map[string]string{
			"Upload-Offset": "0",
			"Content-Type":  "application/offset+octet-stream",
		})
		if patch.StatusCode != 204 {
			t.Fatalf("patch upload %s: %d", name, patch.StatusCode)
		}
		return patch.Header.Get("X-File-Id")
	}

	alice := login("alice")
	bob := login("bob")

	// Build sample FLAC (with embedded cover + UTF-8 tags), MP4, and PNG files.
	sampleDir := t.TempDir()
	pngPath := filepath.Join(sampleDir, "sample.png")
	img := image.NewRGBA(image.Rect(0, 0, 64, 48))
	img.Set(1, 1, color.RGBA{R: 20, G: 120, B: 240, A: 255})
	pf, err := os.Create(pngPath)
	if err != nil {
		t.Fatal(err)
	}
	if err := png.Encode(pf, img); err != nil {
		pf.Close()
		t.Fatal(err)
	}
	pf.Close()

	flacPath := filepath.Join(sampleDir, "song.flac")
	if out, err := exec.Command("ffmpeg", "-hide_banner", "-loglevel", "error",
		"-f", "lavfi", "-i", "sine=frequency=440:sample_rate=44100:duration=1",
		"-i", pngPath,
		"-map", "0:a", "-map", "1:v",
		"-c:a", "flac", "-c:v", "png", "-disposition:v:0", "attached_pic",
		"-metadata", "title=夜航星",
		"-metadata", "artist=不才",
		"-f", "flac", "-y", flacPath).CombinedOutput(); err != nil {
		t.Fatalf("make flac: %v %s", err, out)
	}

	mp4Path := filepath.Join(sampleDir, "clip.mp4")
	if out, err := exec.Command("ffmpeg", "-hide_banner", "-loglevel", "error",
		"-f", "lavfi", "-i", "testsrc=duration=1:size=160x90:rate=25",
		"-f", "lavfi", "-i", "anullsrc=channel_layout=stereo:sample_rate=48000",
		"-c:v", "libx264", "-pix_fmt", "yuv420p", "-c:a", "aac", "-t", "1",
		"-f", "mp4", "-y", mp4Path).CombinedOutput(); err != nil {
		t.Fatalf("make mp4: %v %s", err, out)
	}

	flacBytes, err := os.ReadFile(flacPath)
	if err != nil {
		t.Fatal(err)
	}
	mp4Bytes, err := os.ReadFile(mp4Path)
	if err != nil {
		t.Fatal(err)
	}
	pngBytes, err := os.ReadFile(pngPath)
	if err != nil {
		t.Fatal(err)
	}

	flacID := uploadBytes(alice, "夜航星.flac", flacBytes)
	mp4ID := uploadBytes(alice, "clip.mp4", mp4Bytes)
	pngID := uploadBytes(alice, "photo.png", pngBytes)
	txtID := uploadBytes(alice, "notes.txt", []byte("plain text file\n"))
	svgID := uploadBytes(alice, "icon.svg", []byte(`<svg xmlns="http://www.w3.org/2000/svg"><rect width="10" height="10"/></svg>`))

	// End-to-end check that detectContentType classified FLAC as audio/flac.
	metaResp := call("GET", "/api/v1/files/"+flacID, nil, alice, nil)
	if metaResp.StatusCode != 200 {
		t.Fatalf("get flac file: %d", metaResp.StatusCode)
	}
	var fileRecord struct {
		ContentType string `json:"content_type"`
	}
	if err := json.NewDecoder(metaResp.Body).Decode(&fileRecord); err != nil {
		t.Fatal(err)
	}
	if fileRecord.ContentType != "audio/flac" {
		t.Fatalf("flac content_type = %q, want audio/flac", fileRecord.ContentType)
	}

	// Unauthenticated requests are rejected with 401.
	if resp := call("GET", "/api/v1/files/"+flacID+"/media", nil, "", nil); resp.StatusCode != 401 {
		t.Fatalf("unauth private media = %d, want 401", resp.StatusCode)
	}
	if resp := call("GET", "/api/v1/public/"+flacID+"/media", nil, "", nil); resp.StatusCode != 401 {
		t.Fatalf("unauth public media = %d, want 401", resp.StatusCode)
	}

	// Another user cannot read alice's private file metadata or unpublished public metadata.
	if resp := call("GET", "/api/v1/files/"+flacID+"/media", nil, bob, nil); resp.StatusCode != 404 {
		t.Fatalf("other user private media = %d, want 404", resp.StatusCode)
	}
	if resp := call("GET", "/api/v1/public/"+flacID+"/media", nil, bob, nil); resp.StatusCode != 404 {
		t.Fatalf("unpublished public media = %d, want 404", resp.StatusCode)
	}

	// Owner reads FLAC metadata: 200 JSON + immutable Cache-Control.
	resp := call("GET", "/api/v1/files/"+flacID+"/media", nil, alice, nil)
	if resp.StatusCode != 200 {
		t.Fatalf("owner flac media = %d, want 200", resp.StatusCode)
	}
	if ct := resp.Header.Get("Content-Type"); ct != "application/json; charset=utf-8" {
		t.Fatalf("content-type = %q", ct)
	}
	if cc := resp.Header.Get("Cache-Control"); cc != "private, max-age=31536000, immutable" {
		t.Fatalf("cache-control = %q", cc)
	}
	rawFlac, err := io.ReadAll(resp.Body)
	if err != nil {
		t.Fatal(err)
	}
	var flacInfo media.Info
	if err := json.Unmarshal(rawFlac, &flacInfo); err != nil {
		t.Fatal(err)
	}
	if flacInfo.Kind != "audio" || flacInfo.Format != "FLAC" || flacInfo.Video != nil ||
		flacInfo.Audio == nil || flacInfo.Audio.SampleRate != 44100 ||
		flacInfo.Tags == nil || flacInfo.Tags.Title != "夜航星" || flacInfo.Tags.Artist != "不才" {
		t.Fatalf("unexpected flac media info: %+v", flacInfo)
	}

	// HEAD returns headers and matching Content-Length with empty body.
	headResp := call("HEAD", "/api/v1/files/"+flacID+"/media", nil, alice, nil)
	if headResp.StatusCode != 200 || headResp.Header.Get("Content-Length") != strconv.Itoa(len(rawFlac)) {
		t.Fatalf("head media: status=%d cl=%q want=%d", headResp.StatusCode, headResp.Header.Get("Content-Length"), len(rawFlac))
	}
	if headBody, _ := io.ReadAll(headResp.Body); len(headBody) != 0 {
		t.Fatalf("head returned %d bytes", len(headBody))
	}

	// Verify SQLite cache row exists.
	var cachedCount int
	if err := db.Reader().QueryRow("SELECT COUNT(*) FROM file_media WHERE file_id = ?", flacID).Scan(&cachedCount); err != nil || cachedCount != 1 {
		t.Fatalf("file_media cachedCount=%d err=%v", cachedCount, err)
	}

	// Turning off thumbnails preference suppresses /thumb (204) but NOT /media (200).
	if pref := jsonCall("PUT", "/api/v1/preferences", `{"thumbnails":false}`, alice); pref.StatusCode != 200 {
		t.Fatalf("disable thumbnails: %d", pref.StatusCode)
	}
	if thumbResp := call("GET", "/api/v1/files/"+flacID+"/thumb", nil, alice, nil); thumbResp.StatusCode != 204 {
		t.Fatalf("thumb with preference off = %d, want 204", thumbResp.StatusCode)
	}
	if mediaResp := call("GET", "/api/v1/files/"+flacID+"/media", nil, alice, nil); mediaResp.StatusCode != 200 {
		t.Fatalf("media with thumbnails off = %d, want 200", mediaResp.StatusCode)
	}

	// MP4 video and PNG image.
	mp4Resp := call("GET", "/api/v1/files/"+mp4ID+"/media", nil, alice, nil)
	if mp4Resp.StatusCode != 200 {
		t.Fatalf("mp4 media = %d", mp4Resp.StatusCode)
	}
	var mp4Info media.Info
	if err := json.NewDecoder(mp4Resp.Body).Decode(&mp4Info); err != nil {
		t.Fatal(err)
	}
	if mp4Info.Kind != "video" || mp4Info.Video == nil || mp4Info.Video.Width != 160 || mp4Info.Video.Height != 90 || mp4Info.Audio == nil {
		t.Fatalf("unexpected mp4 info: %+v", mp4Info)
	}

	pngResp := call("GET", "/api/v1/files/"+pngID+"/media", nil, alice, nil)
	if pngResp.StatusCode != 200 {
		t.Fatalf("png media = %d", pngResp.StatusCode)
	}
	var pngInfo media.Info
	if err := json.NewDecoder(pngResp.Body).Decode(&pngInfo); err != nil {
		t.Fatal(err)
	}
	if pngInfo.Kind != "image" || pngInfo.Video == nil || pngInfo.Video.Width != 64 || pngInfo.Video.Height != 48 {
		t.Fatalf("unexpected png info: %+v", pngInfo)
	}

	// Non-media and SVG return 204 No Content (never 404).
	if txtResp := call("GET", "/api/v1/files/"+txtID+"/media", nil, alice, nil); txtResp.StatusCode != 204 {
		t.Fatalf("txt media = %d, want 204", txtResp.StatusCode)
	}
	if svgResp := call("GET", "/api/v1/files/"+svgID+"/media", nil, alice, nil); svgResp.StatusCode != 204 {
		t.Fatalf("svg media = %d, want 204", svgResp.StatusCode)
	}

	// Publish FLAC and TXT to public area: another logged-in user (bob) can read /public/{id}/media.
	if pub := call("PUT", "/api/v1/files/"+flacID+"/public", nil, alice, nil); pub.StatusCode != 200 {
		t.Fatalf("publish flac: %d", pub.StatusCode)
	}
	if pub := call("PUT", "/api/v1/files/"+txtID+"/public", nil, alice, nil); pub.StatusCode != 200 {
		t.Fatalf("publish txt: %d", pub.StatusCode)
	}

	pubFlac := call("GET", "/api/v1/public/"+flacID+"/media", nil, bob, nil)
	if pubFlac.StatusCode != 200 {
		t.Fatalf("bob public flac media = %d, want 200", pubFlac.StatusCode)
	}
	pubRaw, err := io.ReadAll(pubFlac.Body)
	if err != nil {
		t.Fatal(err)
	}
	if string(pubRaw) != string(rawFlac) {
		t.Fatalf("public media mismatch:\ngot:  %s\nwant: %s", pubRaw, rawFlac)
	}
	if pubTxt := call("GET", "/api/v1/public/"+txtID+"/media", nil, bob, nil); pubTxt.StatusCode != 204 {
		t.Fatalf("bob public txt media = %d, want 204", pubTxt.StatusCode)
	}

	// Unpublishing immediately revokes /public/{id}/media.
	if unpub := call("DELETE", "/api/v1/files/"+flacID+"/public", nil, alice, nil); unpub.StatusCode != 204 {
		t.Fatalf("unpublish flac: %d", unpub.StatusCode)
	}
	if after := call("GET", "/api/v1/public/"+flacID+"/media", nil, bob, nil); after.StatusCode != 404 {
		t.Fatalf("unpublished public media = %d, want 404", after.StatusCode)
	}

	// Deleting the file cascades and removes the file_media cache row.
	if del := call("DELETE", "/api/v1/files/"+flacID, nil, alice, nil); del.StatusCode != 204 {
		t.Fatalf("delete flac: %d", del.StatusCode)
	}
	if err := db.Reader().QueryRow("SELECT COUNT(*) FROM file_media WHERE file_id = ?", flacID).Scan(&cachedCount); err != nil || cachedCount != 0 {
		t.Fatalf("file_media not cascaded on delete: count=%d err=%v", cachedCount, err)
	}
}
