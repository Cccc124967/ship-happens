//go:build linux

package upload

import (
	"bytes"
	"context"
	"crypto/sha256"
	"database/sql"
	"errors"
	"io"
	"os"
	"testing"
	"time"

	"transit/internal/config"
	"transit/internal/guard"
	"transit/internal/storage"
	"transit/internal/store"
)

func setup(t *testing.T, quota int64) (config.Config, *store.Store, *storage.Store, *Service, int64) {
	t.Helper()
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
	ctx := context.Background()
	db, err := store.Open(ctx, t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { db.Close() })
	files, err := storage.New(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.Exec(`INSERT INTO users(username, username_key, pw_hash, quota_bytes, created_at)
			VALUES('alice', 'ALICE', 'hash', ?, 1)`, quota)
		return err
	}); err != nil {
		t.Fatal(err)
	}
	var ownerID int64
	if err := db.Reader().QueryRow("SELECT id FROM users WHERE username_key = 'ALICE'").Scan(&ownerID); err != nil {
		t.Fatal(err)
	}
	return cfg, db, files, New(cfg, db, files), ownerID
}

func usedBytes(t *testing.T, db *store.Store, ownerID int64) int64 {
	t.Helper()
	var used int64
	if err := db.Reader().QueryRow("SELECT used_bytes FROM users WHERE id = ?", ownerID).Scan(&used); err != nil {
		t.Fatal(err)
	}
	return used
}

func TestCreateWriteFinalize(t *testing.T) {
	ctx := context.Background()
	_, db, files, service, ownerID := setup(t, 1<<20)
	payload := bytes.Repeat([]byte("transit "), 128)

	created, err := service.Create(ctx, ownerID, CreateRequest{Name: "report.txt", Size: int64(len(payload))})
	if err != nil {
		t.Fatal(err)
	}
	if created.Received != 0 || created.Size != int64(len(payload)) {
		t.Fatalf("unexpected session: %+v", created)
	}
	if created.ExpiresAt == nil {
		t.Fatal("temporary upload has no expiry")
	}
	if used := usedBytes(t, db, ownerID); used != int64(len(payload)) {
		t.Fatalf("reserved %d bytes", used)
	}

	half := len(payload) / 2
	partial, err := service.Write(ctx, ownerID, created.ID, 0, bytes.NewReader(payload[:half]))
	if err != nil {
		t.Fatal(err)
	}
	if partial.Completed || partial.Received != int64(half) {
		t.Fatalf("partial write: %+v", partial)
	}

	done, err := service.Write(ctx, ownerID, created.ID, int64(half), bytes.NewReader(payload[half:]))
	if err != nil {
		t.Fatal(err)
	}
	if !done.Completed || done.FileID == "" {
		t.Fatalf("upload did not finalize: %+v", done)
	}
	if done.FileID != created.ID {
		t.Fatalf("file id %q does not reuse the upload id %q", done.FileID, created.ID)
	}
	if used := usedBytes(t, db, ownerID); used != int64(len(payload)) {
		t.Fatalf("usage after finalize %d", used)
	}

	var (
		size        int64
		digest      []byte
		contentType string
	)
	if err := db.Reader().QueryRow("SELECT size, sha256, content_type FROM files WHERE id = ?", done.FileID).
		Scan(&size, &digest, &contentType); err != nil {
		t.Fatal(err)
	}
	expected := sha256.Sum256(payload)
	if size != int64(len(payload)) || !bytes.Equal(digest, expected[:]) {
		t.Fatalf("stored size %d digest match %v", size, bytes.Equal(digest, expected[:]))
	}
	if contentType == "" {
		t.Fatal("content type was not detected")
	}
	var uploads int
	if err := db.Reader().QueryRow("SELECT COUNT(*) FROM uploads").Scan(&uploads); err != nil || uploads != 0 {
		t.Fatalf("upload rows left: %d %v", uploads, err)
	}
	info, err := files.Stat(done.FileID)
	if err != nil {
		t.Fatal(err)
	}
	if info.Size() != int64(len(payload)) {
		t.Fatalf("on-disk size %d", info.Size())
	}
	if _, err := service.Get(ctx, ownerID, created.ID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("finished upload is still readable: %v", err)
	}
}

func TestWriteRejectsWrongOffset(t *testing.T) {
	ctx := context.Background()
	_, _, _, service, ownerID := setup(t, 1<<20)
	created, err := service.Create(ctx, ownerID, CreateRequest{Name: "a.bin", Size: 100})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := service.Write(ctx, ownerID, created.ID, 10, bytes.NewReader([]byte("x"))); !errors.Is(err, ErrOffset) {
		t.Fatalf("wrong offset returned %v", err)
	}
	if _, err := service.Write(ctx, ownerID, "not-an-id", 0, bytes.NewReader([]byte("x"))); !errors.Is(err, ErrNotFound) {
		t.Fatalf("bad id returned %v", err)
	}
}

func TestQuotaAndLimit(t *testing.T) {
	ctx := context.Background()
	_, db, _, service, ownerID := setup(t, 1000)

	if _, err := service.Create(ctx, ownerID, CreateRequest{Name: "big.bin", Size: 2000}); !errors.Is(err, ErrQuota) {
		t.Fatalf("oversized reservation returned %v", err)
	}
	if used := usedBytes(t, db, ownerID); used != 0 {
		t.Fatalf("failed reservation left %d bytes used", used)
	}
	if _, err := service.Create(ctx, ownerID, CreateRequest{Name: "zero.bin", Size: 0}); !errors.Is(err, ErrInput) {
		t.Fatalf("zero size returned %v", err)
	}
	if _, err := service.Create(ctx, ownerID, CreateRequest{Name: "x", Size: 1 << 40}); !errors.Is(err, ErrTooLarge) {
		t.Fatalf("oversized file returned %v", err)
	}
}

func TestAbortReleasesReservation(t *testing.T) {
	ctx := context.Background()
	_, db, _, service, ownerID := setup(t, 1<<20)
	created, err := service.Create(ctx, ownerID, CreateRequest{Name: "cancel.bin", Size: 4096})
	if err != nil {
		t.Fatal(err)
	}
	if used := usedBytes(t, db, ownerID); used != 4096 {
		t.Fatalf("reserved %d", used)
	}
	if err := service.Abort(ctx, ownerID, created.ID); err != nil {
		t.Fatal(err)
	}
	if used := usedBytes(t, db, ownerID); used != 0 {
		t.Fatalf("reservation not released: %d", used)
	}
	if err := service.Abort(ctx, ownerID, created.ID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("second abort returned %v", err)
	}
}

func TestOffsetReconcilesWithDisk(t *testing.T) {
	ctx := context.Background()
	_, _, files, service, ownerID := setup(t, 1<<20)
	created, err := service.Create(ctx, ownerID, CreateRequest{Name: "partial.bin", Size: 100})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := service.Write(ctx, ownerID, created.ID, 0, bytes.NewReader(bytes.Repeat([]byte("y"), 50))); err != nil {
		t.Fatal(err)
	}
	path, err := files.UploadPath(created.ID)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.Truncate(path, 20); err != nil {
		t.Fatal(err)
	}
	current, err := service.Get(ctx, ownerID, created.ID)
	if err != nil {
		t.Fatal(err)
	}
	if current.Received != 20 {
		t.Fatalf("reconciled offset %d", current.Received)
	}
	info, err := files.StatUpload(created.ID)
	if err != nil {
		t.Fatal(err)
	}
	if info.Size() != 20 {
		t.Fatalf("disk not trimmed to committed offset: %d", info.Size())
	}

	// Trailing bytes written by a PATCH that never committed must not survive.
	if _, err := service.Write(ctx, ownerID, created.ID, 20, bytes.NewReader(bytes.Repeat([]byte("z"), 30))); err != nil {
		t.Fatal(err)
	}
	if err := os.Truncate(path, 80); err != nil {
		t.Fatal(err)
	}
	current, err = service.Get(ctx, ownerID, created.ID)
	if err != nil {
		t.Fatal(err)
	}
	if current.Received != 50 {
		t.Fatalf("kept committed offset %d", current.Received)
	}
	info, err = files.StatUpload(created.ID)
	if err != nil {
		t.Fatal(err)
	}
	if info.Size() != 50 {
		t.Fatalf("disk not trimmed to committed offset: %d", info.Size())
	}
}

func TestPersistentRetention(t *testing.T) {
	ctx := context.Background()
	_, _, _, service, ownerID := setup(t, 1<<20)
	created, err := service.Create(ctx, ownerID, CreateRequest{Name: "keep.bin", Size: 16, Retention: RetentionPersistent})
	if err != nil {
		t.Fatal(err)
	}
	if created.ExpiresAt != nil {
		t.Fatalf("persistent upload expires: %v", *created.ExpiresAt)
	}
	if _, err := service.Create(ctx, ownerID, CreateRequest{Name: "bad.bin", Size: 16,
		Retention: RetentionPersistent, ExpiresIn: "1h"}); !errors.Is(err, ErrInput) {
		t.Fatalf("persistent with expiry returned %v", err)
	}
	if _, err := service.Create(ctx, ownerID, CreateRequest{Name: "bad.bin", Size: 16,
		Retention: "forever"}); !errors.Is(err, ErrInput) {
		t.Fatalf("unknown retention returned %v", err)
	}
	if _, err := service.Create(ctx, ownerID, CreateRequest{Name: "long.bin", Size: 16,
		ExpiresIn: "8760h"}); !errors.Is(err, ErrInput) {
		t.Fatalf("retention above the maximum returned %v", err)
	}
	if _, err := service.Create(ctx, ownerID, CreateRequest{Name: "q.bin", Size: 16,
		ExpiresIn: "1h"}); err != nil {
		t.Fatal(err)
	}
}

// A HEAD must not treat bytes in an active PATCH as crash leftovers.
func TestHeadDuringPatchPreservesBytes(t *testing.T) {
	ctx := context.Background()
	_, _, disk, service, ownerID := setup(t, 1000)
	created, err := service.Create(ctx, ownerID, CreateRequest{Name: "concurrent.bin", Size: 120})
	if err != nil {
		t.Fatal(err)
	}
	reader, writer := io.Pipe()
	defer reader.Close()
	defer writer.Close()
	patchDone := make(chan error, 1)
	go func() {
		_, err := service.Write(ctx, ownerID, created.ID, 0, reader)
		patchDone <- err
	}()
	payload := bytes.Repeat([]byte("A"), 100)
	if _, err := writer.Write(payload[:50]); err != nil {
		t.Fatal(err)
	}
	// Wait until io.Copy has put the first bytes on disk.
	deadline := time.Now().Add(5 * time.Second)
	for {
		info, err := disk.StatUpload(created.ID)
		if err != nil {
			t.Fatal(err)
		}
		if info.Size() == 50 {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("PATCH did not write the first chunk")
		}
		time.Sleep(time.Millisecond)
	}
	headDone := make(chan error, 1)
	go func() { _, err := service.Get(ctx, ownerID, created.ID); headDone <- err }()
	select {
	case err := <-headDone:
		t.Fatalf("HEAD returned during an active PATCH: %v", err)
	case <-time.After(50 * time.Millisecond):
	}
	if _, err := writer.Write(payload[50:]); err != nil {
		t.Fatal(err)
	}
	writer.Close()
	if err := <-patchDone; err != nil {
		t.Fatal(err)
	}
	if err := <-headDone; err != nil {
		t.Fatal(err)
	}
	result, err := service.Write(ctx, ownerID, created.ID, 100, bytes.NewReader(bytes.Repeat([]byte("B"), 20)))
	if err != nil || !result.Completed {
		t.Fatalf("finalize: %+v %v", result, err)
	}
	path, _ := disk.FilePath(result.FileID)
	actual, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(actual, append(payload, bytes.Repeat([]byte("B"), 20)...)) {
		t.Fatal("successful upload contains corrupted bytes")
	}
}

func TestPatchReconcilesCrashTailWithoutHead(t *testing.T) {
	ctx := context.Background()
	_, _, disk, service, ownerID := setup(t, 1000)
	created, err := service.Create(ctx, ownerID, CreateRequest{Name: "retry.bin", Size: 100})
	if err != nil {
		t.Fatal(err)
	}
	path, _ := disk.UploadPath(created.ID)
	if err := os.WriteFile(path, bytes.Repeat([]byte("stale"), 40), 0600); err != nil {
		t.Fatal(err)
	}
	expected := bytes.Repeat([]byte("R"), 100)
	result, err := service.Write(ctx, ownerID, created.ID, 0, bytes.NewReader(expected))
	if err != nil || !result.Completed {
		t.Fatalf("retry: %+v %v", result, err)
	}
	path, _ = disk.FilePath(result.FileID)
	actual, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(actual, expected) {
		t.Fatalf("retry left %d bytes", len(actual))
	}
}

func TestMissingPartHeadReleasesQuota(t *testing.T) {
	ctx := context.Background()
	_, db, disk, service, ownerID := setup(t, 1000)
	created, err := service.Create(ctx, ownerID, CreateRequest{Name: "missing.bin", Size: 100})
	if err != nil {
		t.Fatal(err)
	}
	if err := disk.RemoveUpload(created.ID); err != nil {
		t.Fatal(err)
	}
	if _, err := service.Get(ctx, ownerID, created.ID); !errors.Is(err, ErrNotFound) {
		t.Fatal(err)
	}
	if used := usedBytes(t, db, ownerID); used != 0 {
		t.Fatalf("used = %d", used)
	}
}

func TestFinalizeFailureReleasesReservationOnce(t *testing.T) {
	ctx := context.Background()
	_, db, _, service, ownerID := setup(t, 1000)
	created, err := service.Create(ctx, ownerID, CreateRequest{Name: "failed.bin", Size: 100})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := service.Create(ctx, ownerID, CreateRequest{Name: "other.bin", Size: 100}); err != nil {
		t.Fatal(err)
	}
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.Exec(`CREATE TRIGGER reject_file BEFORE INSERT ON files BEGIN SELECT RAISE(ABORT, 'test failure'); END`)
		return err
	}); err != nil {
		t.Fatal(err)
	}
	if _, err := service.Write(ctx, ownerID, created.ID, 0, bytes.NewReader(make([]byte, 100))); err == nil {
		t.Fatal("expected injected finalize failure")
	}
	if used := usedBytes(t, db, ownerID); used != 100 {
		t.Fatalf("remaining reservation = %d", used)
	}
	if _, err := service.Get(ctx, ownerID, created.ID); !errors.Is(err, ErrNotFound) {
		t.Fatal(err)
	}
	if used := usedBytes(t, db, ownerID); used != 100 {
		t.Fatalf("reservation released twice: %d", used)
	}
}

func TestConcurrentCreateEnforcesAccountLimit(t *testing.T) {
	ctx := context.Background()
	cfg, db, disk, service, owner := setup(t, 1000)
	outcomes := make(chan error, 6)
	for i := 0; i < 6; i++ {
		go func() { _, err := service.Create(ctx, owner, CreateRequest{Name: "part", Size: 10}); outcomes <- err }()
	}
	accepted := 0
	for i := 0; i < 6; i++ {
		err := <-outcomes
		if err == nil {
			accepted++
			continue
		}
		var decision *guard.Decision
		if !errors.As(err, &decision) || decision.Code != "upload_concurrency" {
			t.Fatal(err)
		}
	}
	if accepted != cfg.Transfer.UploadConcurrency {
		t.Fatalf("accepted=%d", accepted)
	}
	if usedBytes(t, db, owner) != int64(accepted*10) {
		t.Fatal("rejected upload leaked quota")
	}
	restarted := New(cfg, db, disk)
	if _, err := restarted.Create(ctx, owner, CreateRequest{Name: "part", Size: 10}); err == nil {
		t.Fatal("restart lost limit")
	}
	var id string
	if err := db.Reader().QueryRow("SELECT id FROM uploads LIMIT 1").Scan(&id); err != nil {
		t.Fatal(err)
	}
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.Exec("UPDATE uploads SET last_active=? WHERE id=?", time.Now().Add(-25*time.Hour).Unix(), id)
		return err
	}); err != nil {
		t.Fatal(err)
	}
	if _, err := restarted.Create(ctx, owner, CreateRequest{Name: "new", Size: 10}); err != nil {
		t.Fatal(err)
	}
	if _, err := restarted.Write(ctx, owner, id, 0, bytes.NewBufferString("a")); !errors.Is(err, ErrNotFound) {
		t.Fatalf("expired upload resumed beyond limit: %v", err)
	}
}

func TestDetectContentType(t *testing.T) {
	opus := make([]byte, 48)
	copy(opus, []byte("OggS"))
	copy(opus[28:], []byte("OpusHead"))

	for _, tc := range []struct {
		name string
		head []byte
		want string
	}{
		{"flac", []byte("fLaC\x00\x00\x00\x22"), "audio/flac"},
		{"mp4", []byte("\x00\x00\x00\x18ftypisom\x00\x00\x02\x00"), "video/mp4"},
		{"m4a", []byte("\x00\x00\x00\x18ftypM4A \x00\x00\x00\x00"), "audio/mp4"},
		{"m4b", []byte("\x00\x00\x00\x18ftypM4B \x00\x00\x00\x00"), "audio/mp4"},
		{"mov", []byte("\x00\x00\x00\x14ftypqt  \x20\x05\x03\x00"), "video/quicktime"},
		{"webm", []byte("\x1A\x45\xDF\xA3\x9F\x42\x86\x81\x01\x42\x82\x84webm"), "video/webm"},
		{"ebml_default_webm", []byte("\x1A\x45\xDF\xA3\x00\x00\x00\x00"), "video/webm"},
		{"mkv", []byte("\x1A\x45\xDF\xA3\x9F\x42\x86\x81\x01\x42\x82\x88matroska"), "video/x-matroska"},
		{"opus", opus, "audio/opus"},
		{"heic", []byte("\x00\x00\x00\x18ftypheic\x00\x00\x00\x00"), "image/heic"},
		{"avif", []byte("\x00\x00\x00\x18ftypavif\x00\x00\x00\x00"), "image/avif"},
		{"7z", []byte("7z\xBC\xAF\x27\x1C\x00\x04"), "application/x-7z-compressed"},
		{"rar", []byte("Rar!\x1A\x07\x01\x00"), "application/vnd.rar"},
		{"zstd", []byte("\x28\xB5\x2F\xFD\x00\x00"), "application/zstd"},
		{"avi", []byte("RIFF\x00\x00\x00\x00AVI "), "video/x-msvideo"},
		{"aiff", []byte("FORM\x00\x00\x00\x00AIFF"), "audio/aiff"},
		{"flv", []byte("FLV\x01\x05\x00\x00\x00"), "video/x-flv"},
	} {
		if got := detectContentType(tc.head); got != tc.want {
			t.Fatalf("%s: detectContentType = %q, want %q", tc.name, got, tc.want)
		}
	}
}

func TestDetectExecutableMagicHeaders(t *testing.T) {
	// Valid Windows PE: MZ + e_lfanew=0x80 -> PE\0\0
	pe := make([]byte, 0x90)
	pe[0], pe[1] = 'M', 'Z'
	pe[0x3C] = 0x80
	copy(pe[0x80:], []byte{'P', 'E', 0, 0})

	// Valid Windows PE with large e_lfanew beyond 4 KiB (0x2000) verified via ReaderAt
	bigPE := make([]byte, 0x2010)
	bigPE[0], bigPE[1] = 'M', 'Z'
	bigPE[0x3D] = 0x20 // LE32 0x00002000
	copy(bigPE[0x2000:], []byte{'P', 'E', 0, 0})

	// Plain text starting with "MZ" must NOT false-positive as PE
	mzText := []byte("MZ summary report\nnot an executable at all\n")

	// Windows .lnk (Shell Link)
	lnk := append([]byte{
		0x4C, 0x00, 0x00, 0x00,
		0x01, 0x14, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
		0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46,
	}, make([]byte, 16)...)

	// Linux ELF
	elf := []byte{0x7F, 'E', 'L', 'F', 2, 1, 1, 0}

	// macOS Mach-O (64-bit LE, 32-bit BE, Universal Fat with 2 archs)
	macho64 := []byte{0xCF, 0xFA, 0xED, 0xFE, 0x0C, 0x00, 0x00, 0x01}
	macho32 := []byte{0xFE, 0xED, 0xFA, 0xCE, 0x00, 0x00, 0x00, 0x07}
	machoFat := []byte{0xCA, 0xFE, 0xBA, 0xBE, 0x00, 0x00, 0x00, 0x02}

	// Java .class (CAFEBABE + minor=0, major=61) must NOT match Mach-O
	javaClass := []byte{0xCA, 0xFE, 0xBA, 0xBE, 0x00, 0x00, 0x00, 0x3D}

	// RPM, DEB, Shebang
	rpm := []byte{0xED, 0xAB, 0xEE, 0xDB, 0x03, 0x00}
	deb := []byte("!<arch>\ndebian-binary   1700000000  0     0     100644  4         `\n2.0\n")
	shebang := []byte("#!/usr/bin/env bash\necho hi\n")

	for _, tc := range []struct {
		name string
		data []byte
		want string
	}{
		{"pe", pe, "application/vnd.microsoft.portable-executable"},
		{"mz_text", mzText, "text/plain; charset=utf-8"},
		{"lnk", lnk, "application/x-ms-shortcut"},
		{"elf", elf, "application/x-elf"},
		{"macho64", macho64, "application/x-mach-binary"},
		{"macho32", macho32, "application/x-mach-binary"},
		{"macho_fat", machoFat, "application/x-mach-binary"},
		{"java_class", javaClass, "application/octet-stream"},
		{"rpm", rpm, "application/x-rpm"},
		{"deb", deb, "application/vnd.debian.binary-package"},
		{"shebang", shebang, "text/x-shellscript"},
	} {
		if got := detectContentType(tc.data); got != tc.want {
			t.Fatalf("%s: detectContentType = %q, want %q", tc.name, got, tc.want)
		}
	}
	if got := detectContentTypeReader(bigPE[:4096], bytes.NewReader(bigPE)); got != "application/vnd.microsoft.portable-executable" {
		t.Fatalf("bigPE via ReaderAt = %q", got)
	}
}
