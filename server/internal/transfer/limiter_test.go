//go:build linux

package transfer

import (
	"bytes"
	"context"
	"io"
	"sync"
	"testing"
	"time"
)

func TestRateLimiterThrottlesAndUpdatesLive(t *testing.T) {
	hub := New()
	ctx := context.Background()

	// 128 KiB at 256 KiB/s across 2 concurrent streams should take ~0.5s total.
	hub.SetLimits(7, 256*1024, 256*1024)
	payload := bytes.Repeat([]byte("A"), 64*1024)

	start := time.Now()
	var wg sync.WaitGroup
	for i := 0; i < 2; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			r := hub.LimitReader(ctx, 7, 256*1024, bytes.NewReader(payload))
			if _, err := io.Copy(io.Discard, r); err != nil {
				t.Errorf("copy: %v", err)
			}
		}()
	}
	wg.Wait()
	elapsed := time.Since(start)
	if elapsed < 350*time.Millisecond {
		t.Fatalf("throttled transfer finished too fast: %v", elapsed)
	}

	// Dynamic unthrottling immediately wakes a sleeping waiter.
	hub.SetLimits(8, 0, 1024) // 1 KiB/s
	done := make(chan error, 1)
	startWake := time.Now()
	go func() {
		done <- hub.Wait(ctx, 8, DirDownload, 16*1024) // would take 16s at 1 KiB/s
	}()
	time.Sleep(30 * time.Millisecond)
	hub.SetLimits(8, 0, 0) // lift limit live
	if err := <-done; err != nil {
		t.Fatalf("wait err: %v", err)
	}
	if d := time.Since(startWake); d > 500*time.Millisecond {
		t.Fatalf("live unthrottle took too long: %v", d)
	}
}
