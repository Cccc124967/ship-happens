//go:build linux

// Package storage owns the on-disk layout for uploaded files. Paths are never
// derived from a user-supplied name: every file is addressed by a random
// 128-bit identifier rendered as 32 lowercase hex characters.
package storage

import (
	"crypto/rand"
	"encoding/hex"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"time"

	"golang.org/x/sys/unix"
)

// IDLength is the number of hex characters in a storage identifier.
const IDLength = 32

var (
	ErrInvalidID = errors.New("invalid storage identifier")
	ErrNotFound  = errors.New("file not found")
	ErrExists    = errors.New("file already exists")
)

// Store is a rooted view of the data directory.
type Store struct {
	root string
	now  func() time.Time
}

// New prepares the data layout below root: files/, uploads/ and quarantine/.
func New(root string) (*Store, error) {
	if root == "" {
		return nil, errors.New("storage root is empty")
	}
	absolute, err := filepath.Abs(root)
	if err != nil {
		return nil, err
	}
	store := &Store{root: absolute, now: time.Now}
	for _, name := range []string{"", "files", "uploads", "quarantine", "thumbs"} {
		if err := store.ensureDirectory(filepath.Join(absolute, name)); err != nil {
			return nil, err
		}
	}
	return store, nil
}

// Root reports the absolute data directory.
func (s *Store) Root() string { return s.root }

func (s *Store) ensureDirectory(path string) error {
	if err := os.MkdirAll(path, 0700); err != nil {
		return err
	}
	// MkdirAll does not tighten a pre-existing directory.
	return os.Chmod(path, 0700)
}

// NewID returns a fresh random identifier.
func NewID() (string, error) {
	buffer := make([]byte, IDLength/2)
	if _, err := rand.Read(buffer); err != nil {
		return "", err
	}
	return hex.EncodeToString(buffer), nil
}

// ValidID reports whether id is exactly 32 lowercase hex characters. Anything
// else is rejected before it can reach a path.
func ValidID(id string) bool {
	if len(id) != IDLength {
		return false
	}
	for index := 0; index < len(id); index++ {
		character := id[index]
		if (character < '0' || character > '9') && (character < 'a' || character > 'f') {
			return false
		}
	}
	return true
}

// FilePath resolves the final location of a stored file.
func (s *Store) FilePath(id string) (string, error) {
	if !ValidID(id) {
		return "", ErrInvalidID
	}
	return filepath.Join(s.root, "files", id[:2], id[2:4], id), nil
}

// ThumbPath resolves the cached JPEG thumbnail of a stored file.
func (s *Store) ThumbPath(id string) (string, error) {
	if !ValidID(id) {
		return "", ErrInvalidID
	}
	return filepath.Join(s.root, "thumbs", id[:2], id[2:4], id+".jpg"), nil
}

// EnsureThumbDir creates the thumbnail directory of a file and returns the
// path the cache should be written to.
func (s *Store) EnsureThumbDir(id string) (string, error) {
	path, err := s.ThumbPath(id)
	if err != nil {
		return "", err
	}
	if err := s.ensureDirectory(filepath.Dir(path)); err != nil {
		return "", err
	}
	return path, nil
}

// RemoveThumb deletes the cached thumbnail; a missing one is not an error.
func (s *Store) RemoveThumb(id string) error {
	path, err := s.ThumbPath(id)
	if err != nil {
		return err
	}
	if err := os.Remove(path); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	return nil
}

// UploadPath resolves the location of an in-progress upload.
func (s *Store) UploadPath(uploadID string) (string, error) {
	if !ValidID(uploadID) {
		return "", ErrInvalidID
	}
	return filepath.Join(s.root, "uploads", uploadID+".part"), nil
}

// CreateUpload creates a new empty part file. It fails if one already exists.
func (s *Store) CreateUpload(uploadID string) (*os.File, error) {
	path, err := s.UploadPath(uploadID)
	if err != nil {
		return nil, err
	}
	return os.OpenFile(path, os.O_CREATE|os.O_EXCL|os.O_WRONLY, 0600)
}

// OpenUpload opens a part file for reading or resuming.
func (s *Store) OpenUpload(uploadID string) (*os.File, error) {
	path, err := s.UploadPath(uploadID)
	if err != nil {
		return nil, err
	}
	file, err := os.OpenFile(path, os.O_RDWR, 0600)
	if errors.Is(err, os.ErrNotExist) {
		return nil, ErrNotFound
	}
	return file, err
}

// StatUpload reports the current size of a part file.
func (s *Store) StatUpload(uploadID string) (os.FileInfo, error) {
	path, err := s.UploadPath(uploadID)
	if err != nil {
		return nil, err
	}
	info, err := os.Stat(path)
	if errors.Is(err, os.ErrNotExist) {
		return nil, ErrNotFound
	}
	return info, err
}

// FinalizeUpload atomically moves a finished part file into its permanent
// location and makes both directory entries durable. The caller must have
// flushed and closed the part file first.
func (s *Store) FinalizeUpload(uploadID, fileID string) error {
	source, err := s.UploadPath(uploadID)
	if err != nil {
		return err
	}
	target, err := s.FilePath(fileID)
	if err != nil {
		return err
	}
	directory, err := s.ensureFileDir(fileID)
	if err != nil {
		return err
	}
	if _, err := os.Lstat(target); err == nil {
		return ErrExists
	}
	if err := os.Rename(source, target); err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return ErrNotFound
		}
		return err
	}
	if err := syncDirectory(directory); err != nil {
		return err
	}
	return syncDirectory(filepath.Join(s.root, "uploads"))
}

// Open opens a finalized file for reading.
func (s *Store) Open(id string) (*os.File, error) {
	path, err := s.FilePath(id)
	if err != nil {
		return nil, err
	}
	file, err := os.Open(path)
	if errors.Is(err, os.ErrNotExist) {
		return nil, ErrNotFound
	}
	return file, err
}

// Stat reports the on-disk state of a finalized file.
func (s *Store) Stat(id string) (os.FileInfo, error) {
	path, err := s.FilePath(id)
	if err != nil {
		return nil, err
	}
	info, err := os.Stat(path)
	if errors.Is(err, os.ErrNotExist) {
		return nil, ErrNotFound
	}
	return info, err
}

// Remove deletes a finalized file. It is idempotent so the deletion queue can
// retry after a crash.
func (s *Store) Remove(id string) error {
	path, err := s.FilePath(id)
	if err != nil {
		return err
	}
	if err := os.Remove(path); err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return nil
		}
		return err
	}
	return syncDirectory(filepath.Dir(path))
}

// RemoveUpload deletes an abandoned part file. It is idempotent.
func (s *Store) RemoveUpload(uploadID string) error {
	path, err := s.UploadPath(uploadID)
	if err != nil {
		return err
	}
	if err := os.Remove(path); err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return nil
		}
		return err
	}
	return syncDirectory(filepath.Join(s.root, "uploads"))
}

// Quarantine moves a file out of the served tree so fsck can delete it after a
// retention period. It is idempotent.
func (s *Store) Quarantine(id string) error {
	source, err := s.FilePath(id)
	if err != nil {
		return err
	}
	target := filepath.Join(s.root, "quarantine", fmt.Sprintf("%s.%d", id, s.now().Unix()))
	if err := os.Rename(source, target); err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return nil
		}
		return err
	}
	if err := syncDirectory(filepath.Join(s.root, "quarantine")); err != nil {
		return err
	}
	return syncDirectory(filepath.Dir(source))
}

// FreeSpace reports bytes available to this process. It uses f_bavail so the
// reserve ext4 keeps for root is not counted as usable.
func (s *Store) FreeSpace() (uint64, error) {
	_, free, err := s.Space()
	return free, err
}

// Space reports total and usable free bytes on the storage filesystem.
func (s *Store) Space() (uint64, uint64, error) {
	var stats unix.Statfs_t
	if err := unix.Statfs(s.root, &stats); err != nil {
		return 0, 0, err
	}
	bsize := uint64(stats.Bsize)
	return stats.Blocks * bsize, stats.Bavail * bsize, nil
}

func (s *Store) ensureFileDir(id string) (string, error) {
	directory := filepath.Join(s.root, "files", id[:2], id[2:4])
	if err := s.ensureDirectory(directory); err != nil {
		return "", err
	}
	return directory, nil
}

// syncDirectory flushes a directory entry so a rename or unlink survives power
// loss. Files must be fsynced by their writer before this is called.
func syncDirectory(path string) error {
	handle, err := os.Open(path)
	if err != nil {
		return err
	}
	defer handle.Close()
	return handle.Sync()
}
