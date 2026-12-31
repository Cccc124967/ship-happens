//go:build linux

package storage

import (
	"bytes"
	"errors"
	"os"
	"path/filepath"
	"testing"
)

func TestNewPreparesLayout(t *testing.T) {
	root := t.TempDir()
	store, err := New(root)
	if err != nil {
		t.Fatal(err)
	}
	if store.Root() == "" {
		t.Fatal("empty root")
	}
	for _, name := range []string{"files", "uploads", "quarantine"} {
		info, err := os.Stat(filepath.Join(root, name))
		if err != nil {
			t.Fatalf("%s: %v", name, err)
		}
		if mode := info.Mode().Perm(); mode != 0700 {
			t.Fatalf("%s mode %o", name, mode)
		}
	}
	if _, err := New(""); err == nil {
		t.Fatal("empty root must be rejected")
	}
}

func TestIdentifiers(t *testing.T) {
	seen := make(map[string]bool)
	for index := 0; index < 200; index++ {
		id, err := NewID()
		if err != nil {
			t.Fatal(err)
		}
		if !ValidID(id) {
			t.Fatalf("generated invalid id %q", id)
		}
		if seen[id] {
			t.Fatalf("duplicate id %q", id)
		}
		seen[id] = true
	}
	for _, bad := range []string{
		"", "abc", "../../etc/passwd", "/etc/passwd",
		"0123456789abcdef0123456789abcde",   // 31 characters
		"0123456789abcdef0123456789abcdefg", // non-hex
		"0123456789abcdef0123456789ABCDEF",  // uppercase
	} {
		if ValidID(bad) {
			t.Fatalf("%q accepted as an id", bad)
		}
	}
	store, err := New(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.FilePath("../escape"); !errors.Is(err, ErrInvalidID) {
		t.Fatalf("path traversal returned %v", err)
	}
}

func TestFinalizeRoundTripAndRemove(t *testing.T) {
	store, err := New(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	uploadID, _ := NewID()
	fileID, _ := NewID()

	handle, err := store.CreateUpload(uploadID)
	if err != nil {
		t.Fatal(err)
	}
	payload := bytes.Repeat([]byte("transit"), 1024)
	if _, err := handle.Write(payload); err != nil {
		t.Fatal(err)
	}
	if err := handle.Sync(); err != nil {
		t.Fatal(err)
	}
	if err := handle.Close(); err != nil {
		t.Fatal(err)
	}
	if info, err := store.StatUpload(uploadID); err != nil || info.Size() != int64(len(payload)) {
		t.Fatalf("part size: %v %v", info, err)
	}

	if err := store.FinalizeUpload(uploadID, fileID); err != nil {
		t.Fatal(err)
	}
	info, err := store.Stat(fileID)
	if err != nil {
		t.Fatal(err)
	}
	if info.Size() != int64(len(payload)) {
		t.Fatalf("size %d", info.Size())
	}
	if mode := info.Mode().Perm(); mode != 0600 {
		t.Fatalf("file mode %o", mode)
	}
	if _, err := store.StatUpload(uploadID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("part file survived finalize: %v", err)
	}
	if err := store.FinalizeUpload(uploadID, fileID); !errors.Is(err, ErrExists) {
		t.Fatalf("second finalize returned %v", err)
	}

	file, err := store.Open(fileID)
	if err != nil {
		t.Fatal(err)
	}
	read, err := os.ReadFile(filepath.Join(store.Root(), "files", fileID[:2], fileID[2:4], fileID))
	file.Close()
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(read, payload) {
		t.Fatal("payload changed on disk")
	}

	if err := store.Remove(fileID); err != nil {
		t.Fatal(err)
	}
	if err := store.Remove(fileID); err != nil {
		t.Fatalf("remove is not idempotent: %v", err)
	}
	if _, err := store.Stat(fileID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("file survived remove: %v", err)
	}
	if _, err := store.Open(fileID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("open after remove: %v", err)
	}
}

func TestQuarantine(t *testing.T) {
	root := t.TempDir()
	store, err := New(root)
	if err != nil {
		t.Fatal(err)
	}
	fileID, _ := NewID()
	if err := store.FinalizeUpload(writePart(t, store), fileID); err != nil {
		t.Fatal(err)
	}
	if err := store.Quarantine(fileID); err != nil {
		t.Fatal(err)
	}
	if _, err := store.Stat(fileID); !errors.Is(err, ErrNotFound) {
		t.Fatalf("file still served: %v", err)
	}
	entries, err := os.ReadDir(filepath.Join(root, "quarantine"))
	if err != nil {
		t.Fatal(err)
	}
	if len(entries) != 1 {
		t.Fatalf("quarantine holds %d entries", len(entries))
	}
	if err := store.Quarantine(fileID); err != nil {
		t.Fatalf("quarantine is not idempotent: %v", err)
	}
}

func TestFreeSpace(t *testing.T) {
	store, err := New(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	free, err := store.FreeSpace()
	if err != nil {
		t.Fatal(err)
	}
	if free == 0 {
		t.Fatal("no free space reported")
	}
}

// writePart creates a small part file and returns its identifier.
func writePart(t *testing.T, store *Store) string {
	t.Helper()
	uploadID, err := NewID()
	if err != nil {
		t.Fatal(err)
	}
	handle, err := store.CreateUpload(uploadID)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := handle.Write([]byte("payload")); err != nil {
		t.Fatal(err)
	}
	if err := handle.Sync(); err != nil {
		t.Fatal(err)
	}
	if err := handle.Close(); err != nil {
		t.Fatal(err)
	}
	return uploadID
}
