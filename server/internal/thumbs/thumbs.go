//go:build linux

// Package thumbs renders one JPEG frame from a stored media file with the
// ffmpeg CLI. Rendering is on demand: the first viewer pays for it, later
// readers hit the disk cache. Failures are remembered for a while so a broken
// file cannot spawn an ffmpeg process on every page load.
package thumbs

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"strings"
	"sync"
	"syscall"
	"time"

	"transit/internal/storage"
)

const (
	// Width is the longest edge of the rendered JPEG.
	Width = 320
	// Timeout bounds one ffmpeg run, including seeking and decoding.
	Timeout = 25 * time.Second
	// MaxConcurrent caps ffmpeg processes across all requests.
	MaxConcurrent = 2
	// FailureTTL is how long a failed file stays failed in memory.
	FailureTTL = 30 * time.Minute
)

// ErrUnavailable means no frame could be rendered; callers fall back to an icon.
var ErrUnavailable = errors.New("thumbnail unavailable")

// Service renders and caches thumbnails for one storage root.
type Service struct {
	disk   *storage.Store
	sem    chan struct{}
	mu     sync.Mutex
	calls  map[string]*call
	failed map[string]time.Time
	now    func() time.Time
}

type call struct {
	done chan struct{}
	err  error
}

func New(disk *storage.Store) *Service {
	return &Service{
		disk:   disk,
		sem:    make(chan struct{}, MaxConcurrent),
		calls:  make(map[string]*call),
		failed: make(map[string]time.Time),
		now:    time.Now,
	}
}

// Thumb returns the path of the cached JPEG, rendering it first when needed.
// contentType decides whether ffmpeg seeks one second in (video) or takes the
// first frame (images and embedded audio covers).
func (s *Service) Thumb(ctx context.Context, id, contentType string) (string, error) {
	path, err := s.disk.ThumbPath(id)
	if err != nil {
		return "", err
	}
	if _, err := os.Stat(path); err == nil {
		return path, nil
	}

	s.mu.Lock()
	if _, err := os.Stat(path); err == nil {
		s.mu.Unlock()
		return path, nil
	}
	if at, ok := s.failed[id]; ok {
		if s.now().Sub(at) < FailureTTL {
			s.mu.Unlock()
			return "", ErrUnavailable
		}
		delete(s.failed, id)
	}
	if existing, ok := s.calls[id]; ok {
		s.mu.Unlock()
		select {
		case <-existing.done:
			if existing.err != nil {
				return "", existing.err
			}
			return path, nil
		case <-ctx.Done():
			return "", ctx.Err()
		}
	}
	current := &call{done: make(chan struct{})}
	s.calls[id] = current
	s.mu.Unlock()

	if err := s.render(ctx, id, contentType); err != nil {
		current.err = fmt.Errorf("%w: %v", ErrUnavailable, err)
		s.mu.Lock()
		delete(s.calls, id)
		// A client that navigated away must not blacklist the file for everyone.
		if !errors.Is(err, context.Canceled) && !errors.Is(err, context.DeadlineExceeded) {
			s.failed[id] = s.now()
		}
		s.mu.Unlock()
		close(current.done)
		return "", current.err
	}
	s.mu.Lock()
	delete(s.calls, id)
	s.mu.Unlock()
	close(current.done)
	return path, nil
}

func (s *Service) render(ctx context.Context, id, contentType string) error {
	input, err := s.disk.FilePath(id)
	if err != nil {
		return err
	}
	output, err := s.disk.EnsureThumbDir(id)
	if err != nil {
		return err
	}
	select {
	case s.sem <- struct{}{}:
		defer func() { <-s.sem }()
	case <-ctx.Done():
		return ctx.Err()
	}

	temp := output + ".part"
	defer os.Remove(temp)

	seek := strings.HasPrefix(contentType, "video/")
	err = run(ctx, input, temp, seek)
	if err == nil && !written(temp) {
		// ffmpeg exits 0 when the seek skipped past the last frame.
		err = errors.New("ffmpeg produced no frame")
	}
	if err != nil {
		if !seek {
			return err
		}
		// A clip shorter than one second has no frame at 00:01; retry at 00:00.
		if err := run(ctx, input, temp, false); err != nil {
			return err
		}
		if !written(temp) {
			return errors.New("ffmpeg produced no frame")
		}
	}
	return os.Rename(temp, output)
}

// written reports whether ffmpeg left a non-empty output behind.
func written(path string) bool {
	info, err := os.Stat(path)
	return err == nil && info.Size() > 0
}

func run(ctx context.Context, input, output string, seek bool) error {
	runCtx, cancel := context.WithTimeout(ctx, Timeout)
	defer cancel()

	args := []string{"-hide_banner", "-loglevel", "error", "-nostdin", "-threads", "1"}
	if seek {
		args = append(args, "-ss", "1")
	}
	args = append(args,
		"-protocol_whitelist", "file",
		"-i", input,
		"-map", "0:v:0",
		"-frames:v", "1",
		"-an", "-sn", "-dn",
		"-vf", fmt.Sprintf("scale=%d:-2:force_original_aspect_ratio=decrease", Width),
		"-q:v", "4",
		"-f", "image2",
		"-y", output,
	)

	command := exec.CommandContext(runCtx, "ffmpeg", args...)
	command.SysProcAttr = &syscall.SysProcAttr{Setpgid: true}
	var stderr bytes.Buffer
	command.Stderr = &stderr
	if err := command.Run(); err != nil {
		if runCtx.Err() != nil {
			return fmt.Errorf("ffmpeg timed out: %w", runCtx.Err())
		}
		message := strings.TrimSpace(stderr.String())
		if len(message) > 300 {
			message = message[:300]
		}
		return fmt.Errorf("ffmpeg: %w: %s", err, message)
	}
	return nil
}
