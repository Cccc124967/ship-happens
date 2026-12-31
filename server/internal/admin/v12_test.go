//go:build linux

package admin

import (
	"context"
	"database/sql"
	"errors"
	"os"
	"path/filepath"
	"testing"
	"time"

	"transit/internal/auth"
	"transit/internal/config"
	"transit/internal/maintenance"
	"transit/internal/storage"
	"transit/internal/store"
)

func newTestAdminServer(t *testing.T, mutCfg func(*config.Config)) (*Server, *store.Store, *time.Time) {
	t.Helper()
	ctx := context.Background()
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
	if mutCfg != nil {
		mutCfg(&cfg)
	}
	dir := t.TempDir()
	db, err := store.Open(ctx, dir)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { db.Close() })
	disk, err := storage.New(dir)
	if err != nil {
		t.Fatal(err)
	}
	accounts, err := auth.New(db, cfg)
	if err != nil {
		t.Fatal(err)
	}
	hk := maintenance.New(cfg, db, disk)
	srv := New(cfg, db, accounts, hk).WithRuntime(disk, nil, nil, nil)
	clock := time.Date(2026, 12, 30, 16, 37, 0, 0, time.UTC) // 2026-12-31 00:37 UTC+8
	srv.now = func() time.Time { return clock }
	return srv, db, &clock
}

func TestTrafficSeriesWindowsBoundariesAndGaps(t *testing.T) {
	ctx := context.Background()
	srv, db, clock := newTestAdminServer(t, nil)

	// Insert transfers relative to 2026-12-31 00:37 UTC+8:
	// end   = 2026-12-31 00:00 UTC+8 = 1798646400
	// start = 2026-12-25 00:00 UTC+8 = 1798128000
	const (
		start7 = int64(1798128000)
		end7   = int64(1798646400)
	)
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		rows := []struct {
			at     int64
			kind   string
			actual int64
			result string
		}{
			{start7 - 1, "upload", 99999, "done"},          // before window -> excluded
			{start7, "upload", 1048576, "done"},            // day 0 upload
			{start7 + 3600, "download", 1048576, "done"},   // day 0 download
			{start7 + 7200, "public", 524288, "done"},      // day 0 download
			{start7 + 7300, "preview", 524288, "done"},     // day 0 download
			{start7 + 8000, "upload", 88888, "aborted"},    // failed -> excluded
			{start7 + 8100, "download", 77777, "rejected"}, // failed -> excluded
			{start7 + 2*86400 + 10, "upload", 3145728, "done"},
			{start7 + 2*86400 + 20, "pickup", 1048576, "done"},
			{end7 - 30, "upload", 1000, "done"},    // last completed hour -> included in day 5 & 24h last bucket
			{end7, "upload", 55555, "done"},        // exactly at end -> excluded (goes to next period)
			{end7 + 60, "download", 66666, "done"}, // after end -> excluded
		}
		for _, r := range rows {
			if _, err := tx.ExecContext(ctx,
				"INSERT INTO transfers(at,user_id,ip,ip_key,kind,actual,duration_ms,result) VALUES(?,1,'127.0.0.1','127.0.0.1',?,?,1,?)",
				r.at, r.kind, r.actual, r.result); err != nil {
				return err
			}
		}
		return nil
	}); err != nil {
		t.Fatal(err)
	}

	// 1. Validate 7-day UTC+8 at 00:37 (matches spec example timestamps & today 0/0 point).
	s7, err := srv.Traffic(ctx, 7, 480)
	if err != nil {
		t.Fatal(err)
	}
	if s7.Days != 7 || s7.TZOffsetMinutes != 480 || s7.Bucket != "day" || !s7.Complete {
		t.Fatalf("unexpected header: %+v", s7)
	}
	if s7.Start != start7 || s7.End != end7 || len(s7.Points) != 7 {
		t.Fatalf("start=%d end=%d len=%d, want %d %d 7", s7.Start, s7.End, len(s7.Points), start7, end7)
	}
	// Verify continuous ascending points and today point at end7 with 0/0.
	for i, p := range s7.Points {
		if want := start7 + int64(i)*86400; p.Start != want {
			t.Fatalf("point[%d].start=%d want %d", i, p.Start, want)
		}
		if p.UploadBytes == nil || p.DownloadBytes == nil {
			t.Fatalf("point[%d] unexpected nil", i)
		}
	}
	if *s7.Points[0].UploadBytes != 1048576 || *s7.Points[0].DownloadBytes != 2097152 {
		t.Fatalf("day 0 = up %d down %d", *s7.Points[0].UploadBytes, *s7.Points[0].DownloadBytes)
	}
	if *s7.Points[6].UploadBytes != 0 || *s7.Points[6].DownloadBytes != 0 {
		t.Fatalf("today (00:37) point must be 0/0, got %d/%d", *s7.Points[6].UploadBytes, *s7.Points[6].DownloadBytes)
	}
	wantUp := int64(1048576 + 3145728 + 1000)
	wantDown := int64(2097152 + 1048576)
	if *s7.UploadBytes != wantUp || *s7.DownloadBytes != wantDown || *s7.TotalBytes != wantUp+wantDown {
		t.Fatalf("totals up=%d down=%d total=%d", *s7.UploadBytes, *s7.DownloadBytes, *s7.TotalBytes)
	}

	// 2. 1-day (24 hours), 15-day, and 30-day ranges.
	for _, tc := range []struct {
		days   int
		bucket string
		points int
	}{
		{1, "hour", 24},
		{15, "day", 15},
		{30, "day", 30},
	} {
		res, err := srv.Traffic(ctx, tc.days, 480)
		if err != nil {
			t.Fatalf("days=%d: %v", tc.days, err)
		}
		if res.Bucket != tc.bucket || len(res.Points) != tc.points {
			t.Fatalf("days=%d bucket=%q len=%d", tc.days, res.Bucket, len(res.Points))
		}
	}

	// 3. Advance past 01:00 UTC+8 -> record at exact old end (end7) enters today's point!
	*clock = time.Date(2026, 12, 30, 17, 5, 0, 0, time.UTC) // 2026-12-31 01:05 UTC+8
	s7After, err := srv.Traffic(ctx, 7, 480)
	if err != nil {
		t.Fatal(err)
	}
	if s7After.End != end7+3600 {
		t.Fatalf("after 01:05 end=%d want %d", s7After.End, end7+3600)
	}
	if *s7After.Points[6].UploadBytes != 55555 || *s7After.Points[6].DownloadBytes != 66666 {
		t.Fatalf("today after 01:05 = %d/%d, want 55555/66666", *s7After.Points[6].UploadBytes, *s7After.Points[6].DownloadBytes)
	}

	// 4. Non-whole-hour timezone offset (+330 = UTC+5:30) and cross-month boundary (Mar 1 -> Feb).
	*clock = time.Date(2026, 2, 28, 19, 15, 0, 0, time.UTC) // 2026-03-01 00:45 UTC+5:30
	sCross, err := srv.Traffic(ctx, 7, 330)
	if err != nil {
		t.Fatal(err)
	}
	wantEndCross := time.Date(2026, 2, 28, 18, 30, 0, 0, time.UTC).Unix() // 2026-03-01 00:00 UTC+5:30
	if sCross.End != wantEndCross || sCross.Start != wantEndCross-6*86400 {
		t.Fatalf("cross-month UTC+5:30 start=%d end=%d, want %d %d", sCross.Start, sCross.End, wantEndCross-6*86400, wantEndCross)
	}

	// 5. Invalid inputs rejected.
	if _, err := srv.Traffic(ctx, 5, 480); !errors.Is(err, ErrInput) {
		t.Fatalf("invalid days err = %v", err)
	}
	if _, err := srv.Traffic(ctx, 7, 900); !errors.Is(err, ErrInput) {
		t.Fatalf("invalid tz > 840 err = %v", err)
	}
	if _, err := srv.Traffic(ctx, 7, -721); !errors.Is(err, ErrInput) {
		t.Fatalf("invalid tz < -720 err = %v", err)
	}

	// 6. Retention gap -> affected buckets null, top-level totals null, complete=false.
	srvGap, _, _ := newTestAdminServer(t, func(c *config.Config) {
		c.Log.TransfersRetention = config.Duration{Duration: 3 * 24 * time.Hour}
	})
	gapRes, err := srvGap.Traffic(ctx, 7, 480)
	if err != nil {
		t.Fatal(err)
	}
	if gapRes.Complete || gapRes.UploadBytes != nil || gapRes.DownloadBytes != nil || gapRes.TotalBytes != nil {
		t.Fatalf("expected incomplete gap series, got %+v", gapRes)
	}
	if gapRes.Points[0].UploadBytes != nil || gapRes.Points[0].DownloadBytes != nil {
		t.Fatalf("oldest pruned bucket should be null, got %+v", gapRes.Points[0])
	}
	if gapRes.Points[6].UploadBytes == nil || gapRes.Points[6].DownloadBytes == nil {
		t.Fatalf("newest non-pruned bucket should be non-null, got %+v", gapRes.Points[6])
	}
}

func TestSystemMonitorCPUFormulaCacheAndTempProbes(t *testing.T) {
	now := time.Unix(1798648620, 0)
	cpuSec := 10.0
	rss := int64(134217728)
	temp := 47.24
	tempOK := true
	samples := 0

	mon := newSystemMonitor(time.Second, systemProbes{
		now: func() time.Time { return now },
		cpuSec: func() (float64, bool) {
			samples++
			return cpuSec, true
		},
		numCPU:   func() int { return 8 },
		rssBytes: func() (int64, bool) { return rss, true },
		tempC:    func() (float64, bool) { return temp, tempOK },
	})

	// First sample: no CPU baseline -> cpu_percent must be nil.
	s1 := mon.Snapshot()
	if s1.CPUPercent != nil {
		t.Fatalf("first sample cpu_percent = %v, want nil", *s1.CPUPercent)
	}
	if s1.RSSBytes == nil || *s1.RSSBytes != rss || s1.TemperatureC == nil || *s1.TemperatureC != 47.2 {
		t.Fatalf("unexpected first sample: %+v", s1)
	}
	if s1.UptimeSeconds == nil || *s1.UptimeSeconds != 0 || s1.SampledAt != now.Unix() {
		t.Fatalf("unexpected uptime/sampled_at: %+v", s1)
	}

	// Cache hit within 1 second keeps original sampled_at without re-sampling.
	now = now.Add(400 * time.Millisecond)
	sCached := mon.Snapshot()
	if samples != 1 || sCached.SampledAt != s1.SampledAt {
		t.Fatalf("expected cache hit: samples=%d sampled_at=%d", samples, sCached.SampledAt)
	}

	// Advance 1.0s from first sample with +1.0 CPU sec on 8 visible logical cores -> 12.5%.
	now = time.Unix(1798648621, 0)
	cpuSec = 11.0
	tempOK = false // Simulate missing sensor -> temperature_c nil while others still populated.
	s2 := mon.Snapshot()
	if s2.CPUPercent == nil || *s2.CPUPercent != 12.5 {
		t.Fatalf("cpu_percent = %v, want 12.5", s2.CPUPercent)
	}
	if s2.TemperatureC != nil {
		t.Fatalf("missing sensor temperature_c = %v, want nil", *s2.TemperatureC)
	}
	if s2.UptimeSeconds == nil || *s2.UptimeSeconds != 1 {
		t.Fatalf("uptime = %v, want 1", s2.UptimeSeconds)
	}

	// Test synthetic hwmon directory: ignores nvme/iwlwifi and picks max CPU core temp.
	hw := t.TempDir()
	mustWrite := func(rel, content string) {
		full := filepath.Join(hw, rel)
		if err := os.MkdirAll(filepath.Dir(full), 0700); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(full, []byte(content), 0600); err != nil {
			t.Fatal(err)
		}
	}
	mustWrite("hwmon0/name", "nvme\n")
	mustWrite("hwmon0/temp1_input", "79000\n")
	mustWrite("hwmon1/name", "coretemp\n")
	mustWrite("hwmon1/temp1_input", "42000\n")
	mustWrite("hwmon1/temp2_input", "48500\n")
	mustWrite("hwmon2/name", "iwlwifi_1\n")
	mustWrite("hwmon2/temp1_input", "91000\n")
	gotTemp, ok := readMaxHwmonTempC(hw)
	if !ok || gotTemp != 48.5 {
		t.Fatalf("readMaxHwmonTempC = %v, %v; want 48.5, true", gotTemp, ok)
	}
}
