//go:build linux

// Package media extracts audio, video, and image metadata on demand with
// ffprobe and caches the normalized JSON in SQLite. Failures are remembered
// briefly so damaged files cannot spawn ffprobe on every view.
package media

import (
	"bytes"
	"context"
	"database/sql"
	"encoding/json"
	"errors"
	"fmt"
	"math"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
	"unicode/utf8"

	"transit/internal/storage"
	"transit/internal/store"
)

const (
	// Timeout bounds one ffprobe run.
	Timeout = 10 * time.Second
	// MaxConcurrent caps ffprobe processes across all requests.
	MaxConcurrent = 2
	// FailureTTL is how long an unprobeable file stays cached as failed.
	FailureTTL = 30 * time.Minute
	// maxProbeOutput caps ffprobe stdout so pathological metadata cannot OOM.
	maxProbeOutput = 1 << 20
	maxCommentRune = 512
)

// ErrUnavailable means no media metadata could be extracted; HTTP callers return 204.
var ErrUnavailable = errors.New("media metadata unavailable")

// Info is the normalized JSON returned by /files/{id}/media and /public/{id}/media.
type Info struct {
	Kind      string  `json:"kind"`
	Format    string  `json:"format,omitempty"`
	Duration  float64 `json:"duration,omitempty"`
	Bitrate   int     `json:"bitrate,omitempty"`
	Tags      *Tags   `json:"tags,omitempty"`
	Video     *Video  `json:"video,omitempty"`
	Audio     *Audio  `json:"audio,omitempty"`
	Subtitles int     `json:"subtitles,omitempty"`
}

// Tags holds normalized UTF-8 descriptive tags from audio/video containers.
type Tags struct {
	Title       string `json:"title,omitempty"`
	Artist      string `json:"artist,omitempty"`
	Album       string `json:"album,omitempty"`
	AlbumArtist string `json:"album_artist,omitempty"`
	Composer    string `json:"composer,omitempty"`
	Genre       string `json:"genre,omitempty"`
	Date        string `json:"date,omitempty"`
	Year        int    `json:"year,omitempty"`
	Track       int    `json:"track,omitempty"`
	TrackTotal  int    `json:"track_total,omitempty"`
	Disc        int    `json:"disc,omitempty"`
	DiscTotal   int    `json:"disc_total,omitempty"`
	Comment     string `json:"comment,omitempty"`
}

// Video describes the primary visual stream (video or still image).
type Video struct {
	Codec    string  `json:"codec,omitempty"`
	Width    int     `json:"width,omitempty"`
	Height   int     `json:"height,omitempty"`
	FPS      float64 `json:"fps,omitempty"`
	Bitrate  int     `json:"bitrate,omitempty"`
	BitDepth int     `json:"bit_depth,omitempty"`
	Rotation int     `json:"rotation,omitempty"`
}

// Audio describes the primary audio stream and total audio track count.
type Audio struct {
	Codec         string `json:"codec,omitempty"`
	SampleRate    int    `json:"sample_rate,omitempty"`
	Channels      int    `json:"channels,omitempty"`
	BitsPerSample int    `json:"bits_per_sample,omitempty"`
	Bitrate       int    `json:"bitrate,omitempty"`
	Tracks        int    `json:"tracks,omitempty"`
}

// Service probes stored files with ffprobe and caches normalized JSON in SQLite.
type Service struct {
	db     *store.Store
	disk   *storage.Store
	sem    chan struct{}
	mu     sync.Mutex
	calls  map[string]*call
	failed map[string]time.Time
	now    func() time.Time
}

type call struct {
	done    chan struct{}
	payload []byte
	err     error
}

func New(db *store.Store, disk *storage.Store) *Service {
	return &Service{
		db:     db,
		disk:   disk,
		sem:    make(chan struct{}, MaxConcurrent),
		calls:  make(map[string]*call),
		failed: make(map[string]time.Time),
		now:    time.Now,
	}
}

var (
	audioExts = map[string]bool{
		"mp3": true, "flac": true, "wav": true, "m4a": true, "m4b": true,
		"aac": true, "ogg": true, "oga": true, "opus": true, "alac": true,
		"wma": true, "aif": true, "aiff": true, "ape": true, "wv": true,
		"mka": true, "dsf": true,
	}
	videoExts = map[string]bool{
		"mp4": true, "m4v": true, "mov": true, "mkv": true, "webm": true,
		"avi": true, "flv": true, "wmv": true, "asf": true, "mpeg": true,
		"mpg": true, "ts": true, "mts": true, "m2ts": true, "3gp": true,
		"3g2": true, "ogv": true,
	}
	imageExts = map[string]bool{
		"jpg": true, "jpeg": true, "jpe": true, "jfif": true, "png": true,
		"apng": true, "gif": true, "webp": true, "bmp": true, "tif": true,
		"tiff": true, "heic": true, "heif": true, "avif": true,
	}
)

func extOf(name string) string {
	ext := strings.ToLower(strings.TrimPrefix(filepath.Ext(strings.TrimSpace(name)), "."))
	return ext
}

func baseMIME(contentType string) string {
	if idx := strings.IndexByte(contentType, ';'); idx >= 0 {
		contentType = contentType[:idx]
	}
	return strings.ToLower(strings.TrimSpace(contentType))
}

// Probeable reports whether a file is an audio, video, or raster image worth
// inspecting with ffprobe. SVG is excluded. Both MIME and filename extension
// are checked so legacy files stored as application/octet-stream still work.
func Probeable(name, contentType string) bool {
	ext := extOf(name)
	if ext == "svg" || ext == "svgz" {
		return false
	}
	mime := baseMIME(contentType)
	if mime == "image/svg+xml" {
		return false
	}
	if strings.HasPrefix(mime, "audio/") || strings.HasPrefix(mime, "video/") || strings.HasPrefix(mime, "image/") {
		return true
	}
	if mime == "application/ogg" {
		return true
	}
	return audioExts[ext] || videoExts[ext] || imageExts[ext]
}

// Probe returns cached or freshly probed JSON metadata for one stored file.
func (s *Service) Probe(ctx context.Context, id, name, contentType string) ([]byte, error) {
	if !storage.ValidID(id) || !Probeable(name, contentType) {
		return nil, ErrUnavailable
	}
	if cached, ok := s.loadCache(ctx, id); ok {
		return cached, nil
	}

	s.mu.Lock()
	if at, ok := s.failed[id]; ok {
		if s.now().Sub(at) < FailureTTL {
			s.mu.Unlock()
			return nil, ErrUnavailable
		}
		delete(s.failed, id)
	}
	if existing, ok := s.calls[id]; ok {
		s.mu.Unlock()
		select {
		case <-existing.done:
			if existing.err != nil {
				return nil, existing.err
			}
			return existing.payload, nil
		case <-ctx.Done():
			return nil, ctx.Err()
		}
	}
	current := &call{done: make(chan struct{})}
	s.calls[id] = current
	s.mu.Unlock()

	payload, err := s.extract(ctx, id, name, contentType)
	if err != nil {
		current.err = fmt.Errorf("%w: %v", ErrUnavailable, err)
		s.mu.Lock()
		delete(s.calls, id)
		if !errors.Is(err, context.Canceled) && !errors.Is(err, context.DeadlineExceeded) {
			s.failed[id] = s.now()
		}
		s.mu.Unlock()
		close(current.done)
		return nil, current.err
	}

	s.storeCache(id, payload)
	current.payload = payload
	s.mu.Lock()
	delete(s.calls, id)
	s.mu.Unlock()
	close(current.done)
	return payload, nil
}

func (s *Service) loadCache(ctx context.Context, id string) ([]byte, bool) {
	if s.db == nil {
		return nil, false
	}
	var payload string
	err := s.db.Reader().QueryRowContext(ctx, "SELECT payload FROM file_media WHERE file_id = ?", id).Scan(&payload)
	if err != nil || payload == "" {
		return nil, false
	}
	return []byte(payload), true
}

func (s *Service) storeCache(id string, payload []byte) {
	if s.db == nil {
		return
	}
	// Best effort with a short detached timeout so a late client disconnect does
	// not discard a finished probe. If the file was deleted concurrently, the FK
	// rejects the insert cleanly.
	writeCtx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	_ = s.db.Write(writeCtx, func(tx *sql.Tx) error {
		_, err := tx.ExecContext(writeCtx,
			"INSERT OR REPLACE INTO file_media(file_id, payload, probed_at) VALUES(?, ?, ?)",
			id, string(payload), s.now().Unix())
		return err
	})
}

func (s *Service) extract(ctx context.Context, id, name, contentType string) ([]byte, error) {
	input, err := s.disk.FilePath(id)
	if err != nil {
		return nil, err
	}
	select {
	case s.sem <- struct{}{}:
		defer func() { <-s.sem }()
	case <-ctx.Done():
		return nil, ctx.Err()
	}

	raw, err := runFFProbe(ctx, input)
	if err != nil {
		return nil, err
	}
	info, err := parseFFProbe(raw, extOf(name), baseMIME(contentType))
	if err != nil {
		return nil, err
	}
	return json.Marshal(info)
}

type limitedBuffer struct {
	buf bytes.Buffer
	max int
}

func (l *limitedBuffer) Write(p []byte) (int, error) {
	if l.buf.Len()+len(p) > l.max {
		return 0, errors.New("ffprobe output exceeded limit")
	}
	return l.buf.Write(p)
}

func runFFProbe(ctx context.Context, input string) ([]byte, error) {
	runCtx, cancel := context.WithTimeout(ctx, Timeout)
	defer cancel()

	args := []string{
		"-v", "error",
		"-print_format", "json",
		"-show_format",
		"-show_streams",
		"-probesize", "5000000",
		"-analyzeduration", "5000000",
		"-protocol_whitelist", "file",
		input,
	}
	command := exec.CommandContext(runCtx, "ffprobe", args...)
	command.SysProcAttr = &syscall.SysProcAttr{Setpgid: true}
	command.Cancel = func() error {
		if command.Process == nil {
			return nil
		}
		return syscall.Kill(-command.Process.Pid, syscall.SIGKILL)
	}

	stdout := &limitedBuffer{max: maxProbeOutput}
	stderr := &limitedBuffer{max: 4096}
	command.Stdout = stdout
	command.Stderr = stderr

	if err := command.Run(); err != nil {
		if runCtx.Err() != nil {
			return nil, fmt.Errorf("ffprobe timed out: %w", runCtx.Err())
		}
		msg := strings.TrimSpace(stderr.buf.String())
		if len(msg) > 200 {
			msg = msg[:200]
		}
		return nil, fmt.Errorf("ffprobe: %w: %s", err, msg)
	}
	if stdout.buf.Len() == 0 {
		return nil, errors.New("ffprobe produced empty output")
	}
	return stdout.buf.Bytes(), nil
}

// ---- ffprobe JSON schema ----

type probeOutput struct {
	Format  probeFormat   `json:"format"`
	Streams []probeStream `json:"streams"`
}

type probeFormat struct {
	FormatName string            `json:"format_name"`
	Duration   string            `json:"duration"`
	BitRate    string            `json:"bit_rate"`
	Tags       map[string]string `json:"tags"`
}

type probeSideData struct {
	SideDataType string   `json:"side_data_type"`
	Rotation     *float64 `json:"rotation"`
}

type probeStream struct {
	CodecType        string            `json:"codec_type"`
	CodecName        string            `json:"codec_name"`
	Width            int               `json:"width"`
	Height           int               `json:"height"`
	PixFmt           string            `json:"pix_fmt"`
	BitsPerRawSample string            `json:"bits_per_raw_sample"`
	BitsPerSample    int               `json:"bits_per_sample"`
	SampleFmt        string            `json:"sample_fmt"`
	SampleRate       string            `json:"sample_rate"`
	Channels         int               `json:"channels"`
	BitRate          string            `json:"bit_rate"`
	AvgFrameRate     string            `json:"avg_frame_rate"`
	RFrameRate       string            `json:"r_frame_rate"`
	NbFrames         string            `json:"nb_frames"`
	Disposition      map[string]int    `json:"disposition"`
	Tags             map[string]string `json:"tags"`
	SideDataList     []probeSideData   `json:"side_data_list"`
}

func parseFFProbe(raw []byte, ext, mime string) (Info, error) {
	var parsed probeOutput
	if err := json.Unmarshal(raw, &parsed); err != nil {
		return Info{}, err
	}

	var (
		bestVideo  *probeStream
		bestAudio  *probeStream
		audioCount int
		subCount   int
	)
	for i := range parsed.Streams {
		st := &parsed.Streams[i]
		switch st.CodecType {
		case "video":
			if st.Disposition["attached_pic"] == 1 {
				continue
			}
			if bestVideo == nil || (st.Disposition["default"] == 1 && bestVideo.Disposition["default"] != 1) {
				bestVideo = st
			}
		case "audio":
			audioCount++
			if bestAudio == nil || (st.Disposition["default"] == 1 && bestAudio.Disposition["default"] != 1) {
				bestAudio = st
			}
		case "subtitle":
			subCount++
		}
	}

	if bestVideo == nil && bestAudio == nil {
		return Info{}, errors.New("no media streams found")
	}

	var info Info
	dur := parseFloat(parsed.Format.Duration)
	overallKbps := bpsToKbps(parseFloat(parsed.Format.BitRate))

	isImage := bestVideo != nil && bestAudio == nil && isStillImage(ext, mime, parsed.Format.FormatName, bestVideo, dur)
	switch {
	case isImage:
		info.Kind = "image"
		info.Format = formatLabel(parsed.Format.FormatName, ext, bestVideo.CodecName, true)
	case bestVideo != nil:
		info.Kind = "video"
		info.Format = formatLabel(parsed.Format.FormatName, ext, bestVideo.CodecName, false)
	default:
		info.Kind = "audio"
		info.Format = formatLabel(parsed.Format.FormatName, ext, bestAudio.CodecName, false)
	}

	if !isImage {
		if dur > 0 {
			info.Duration = math.Round(dur*1000) / 1000
		}
		if overallKbps > 0 {
			info.Bitrate = overallKbps
		}
	} else if dur > 0 && parseInt(bestVideo.NbFrames) > 1 {
		// Animated GIF / WebP
		info.Duration = math.Round(dur*1000) / 1000
	}

	if bestVideo != nil {
		rot := streamRotationCW(bestVideo)
		w, h := bestVideo.Width, bestVideo.Height
		if rot == 90 || rot == 270 {
			w, h = h, w
		}
		v := &Video{
			Codec:    videoCodecLabel(bestVideo.CodecName),
			Width:    w,
			Height:   h,
			BitDepth: videoBitDepth(bestVideo),
			Rotation: rot,
		}
		if !isImage {
			v.FPS = streamFPS(bestVideo)
			v.Bitrate = bpsToKbps(parseFloat(bestVideo.BitRate))
		}
		info.Video = v
	}

	if bestAudio != nil {
		a := &Audio{
			Codec:         audioCodecLabel(bestAudio.CodecName),
			SampleRate:    parseInt(bestAudio.SampleRate),
			Channels:      bestAudio.Channels,
			BitsPerSample: audioBitDepth(bestAudio),
			Bitrate:       bpsToKbps(parseFloat(bestAudio.BitRate)),
			Tracks:        audioCount,
		}
		if a.Bitrate == 0 && info.Kind == "audio" && overallKbps > 0 {
			a.Bitrate = overallKbps
		}
		info.Audio = a
	}

	if subCount > 0 {
		info.Subtitles = subCount
	}

	if tags := extractTags(parsed.Format.Tags, bestAudio, bestVideo); tags != nil {
		info.Tags = tags
	}
	return info, nil
}

func isStillImage(ext, mime, formatName string, video *probeStream, dur float64) bool {
	if imageExts[ext] || strings.HasPrefix(mime, "image/") {
		return true
	}
	switch formatName {
	case "image2", "png_pipe", "jpeg_pipe", "webp_pipe", "bmp_pipe", "tiff_pipe", "gif", "mjpeg":
		return true
	}
	if strings.HasSuffix(formatName, "_pipe") {
		return true
	}
	if video != nil && parseInt(video.NbFrames) == 1 && dur <= 0 {
		return true
	}
	return false
}

func streamRotationCW(st *probeStream) int {
	for _, sd := range st.SideDataList {
		if sd.Rotation != nil && !math.IsNaN(*sd.Rotation) && !math.IsInf(*sd.Rotation, 0) {
			return normalizeCW(-*sd.Rotation)
		}
	}
	if st.Tags != nil {
		for k, v := range st.Tags {
			if strings.EqualFold(k, "rotate") {
				if deg, err := strconv.ParseFloat(strings.TrimSpace(v), 64); err == nil {
					return normalizeCW(deg)
				}
			}
		}
	}
	return 0
}

func normalizeCW(deg float64) int {
	cw := int(math.Round(deg)) % 360
	if cw < 0 {
		cw += 360
	}
	switch {
	case cw >= 45 && cw < 135:
		return 90
	case cw >= 135 && cw < 225:
		return 180
	case cw >= 225 && cw < 315:
		return 270
	default:
		return 0
	}
}

func streamFPS(st *probeStream) float64 {
	// Prefer avg_frame_rate when reasonable (<= 240 fps) because VFR sources
	// like phone screen recordings often report a 600/1 or 1000/1 r_frame_rate.
	for _, limit := range []float64{240, 1000} {
		for _, raw := range []string{st.AvgFrameRate, st.RFrameRate} {
			if v := parseFraction(raw); v > 0 && v <= limit && v < 1000 {
				return math.Round(v*100) / 100
			}
		}
	}
	return 0
}

func parseFraction(s string) float64 {
	parts := strings.SplitN(strings.TrimSpace(s), "/", 2)
	if len(parts) == 1 {
		return parseFloat(parts[0])
	}
	num := parseFloat(parts[0])
	den := parseFloat(parts[1])
	if num <= 0 || den <= 0 {
		return 0
	}
	return num / den
}

func parseFloat(s string) float64 {
	s = strings.TrimSpace(s)
	if s == "" || s == "N/A" {
		return 0
	}
	v, err := strconv.ParseFloat(s, 64)
	if err != nil || math.IsNaN(v) || math.IsInf(v, 0) || v < 0 {
		return 0
	}
	return v
}

func parseInt(s string) int {
	s = strings.TrimSpace(s)
	if s == "" || s == "N/A" {
		return 0
	}
	v, err := strconv.Atoi(s)
	if err != nil || v < 0 {
		return 0
	}
	return v
}

func bpsToKbps(bps float64) int {
	if bps <= 0 {
		return 0
	}
	return int(math.Round(bps / 1000))
}

func videoBitDepth(st *probeStream) int {
	if b := parseInt(st.BitsPerRawSample); b > 0 && b <= 32 {
		return b
	}
	pf := strings.ToLower(st.PixFmt)
	switch {
	case strings.Contains(pf, "16le"), strings.Contains(pf, "16be"), strings.Contains(pf, "p016"):
		return 16
	case strings.Contains(pf, "12le"), strings.Contains(pf, "12be"):
		return 12
	case strings.Contains(pf, "10le"), strings.Contains(pf, "10be"), strings.Contains(pf, "p010"):
		return 10
	case pf != "":
		return 8
	default:
		return 0
	}
}

func audioBitDepth(st *probeStream) int {
	if b := parseInt(st.BitsPerRawSample); b > 0 && b <= 64 {
		return b
	}
	if st.BitsPerSample > 0 && st.BitsPerSample <= 64 {
		return st.BitsPerSample
	}
	// Report bit depth for lossless/PCM codecs from sample_fmt when unspecified.
	codec := strings.ToLower(st.CodecName)
	if codec == "flac" || codec == "alac" || codec == "wavpack" || codec == "ape" || strings.HasPrefix(codec, "pcm_") {
		switch strings.ToLower(st.SampleFmt) {
		case "u8", "u8p":
			return 8
		case "s16", "s16p":
			return 16
		case "s32", "s32p", "flt", "fltp":
			return 32
		}
	}
	return 0
}

func videoCodecLabel(name string) string {
	switch strings.ToLower(name) {
	case "h264":
		return "H.264 (AVC)"
	case "hevc":
		return "HEVC (H.265)"
	case "av1":
		return "AV1"
	case "vp9":
		return "VP9"
	case "vp8":
		return "VP8"
	case "mpeg4":
		return "MPEG-4"
	case "mpeg2video":
		return "MPEG-2"
	case "mpeg1video":
		return "MPEG-1"
	case "wmv3":
		return "WMV3"
	case "vc1":
		return "VC-1"
	case "mjpeg":
		return "JPEG"
	case "png":
		return "PNG"
	case "webp":
		return "WebP"
	case "gif":
		return "GIF"
	case "bmp":
		return "BMP"
	case "tiff":
		return "TIFF"
	case "prores":
		return "Apple ProRes"
	default:
		return strings.ToUpper(name)
	}
}

func audioCodecLabel(name string) string {
	lower := strings.ToLower(name)
	switch lower {
	case "aac":
		return "AAC"
	case "mp3":
		return "MP3"
	case "mp2":
		return "MP2"
	case "flac":
		return "FLAC"
	case "alac":
		return "ALAC"
	case "opus":
		return "Opus"
	case "vorbis":
		return "Vorbis"
	case "ac3":
		return "AC-3"
	case "eac3":
		return "E-AC-3"
	case "dts":
		return "DTS"
	case "truehd":
		return "Dolby TrueHD"
	case "wmav1", "wmav2", "wmapro", "wmalossless":
		return "WMA"
	case "ape":
		return "Monkey's Audio"
	case "wavpack":
		return "WavPack"
	default:
		if strings.HasPrefix(lower, "pcm_") {
			return "PCM"
		}
		return strings.ToUpper(name)
	}
}

func formatLabel(rawFormat, ext, codec string, isImage bool) string {
	if isImage {
		switch ext {
		case "jpg", "jpeg", "jpe", "jfif":
			return "JPEG"
		case "png", "apng":
			return "PNG"
		case "webp":
			return "WebP"
		case "gif":
			return "GIF"
		case "bmp":
			return "BMP"
		case "tif", "tiff":
			return "TIFF"
		case "heic", "heif":
			return "HEIC"
		case "avif":
			return "AVIF"
		}
		if label := videoCodecLabel(codec); label != "" {
			return label
		}
	}
	switch ext {
	case "flac":
		return "FLAC"
	case "mp3":
		return "MP3"
	case "wav":
		return "WAV"
	case "aif", "aiff":
		return "AIFF"
	case "m4a", "m4b":
		return "M4A"
	case "aac":
		return "AAC"
	case "opus":
		return "Opus"
	case "ogg", "oga", "ogv":
		return "OGG"
	case "wma":
		return "WMA"
	case "wmv":
		return "WMV"
	case "mp4", "m4v":
		return "MP4"
	case "mov":
		return "MOV"
	case "mkv", "mka":
		return "Matroska"
	case "webm":
		return "WebM"
	case "avi":
		return "AVI"
	case "flv":
		return "FLV"
	case "ts", "mts", "m2ts":
		return "MPEG-TS"
	case "mpg", "mpeg":
		return "MPEG"
	case "3gp", "3g2":
		return "3GP"
	}
	low := strings.ToLower(rawFormat)
	switch {
	case strings.Contains(low, "flac"):
		return "FLAC"
	case low == "mp3":
		return "MP3"
	case low == "wav":
		return "WAV"
	case low == "ogg":
		return "OGG"
	case strings.Contains(low, "matroska"):
		return "Matroska"
	case strings.Contains(low, "mp4"), strings.Contains(low, "mov"):
		return "MP4"
	case low == "avi":
		return "AVI"
	case low == "flv":
		return "FLV"
	case low == "asf":
		return "ASF"
	}
	if idx := strings.IndexByte(rawFormat, ','); idx >= 0 {
		rawFormat = rawFormat[:idx]
	}
	return strings.ToUpper(strings.TrimSpace(rawFormat))
}

func extractTags(formatTags map[string]string, audio, video *probeStream) *Tags {
	merged := make(map[string]string)
	add := func(m map[string]string) {
		for k, v := range m {
			lk := strings.ToLower(strings.TrimSpace(k))
			val := strings.TrimSpace(v)
			if lk == "" || val == "" {
				continue
			}
			if _, exists := merged[lk]; !exists {
				merged[lk] = val
			}
		}
	}
	add(formatTags)
	if audio != nil {
		add(audio.Tags)
	}
	if video != nil {
		add(video.Tags)
	}
	if len(merged) == 0 {
		return nil
	}
	pick := func(keys ...string) string {
		for _, k := range keys {
			if v := merged[k]; v != "" {
				return v
			}
		}
		return ""
	}

	var t Tags
	t.Title = pick("title")
	t.Artist = pick("artist")
	t.Album = pick("album")
	t.AlbumArtist = pick("album_artist", "albumartist")
	t.Composer = pick("composer")
	t.Genre = pick("genre")
	t.Comment = trimRunes(pick("comment", "description"), maxCommentRune)

	date := pick("date", "year")
	if date == "" {
		if ct := pick("creation_time"); len(ct) >= 10 {
			date = ct[:10]
		}
	}
	t.Date = date
	if len(date) >= 4 {
		if y, err := strconv.Atoi(date[:4]); err == nil && y >= 1000 && y <= 9999 {
			t.Year = y
		}
	}
	t.Track, t.TrackTotal = parsePair(pick("track", "tracknumber"))
	if t.TrackTotal == 0 {
		t.TrackTotal = parseInt(pick("tracktotal", "totaltracks"))
	}
	t.Disc, t.DiscTotal = parsePair(pick("disc", "discnumber"))
	if t.DiscTotal == 0 {
		t.DiscTotal = parseInt(pick("disctotal", "totaldiscs"))
	}

	if t == (Tags{}) {
		return nil
	}
	return &t
}

func parsePair(s string) (int, int) {
	s = strings.TrimSpace(s)
	if s == "" {
		return 0, 0
	}
	parts := strings.SplitN(s, "/", 2)
	a := parseInt(parts[0])
	var b int
	if len(parts) == 2 {
		b = parseInt(parts[1])
	}
	return a, b
}

func trimRunes(s string, max int) string {
	if utf8.RuneCountInString(s) <= max {
		return s
	}
	var out strings.Builder
	count := 0
	for _, r := range s {
		if count >= max {
			break
		}
		out.WriteRune(r)
		count++
	}
	return strings.TrimSpace(out.String())
}
