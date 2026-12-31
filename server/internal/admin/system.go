//go:build linux

package admin

import (
	"context"
	"math"
	"os"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"time"

	"golang.org/x/sys/unix"
)

const defaultMetricsInterval = time.Second

type systemProbes struct {
	now      func() time.Time
	cpuSec   func() (float64, bool)
	numCPU   func() int
	rssBytes func() (int64, bool)
	tempC    func() (float64, bool)
}

func defaultSystemProbes() systemProbes {
	return systemProbes{
		now:      time.Now,
		cpuSec:   readProcessCPUSeconds,
		numCPU:   runtime.NumCPU,
		rssBytes: readProcessRSSBytes,
		tempC:    readMaxCPUTemperatureC,
	}
}

// SystemMonitor periodically captures lightweight process vitals and serves
// cached snapshots without blocking HTTP requests.
type SystemMonitor struct {
	interval  time.Duration
	probes    systemProbes
	startedAt time.Time

	mu         sync.RWMutex
	hasSample  bool
	hasPrevCPU bool
	prevCPUSec float64
	prevSample time.Time
	cached     SystemMetrics
}

func newSystemMonitor(interval time.Duration, probes systemProbes) *SystemMonitor {
	if interval <= 0 {
		interval = defaultMetricsInterval
	}
	if probes.now == nil {
		probes.now = time.Now
	}
	if probes.cpuSec == nil {
		probes.cpuSec = readProcessCPUSeconds
	}
	if probes.numCPU == nil {
		probes.numCPU = runtime.NumCPU
	}
	if probes.rssBytes == nil {
		probes.rssBytes = readProcessRSSBytes
	}
	if probes.tempC == nil {
		probes.tempC = readMaxCPUTemperatureC
	}
	return &SystemMonitor{
		interval:  interval,
		probes:    probes,
		startedAt: probes.now(),
	}
}

// Run collects a baseline sample immediately and refreshes once per interval
// until ctx is cancelled.
func (m *SystemMonitor) Run(ctx context.Context) {
	m.sampleNow()
	ticker := time.NewTicker(m.interval)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
			m.sampleNow()
		}
	}
}

// Snapshot returns the cached metrics snapshot, or takes a fresh non-blocking
// sample when no snapshot exists yet or the cached snapshot has aged past interval.
func (m *SystemMonitor) Snapshot() SystemMetrics {
	now := m.probes.now()
	m.mu.RLock()
	if m.hasSample && now.Sub(m.prevSample) < m.interval && !now.Before(m.prevSample) {
		snap := cloneSystemMetrics(m.cached)
		m.mu.RUnlock()
		return snap
	}
	m.mu.RUnlock()
	return m.sampleNow()
}

func (m *SystemMonitor) sampleNow() SystemMetrics {
	now := m.probes.now()
	cpuNow, cpuOK := m.probes.cpuSec()
	cores := m.probes.numCPU()
	rss, rssOK := m.probes.rssBytes()
	temp, tempOK := m.probes.tempC()

	m.mu.Lock()
	defer m.mu.Unlock()

	if m.hasSample && now.Sub(m.prevSample) < m.interval && !now.Before(m.prevSample) {
		return cloneSystemMetrics(m.cached)
	}

	var snap SystemMetrics
	snap.SampledAt = now.Unix()

	uptime := int64(now.Sub(m.startedAt) / time.Second)
	if uptime < 0 {
		uptime = 0
	}
	snap.UptimeSeconds = &uptime

	if rssOK && rss >= 0 {
		r := rss
		snap.RSSBytes = &r
	}
	if tempOK && !math.IsNaN(temp) && !math.IsInf(temp, 0) {
		t := math.Round(temp*10) / 10
		snap.TemperatureC = &t
	}

	if cpuOK {
		if m.hasPrevCPU && cores > 0 {
			dt := now.Sub(m.prevSample).Seconds()
			if dt > 0 {
				delta := cpuNow - m.prevCPUSec
				if delta < 0 {
					delta = 0
				}
				pct := (delta / (dt * float64(cores))) * 100.0
				if pct < 0 {
					pct = 0
				}
				if pct > 100 {
					pct = 100
				}
				pct = math.Round(pct*10) / 10
				snap.CPUPercent = &pct
			}
		}
		m.prevCPUSec = cpuNow
		m.hasPrevCPU = true
	} else {
		m.hasPrevCPU = false
	}

	m.prevSample = now
	m.hasSample = true
	m.cached = snap
	return cloneSystemMetrics(snap)
}

func cloneSystemMetrics(in SystemMetrics) SystemMetrics {
	out := SystemMetrics{SampledAt: in.SampledAt}
	if in.CPUPercent != nil {
		v := *in.CPUPercent
		out.CPUPercent = &v
	}
	if in.RSSBytes != nil {
		v := *in.RSSBytes
		out.RSSBytes = &v
	}
	if in.TemperatureC != nil {
		v := *in.TemperatureC
		out.TemperatureC = &v
	}
	if in.UptimeSeconds != nil {
		v := *in.UptimeSeconds
		out.UptimeSeconds = &v
	}
	return out
}

func readProcessCPUSeconds() (float64, bool) {
	var ru unix.Rusage
	if err := unix.Getrusage(unix.RUSAGE_SELF, &ru); err != nil {
		return 0, false
	}
	sec := float64(ru.Utime.Sec+ru.Stime.Sec) + float64(ru.Utime.Usec+ru.Stime.Usec)/1e6
	return sec, true
}

func readProcessRSSBytes() (int64, bool) {
	data, err := os.ReadFile("/proc/self/statm")
	if err != nil {
		return 0, false
	}
	fields := strings.Fields(string(data))
	if len(fields) < 2 {
		return 0, false
	}
	pages, err := strconv.ParseInt(fields[1], 10, 64)
	if err != nil || pages < 0 {
		return 0, false
	}
	return pages * int64(os.Getpagesize()), true
}

var cpuHwmonDrivers = map[string]bool{
	"coretemp":         true,
	"k10temp":          true,
	"zenpower":         true,
	"zenergy":          true,
	"cpu_thermal":      true,
	"soc_thermal":      true,
	"armada_thermal":   true,
	"rockchip_thermal": true,
	"mtk_thermal":      true,
}

var cpuThermalTypes = map[string]bool{
	"x86_pkg_temp": true,
	"cpu-thermal":  true,
	"cpu_thermal":  true,
	"soc-thermal":  true,
	"soc_thermal":  true,
	"tcpu":         true,
}

func readMaxCPUTemperatureC() (float64, bool) {
	if temp, ok := readMaxHwmonTempC("/sys/class/hwmon"); ok {
		return temp, true
	}
	return readMaxThermalZoneTempC("/sys/class/thermal")
}

func readMaxHwmonTempC(base string) (float64, bool) {
	entries, err := os.ReadDir(base)
	if err != nil {
		return 0, false
	}
	var (
		found bool
		maxC  float64
	)
	for _, entry := range entries {
		dir := filepath.Join(base, entry.Name())
		nameBytes, err := os.ReadFile(filepath.Join(dir, "name"))
		if err != nil {
			continue
		}
		driver := strings.ToLower(strings.TrimSpace(string(nameBytes)))
		if !cpuHwmonDrivers[driver] {
			continue
		}
		inputs, err := filepath.Glob(filepath.Join(dir, "temp*_input"))
		if err != nil {
			continue
		}
		for _, path := range inputs {
			c, ok := readMilliCelsius(path)
			if !ok {
				continue
			}
			if !found || c > maxC {
				maxC = c
				found = true
			}
		}
	}
	return maxC, found
}

func readMaxThermalZoneTempC(base string) (float64, bool) {
	entries, err := os.ReadDir(base)
	if err != nil {
		return 0, false
	}
	var (
		found bool
		maxC  float64
	)
	for _, entry := range entries {
		if !strings.HasPrefix(entry.Name(), "thermal_zone") {
			continue
		}
		dir := filepath.Join(base, entry.Name())
		typeBytes, err := os.ReadFile(filepath.Join(dir, "type"))
		if err != nil {
			continue
		}
		zoneType := strings.ToLower(strings.TrimSpace(string(typeBytes)))
		if !cpuThermalTypes[zoneType] {
			continue
		}
		c, ok := readMilliCelsius(filepath.Join(dir, "temp"))
		if !ok {
			continue
		}
		if !found || c > maxC {
			maxC = c
			found = true
		}
	}
	return maxC, found
}

func readMilliCelsius(path string) (float64, bool) {
	raw, err := os.ReadFile(path)
	if err != nil {
		return 0, false
	}
	milli, err := strconv.ParseInt(strings.TrimSpace(string(raw)), 10, 64)
	if err != nil {
		return 0, false
	}
	c := float64(milli) / 1000.0
	if c < -20 || c > 150 {
		return 0, false
	}
	return c, true
}

// RunMetrics starts the lightweight 1-second background vitals sampler until ctx stops.
func (s *Server) RunMetrics(ctx context.Context) {
	if s.metrics != nil {
		s.metrics.Run(ctx)
	}
}

// SystemMetrics returns the cached process vitals snapshot.
func (s *Server) SystemMetrics() SystemMetrics {
	if s.metrics == nil {
		return SystemMetrics{SampledAt: s.now().Unix()}
	}
	return s.metrics.Snapshot()
}
