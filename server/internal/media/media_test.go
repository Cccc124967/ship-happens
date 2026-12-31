//go:build linux

package media

import (
	"context"
	"database/sql"
	"encoding/json"
	"errors"
	"image"
	"image/color"
	"image/png"
	"os"
	"os/exec"
	"path/filepath"
	"testing"

	"transit/internal/storage"
	"transit/internal/store"
)

func setupMedia(t *testing.T) (*Service, *store.Store, *storage.Store, string) {
	t.Helper()
	if _, err := exec.LookPath("ffprobe"); err != nil {
		t.Skip("ffprobe is not installed")
	}
	if _, err := exec.LookPath("ffmpeg"); err != nil {
		t.Skip("ffmpeg is not installed")
	}
	dir := t.TempDir()
	db, err := store.Open(context.Background(), dir)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { db.Close() })
	disk, err := storage.New(dir)
	if err != nil {
		t.Fatal(err)
	}
	id, err := storage.NewID()
	if err != nil {
		t.Fatal(err)
	}
	// Insert a dummy owner + file row so file_media FK passes.
	if err := db.Write(context.Background(), func(tx *sql.Tx) error {
		if _, err := tx.Exec(`INSERT INTO users(id,username,username_key,pw_hash,quota_bytes,created_at) VALUES(1,'alice','ALICE','hash',1000,1)`); err != nil {
			return err
		}
		_, err := tx.Exec(`INSERT INTO files(id,owner_id,name,size,sha256,content_type,created_at,updated_at) VALUES(?,1,'sample',1,zeroblob(32),'application/octet-stream',1,1)`, id)
		return err
	}); err != nil {
		t.Fatal(err)
	}
	path, err := disk.FilePath(id)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Dir(path), 0700); err != nil {
		t.Fatal(err)
	}
	return New(db, disk), db, disk, id
}

func TestProbeableRules(t *testing.T) {
	for _, tc := range []struct {
		name, mime string
		want       bool
	}{
		{"song.flac", "application/octet-stream", true},
		{"clip.mov", "application/octet-stream", true},
		{"photo.jpg", "image/jpeg", true},
		{"vector.svg", "image/svg+xml", false},
		{"vector.svg", "text/xml", false},
		{"doc.pdf", "application/pdf", false},
		{"notes.txt", "text/plain", false},
		{"app.exe", "application/octet-stream", false},
	} {
		if got := Probeable(tc.name, tc.mime); got != tc.want {
			t.Fatalf("Probeable(%q, %q) = %v, want %v", tc.name, tc.mime, got, tc.want)
		}
	}
}

func TestProbeAudioWithTagsAndEmbeddedCover(t *testing.T) {
	svc, _, disk, id := setupMedia(t)
	path, _ := disk.FilePath(id)

	cover := filepath.Join(t.TempDir(), "cover.png")
	img := image.NewRGBA(image.Rect(0, 0, 64, 64))
	img.Set(0, 0, color.RGBA{R: 120, G: 200, B: 80, A: 255})
	f, err := os.Create(cover)
	if err != nil {
		t.Fatal(err)
	}
	if err := png.Encode(f, img); err != nil {
		f.Close()
		t.Fatal(err)
	}
	f.Close()

	cmd := exec.Command("ffmpeg", "-hide_banner", "-loglevel", "error",
		"-f", "lavfi", "-i", "sine=frequency=440:sample_rate=44100:duration=2",
		"-i", cover,
		"-map", "0:a", "-map", "1:v",
		"-c:a", "flac", "-c:v", "png", "-disposition:v:0", "attached_pic",
		"-metadata", "title=夜航星",
		"-metadata", "artist=不才",
		"-metadata", "album=三体",
		"-metadata", "date=2026",
		"-metadata", "track=3/12",
		"-f", "flac", "-y", path)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("make flac: %v %s", err, out)
	}

	raw, err := svc.Probe(context.Background(), id, "夜航星.flac", "application/octet-stream")
	if err != nil {
		t.Fatal(err)
	}
	var info Info
	if err := json.Unmarshal(raw, &info); err != nil {
		t.Fatal(err)
	}
	if info.Kind != "audio" || info.Format != "FLAC" || info.Video != nil {
		t.Fatalf("unexpected kind/format/video: %+v", info)
	}
	if info.Audio == nil || info.Audio.Codec != "FLAC" || info.Audio.SampleRate != 44100 || info.Audio.Tracks != 1 {
		t.Fatalf("unexpected audio: %+v", info.Audio)
	}
	if info.Tags == nil || info.Tags.Title != "夜航星" || info.Tags.Artist != "不才" ||
		info.Tags.Album != "三体" || info.Tags.Year != 2026 || info.Tags.Track != 3 || info.Tags.TrackTotal != 12 {
		t.Fatalf("unexpected tags: %+v", info.Tags)
	}

	// Verify SQLite cache hits even after the source file is removed from disk.
	if err := os.Remove(path); err != nil {
		t.Fatal(err)
	}
	cached, err := svc.Probe(context.Background(), id, "夜航星.flac", "application/octet-stream")
	if err != nil || string(cached) != string(raw) {
		t.Fatalf("cache miss: err=%v got=%s", err, cached)
	}
}

func TestProbeVideoRotationAudioTracksAndSubtitles(t *testing.T) {
	svc, _, disk, id := setupMedia(t)
	path, _ := disk.FilePath(id)

	srt := filepath.Join(t.TempDir(), "sub.srt")
	if err := os.WriteFile(srt, []byte("1\n00:00:00,000 --> 00:00:01,500\nHello\n"), 0600); err != nil {
		t.Fatal(err)
	}

	rawMP4 := filepath.Join(t.TempDir(), "raw.mp4")
	cmd := exec.Command("ffmpeg", "-hide_banner", "-loglevel", "error",
		"-f", "lavfi", "-i", "testsrc=duration=2:size=320x180:rate=24",
		"-f", "lavfi", "-i", "anullsrc=channel_layout=stereo:sample_rate=48000",
		"-i", srt,
		"-map", "0:v", "-map", "1:a", "-map", "1:a", "-map", "2:s",
		"-c:v", "libx264", "-pix_fmt", "yuv420p",
		"-c:a", "aac", "-c:s", "mov_text", "-t", "2",
		"-f", "mp4", "-y", rawMP4)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("make video: %v %s", err, out)
	}
	// Apply a real ISO Display Matrix (-90 deg CCW = 90 deg CW, matching phone vertical videos).
	rot := exec.Command("ffmpeg", "-hide_banner", "-loglevel", "error",
		"-display_rotation:v:0", "-90", "-i", rawMP4,
		"-map", "0", "-c", "copy", "-f", "mp4", "-y", path)
	if out, err := rot.CombinedOutput(); err != nil {
		t.Fatalf("rotate video: %v %s", err, out)
	}

	raw, err := svc.Probe(context.Background(), id, "clip.mp4", "video/mp4")
	if err != nil {
		t.Fatal(err)
	}
	var info Info
	if err := json.Unmarshal(raw, &info); err != nil {
		t.Fatal(err)
	}
	if info.Kind != "video" || info.Format != "MP4" {
		t.Fatalf("unexpected kind/format: %+v", info)
	}
	if info.Video == nil || info.Video.Width != 180 || info.Video.Height != 320 || info.Video.Rotation != 90 {
		t.Fatalf("expected rotated 180x320, got %+v", info.Video)
	}
	if info.Video.Codec != "H.264 (AVC)" || info.Video.FPS < 23 || info.Video.FPS > 25 {
		t.Fatalf("unexpected video codec/fps: %+v", info.Video)
	}
	if info.Audio == nil || info.Audio.Codec != "AAC" || info.Audio.Tracks != 2 || info.Audio.SampleRate != 48000 {
		t.Fatalf("unexpected audio: %+v", info.Audio)
	}
	if info.Subtitles != 1 {
		t.Fatalf("expected 1 subtitle track, got %d", info.Subtitles)
	}
}

func TestProbeImageAndBrokenFile(t *testing.T) {
	svc, _, disk, id := setupMedia(t)
	path, _ := disk.FilePath(id)

	img := image.NewRGBA(image.Rect(0, 0, 640, 360))
	f, err := os.Create(path)
	if err != nil {
		t.Fatal(err)
	}
	if err := png.Encode(f, img); err != nil {
		f.Close()
		t.Fatal(err)
	}
	f.Close()

	raw, err := svc.Probe(context.Background(), id, "photo.png", "image/png")
	if err != nil {
		t.Fatal(err)
	}
	var info Info
	if err := json.Unmarshal(raw, &info); err != nil {
		t.Fatal(err)
	}
	if info.Kind != "image" || info.Format != "PNG" || info.Duration != 0 {
		t.Fatalf("unexpected image info: %+v", info)
	}
	if info.Video == nil || info.Video.Width != 640 || info.Video.Height != 360 {
		t.Fatalf("unexpected image dimensions: %+v", info.Video)
	}

	// Broken file -> ErrUnavailable and cached as failed.
	badID, _ := storage.NewID()
	badPath, _ := disk.FilePath(badID)
	_ = os.MkdirAll(filepath.Dir(badPath), 0700)
	_ = os.WriteFile(badPath, []byte("not media"), 0600)
	if _, err := svc.Probe(context.Background(), badID, "broken.mp4", "video/mp4"); !errors.Is(err, ErrUnavailable) {
		t.Fatalf("expected ErrUnavailable, got %v", err)
	}
	if _, err := svc.Probe(context.Background(), badID, "broken.mp4", "video/mp4"); !errors.Is(err, ErrUnavailable) {
		t.Fatalf("expected cached ErrUnavailable, got %v", err)
	}
}

func TestStreamFPS(t *testing.T) {
	// VFR iPhone recording: r_frame_rate=600/1, avg_frame_rate=60000/1001.
	if got := streamFPS(&probeStream{RFrameRate: "600/1", AvgFrameRate: "60000/1001"}); got != 59.94 {
		t.Fatalf("vfr fps = %v, want 59.94", got)
	}
	// Missing avg_frame_rate falls back to r_frame_rate.
	if got := streamFPS(&probeStream{RFrameRate: "24/1", AvgFrameRate: "0/0"}); got != 24 {
		t.Fatalf("fallback fps = %v, want 24", got)
	}
	// High-speed 300fps still accepted when no <=240 value exists.
	if got := streamFPS(&probeStream{RFrameRate: "300/1", AvgFrameRate: "300/1"}); got != 300 {
		t.Fatalf("high-speed fps = %v, want 300", got)
	}
}
