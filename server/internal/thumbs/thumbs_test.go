//go:build linux

package thumbs

import (
	"bytes"
	"context"
	"errors"
	"image"
	"image/color"
	"image/jpeg"
	"image/png"
	"os"
	"os/exec"
	"path/filepath"
	"testing"

	"transit/internal/storage"
)

func setup(t *testing.T) (*Service, *storage.Store, string) {
	t.Helper()
	if _, err := exec.LookPath("ffmpeg"); err != nil {
		t.Skip("ffmpeg is not installed")
	}
	disk, err := storage.New(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	id, err := storage.NewID()
	if err != nil {
		t.Fatal(err)
	}
	return New(disk), disk, id
}

func target(t *testing.T, disk *storage.Store, id string) string {
	t.Helper()
	path, err := disk.FilePath(id)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Dir(path), 0700); err != nil {
		t.Fatal(err)
	}
	return path
}

func decodeJPEG(t *testing.T, path string) image.Image {
	t.Helper()
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	decoded, err := jpeg.Decode(bytes.NewReader(data))
	if err != nil {
		t.Fatalf("thumbnail is not a JPEG: %v", err)
	}
	return decoded
}

func TestImageThumbnailIsScaledAndCached(t *testing.T) {
	service, disk, id := setup(t)
	source := image.NewRGBA(image.Rect(0, 0, 640, 360))
	for x := 0; x < 640; x++ {
		for y := 0; y < 360; y++ {
			source.Set(x, y, color.RGBA{R: uint8(x), G: uint8(y), B: 90, A: 255})
		}
	}
	path := target(t, disk, id)
	file, err := os.Create(path)
	if err != nil {
		t.Fatal(err)
	}
	if err := png.Encode(file, source); err != nil {
		file.Close()
		t.Fatal(err)
	}
	file.Close()

	first, err := service.Thumb(context.Background(), id, "image/png")
	if err != nil {
		t.Fatal(err)
	}
	if bounds := decodeJPEG(t, first).Bounds(); bounds.Dx() != Width || bounds.Dy() != 180 {
		t.Fatalf("unexpected size %v", bounds)
	}
	info, err := os.Stat(first)
	if err != nil {
		t.Fatal(err)
	}
	second, err := service.Thumb(context.Background(), id, "image/png")
	if err != nil {
		t.Fatal(err)
	}
	again, err := os.Stat(second)
	if err != nil {
		t.Fatal(err)
	}
	if first != second || !again.ModTime().Equal(info.ModTime()) {
		t.Fatalf("cache miss: %q vs %q", first, second)
	}
}

func TestVideoThumbnailUsesOneFrame(t *testing.T) {
	service, disk, id := setup(t)
	path := target(t, disk, id)
	command := exec.Command("ffmpeg", "-hide_banner", "-loglevel", "error",
		"-f", "lavfi", "-i", "testsrc=duration=1:size=160x90:rate=10",
		"-pix_fmt", "yuv420p", "-f", "mp4", "-y", path)
	if output, err := command.CombinedOutput(); err != nil {
		t.Fatalf("make test video: %v %s", err, output)
	}
	thumb, err := service.Thumb(context.Background(), id, "video/mp4")
	if err != nil {
		t.Fatal(err)
	}
	if bounds := decodeJPEG(t, thumb).Bounds(); bounds.Dx() != Width {
		t.Fatalf("unexpected size %v", bounds)
	}
}

func TestBrokenFileIsUnavailableAndRemembered(t *testing.T) {
	service, disk, id := setup(t)
	if err := os.WriteFile(target(t, disk, id), []byte("not a video"), 0600); err != nil {
		t.Fatal(err)
	}
	_, err := service.Thumb(context.Background(), id, "video/mp4")
	if !errors.Is(err, ErrUnavailable) {
		t.Fatalf("expected ErrUnavailable, got %v", err)
	}
	if _, err := service.Thumb(context.Background(), id, "video/mp4"); !errors.Is(err, ErrUnavailable) {
		t.Fatalf("expected the failure to be cached, got %v", err)
	}
}

func TestRemoveThumbIsIdempotent(t *testing.T) {
	disk, err := storage.New(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	id, err := storage.NewID()
	if err != nil {
		t.Fatal(err)
	}
	if err := disk.RemoveThumb(id); err != nil {
		t.Fatalf("missing thumbnail must not fail: %v", err)
	}
	path, err := disk.EnsureThumbDir(id)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte("x"), 0600); err != nil {
		t.Fatal(err)
	}
	if err := disk.RemoveThumb(id); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(path); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("thumbnail survived: %v", err)
	}
}
