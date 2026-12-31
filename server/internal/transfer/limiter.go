//go:build linux

package transfer

import (
	"context"
	"io"
	"sync"
	"time"
)

// Direction identifies upload vs download bandwidth buckets for one account.
type Direction uint8

const (
	DirUpload Direction = iota + 1
	DirDownload
)

const defaultPaceChunk = 32 * 1024

type limitKey struct {
	userID int64
	dir    Direction
}

type rateBucket struct {
	mu     sync.Mutex
	rate   int64   // bytes per second; <= 0 means unlimited
	tokens float64 // available bytes; negative means debt being paid off
	last   time.Time
	wake   chan struct{}
}

func (h *Hub) bucket(userID int64, dir Direction) *rateBucket {
	key := limitKey{userID: userID, dir: dir}
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.limits == nil {
		h.limits = make(map[limitKey]*rateBucket)
	}
	b := h.limits[key]
	if b == nil {
		b = &rateBucket{last: time.Now(), wake: make(chan struct{})}
		h.limits[key] = b
	}
	return b
}

// SetLimits updates both upload and download limits for userID immediately,
// waking any in-flight transfers waiting on a previous rate.
func (h *Hub) SetLimits(userID, uploadBPS, downloadBPS int64) {
	if h == nil || userID <= 0 {
		return
	}
	h.setDirectionLimit(userID, DirUpload, uploadBPS)
	h.setDirectionLimit(userID, DirDownload, downloadBPS)
}

// SyncLimit ensures the in-memory bucket reflects the DB rate when a transfer starts.
func (h *Hub) SyncLimit(userID int64, dir Direction, rateBPS int64) {
	if h == nil || userID <= 0 {
		return
	}
	h.setDirectionLimit(userID, dir, rateBPS)
}

func (h *Hub) setDirectionLimit(userID int64, dir Direction, rateBPS int64) {
	if rateBPS < 0 {
		rateBPS = 0
	}
	b := h.bucket(userID, dir)
	b.mu.Lock()
	if b.rate != rateBPS {
		b.rate = rateBPS
		if rateBPS == 0 {
			b.tokens = 0
		} else if b.tokens > 0 {
			burst := bucketBurst(rateBPS)
			if b.tokens > burst {
				b.tokens = burst
			}
		}
		b.last = time.Now()
		close(b.wake)
		b.wake = make(chan struct{})
	}
	b.mu.Unlock()
}

func bucketBurst(rate int64) float64 {
	burst := float64(rate) * 0.25
	if burst < 1024 {
		burst = 1024
	}
	if burst > 64*1024 {
		burst = 64 * 1024
	}
	return burst
}

// PaceChunk returns a suitable chunk size for the user's active rate limit.
func (h *Hub) PaceChunk(userID int64, dir Direction) int {
	if h == nil || userID <= 0 {
		return 0
	}
	b := h.bucket(userID, dir)
	b.mu.Lock()
	rate := b.rate
	b.mu.Unlock()
	if rate <= 0 {
		return 0
	}
	chunk := defaultPaceChunk
	if quarter := int(rate / 4); quarter < chunk {
		chunk = quarter
	}
	if chunk < 1024 {
		chunk = 1024
	}
	return chunk
}

// Wait blocks until userID is allowed to transfer n bytes in dir, sharing one
// aggregate token bucket across all concurrent transfers of that user.
func (h *Hub) Wait(ctx context.Context, userID int64, dir Direction, n int) error {
	if h == nil || userID <= 0 || n <= 0 {
		return nil
	}
	b := h.bucket(userID, dir)
	claimed := false
	for {
		b.mu.Lock()
		rate := b.rate
		if rate <= 0 {
			b.mu.Unlock()
			return nil
		}
		now := time.Now()
		if elapsed := now.Sub(b.last).Seconds(); elapsed > 0 {
			b.tokens += elapsed * float64(rate)
			if maxBurst := bucketBurst(rate); b.tokens > maxBurst {
				b.tokens = maxBurst
			}
			b.last = now
		}
		if !claimed && b.tokens >= 0 {
			b.tokens -= float64(n)
			claimed = true
		}
		if claimed && b.tokens >= 0 {
			b.mu.Unlock()
			return nil
		}
		deficit := -b.tokens
		waitSec := deficit / float64(rate)
		dur := time.Duration(waitSec * float64(time.Second))
		if dur < time.Millisecond {
			dur = time.Millisecond
		}
		wake := b.wake
		b.mu.Unlock()

		timer := time.NewTimer(dur)
		select {
		case <-ctx.Done():
			timer.Stop()
			return ctx.Err()
		case <-wake:
			timer.Stop()
		case <-timer.C:
		}
	}
}

// LimitReader wraps r with per-user upload pacing when a limit is configured
// or later applied mid-transfer.
func (h *Hub) LimitReader(ctx context.Context, userID, rateBPS int64, r io.Reader) io.Reader {
	if h == nil || userID <= 0 {
		return r
	}
	h.SyncLimit(userID, DirUpload, rateBPS)
	return &throttledReader{hub: h, ctx: ctx, userID: userID, r: r}
}

type throttledReader struct {
	hub    *Hub
	ctx    context.Context
	userID int64
	r      io.Reader
}

func (tr *throttledReader) Read(p []byte) (int, error) {
	if chunk := tr.hub.PaceChunk(tr.userID, DirUpload); chunk > 0 && len(p) > chunk {
		p = p[:chunk]
	}
	n, err := tr.r.Read(p)
	if n > 0 {
		if werr := tr.hub.Wait(tr.ctx, tr.userID, DirUpload, n); werr != nil {
			return n, werr
		}
	}
	return n, err
}
