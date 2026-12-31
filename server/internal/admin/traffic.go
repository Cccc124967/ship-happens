//go:build linux

package admin

import (
	"context"
	"fmt"
	"sync"
	"time"
)

const (
	minTZOffsetMinutes = -720
	maxTZOffsetMinutes = 840
	trafficCacheMax    = 32
	trafficCacheTTL    = 30 * time.Second
)

type trafficCacheKey struct {
	days            int
	tzOffsetMinutes int
	end             int64
	retentionCutoff int64
}

type trafficCacheEntry struct {
	series   TrafficSeries
	cachedAt time.Time
}

type trafficCache struct {
	mu      sync.Mutex
	entries map[trafficCacheKey]trafficCacheEntry
}

func newTrafficCache() *trafficCache {
	return &trafficCache{entries: make(map[trafficCacheKey]trafficCacheEntry)}
}

func (c *trafficCache) get(key trafficCacheKey, now time.Time) (TrafficSeries, bool) {
	if c == nil {
		return TrafficSeries{}, false
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	entry, ok := c.entries[key]
	if !ok {
		return TrafficSeries{}, false
	}
	if now.Sub(entry.cachedAt) >= trafficCacheTTL || now.Before(entry.cachedAt) {
		delete(c.entries, key)
		return TrafficSeries{}, false
	}
	return cloneTrafficSeries(entry.series), true
}

func (c *trafficCache) put(key trafficCacheKey, series TrafficSeries, now time.Time) {
	if c == nil {
		return
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	if len(c.entries) >= trafficCacheMax {
		for k, v := range c.entries {
			if now.Sub(v.cachedAt) >= trafficCacheTTL {
				delete(c.entries, k)
			}
		}
		if len(c.entries) >= trafficCacheMax {
			c.entries = make(map[trafficCacheKey]trafficCacheEntry)
		}
	}
	c.entries[key] = trafficCacheEntry{
		series:   cloneTrafficSeries(series),
		cachedAt: now,
	}
}

func (c *trafficCache) clear() {
	if c == nil {
		return
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	clear(c.entries)
}

func cloneInt64Ptr(v *int64) *int64 {
	if v == nil {
		return nil
	}
	cp := *v
	return &cp
}

func cloneTrafficSeries(in TrafficSeries) TrafficSeries {
	out := in
	out.UploadBytes = cloneInt64Ptr(in.UploadBytes)
	out.DownloadBytes = cloneInt64Ptr(in.DownloadBytes)
	out.TotalBytes = cloneInt64Ptr(in.TotalBytes)
	out.Points = make([]TrafficPoint, len(in.Points))
	for i, p := range in.Points {
		out.Points[i] = TrafficPoint{
			Start:         p.Start,
			UploadBytes:   cloneInt64Ptr(p.UploadBytes),
			DownloadBytes: cloneInt64Ptr(p.DownloadBytes),
		}
	}
	return out
}

func floorDiv(a, b int64) int64 {
	q := a / b
	if a%b < 0 {
		q--
	}
	return q
}

func int64Ptr(v int64) *int64 { return &v }

// ClearTrafficCache drops cached traffic aggregations (useful in tests).
func (s *Server) ClearTrafficCache() {
	s.traffic.clear()
}

// Traffic aggregates completed upload and download bytes into fixed hour or
// local-day buckets across [start, end), where end is the current time floored
// to the nearest whole local hour for tzOffsetMinutes.
func (s *Server) Traffic(ctx context.Context, days, tzOffsetMinutes int) (TrafficSeries, error) {
	if days != 1 && days != 7 && days != 15 && days != 30 {
		return TrafficSeries{}, fmt.Errorf("%w: days must be 1, 7, 15, or 30", ErrInput)
	}
	if tzOffsetMinutes < minTZOffsetMinutes || tzOffsetMinutes > maxTZOffsetMinutes {
		return TrafficSeries{}, fmt.Errorf("%w: tz_offset_minutes must be between %d and %d", ErrInput, minTZOffsetMinutes, maxTZOffsetMinutes)
	}

	nowTime := s.now()
	nowUnix := nowTime.Unix()
	offsetSec := int64(tzOffsetMinutes) * 60
	localNow := nowUnix + offsetSec
	localHour := floorDiv(localNow, 3600) * 3600
	end := localHour - offsetSec

	var (
		bucket string
		step   int64
		count  int
		start  int64
	)
	if days == 1 {
		bucket = "hour"
		step = 3600
		count = 24
		start = end - 24*3600
	} else {
		bucket = "day"
		step = 86400
		count = days
		localDayStart := floorDiv(localHour, 86400) * 86400
		todayStart := localDayStart - offsetSec
		start = todayStart - int64(days-1)*86400
	}

	// If transfer retention is shorter than the requested window, buckets that
	// begin before retentionCutoff have incomplete/pruned history.
	var retentionCutoff int64
	hasRetentionGap := false
	if ret := s.cfg.Log.TransfersRetention.Duration; ret > 0 {
		cutoff := nowUnix - int64(ret/time.Second)
		if cutoff > start {
			retentionCutoff = cutoff
			hasRetentionGap = true
		}
	}

	cacheKey := trafficCacheKey{
		days:            days,
		tzOffsetMinutes: tzOffsetMinutes,
		end:             end,
		retentionCutoff: retentionCutoff,
	}
	if cached, ok := s.traffic.get(cacheKey, nowTime); ok {
		return cached, nil
	}

	upSums := make([]int64, count)
	downSums := make([]int64, count)

	if start < end {
		rows, err := s.db.Reader().QueryContext(ctx, `
			SELECT CAST((at - ?) / ? AS INTEGER) AS idx,
			       CASE WHEN kind = 'upload' THEN 'upload' ELSE 'download' END AS dir,
			       COALESCE(SUM(actual), 0)
			FROM transfers
			WHERE result = 'done'
			  AND kind IN ('upload', 'download', 'public', 'pickup', 'preview')
			  AND at >= ? AND at < ?
			GROUP BY idx, dir`,
			start, step, start, end)
		if err != nil {
			return TrafficSeries{}, err
		}
		defer rows.Close()

		for rows.Next() {
			var (
				idx int
				dir string
				sum int64
			)
			if err := rows.Scan(&idx, &dir, &sum); err != nil {
				return TrafficSeries{}, err
			}
			if idx < 0 || idx >= count || sum < 0 {
				continue
			}
			if dir == "upload" {
				upSums[idx] += sum
			} else {
				downSums[idx] += sum
			}
		}
		if err := rows.Err(); err != nil {
			return TrafficSeries{}, err
		}
	}

	points := make([]TrafficPoint, count)
	var (
		totalUp      int64
		totalDown    int64
		upComplete   = true
		downComplete = true
	)
	for i := 0; i < count; i++ {
		bStart := start + int64(i)*step
		point := TrafficPoint{Start: bStart}
		if hasRetentionGap && bStart < retentionCutoff {
			upComplete = false
			downComplete = false
		} else {
			u := upSums[i]
			d := downSums[i]
			point.UploadBytes = int64Ptr(u)
			point.DownloadBytes = int64Ptr(d)
			totalUp += u
			totalDown += d
		}
		points[i] = point
	}

	result := TrafficSeries{
		Days:            days,
		TZOffsetMinutes: tzOffsetMinutes,
		Bucket:          bucket,
		Start:           start,
		End:             end,
		Complete:        upComplete && downComplete,
		Points:          points,
	}
	if upComplete {
		result.UploadBytes = int64Ptr(totalUp)
	}
	if downComplete {
		result.DownloadBytes = int64Ptr(totalDown)
	}
	if upComplete && downComplete {
		result.TotalBytes = int64Ptr(totalUp + totalDown)
	}

	s.traffic.put(cacheKey, result, nowTime)
	return result, nil
}
