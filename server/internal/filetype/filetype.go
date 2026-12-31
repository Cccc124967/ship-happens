// Package filetype classifies files into 12 lightweight categories and detects
// spoofing/mismatch risks by cross-checking server-sniffed magic-byte MIMEs
// against filenames/extensions.
package filetype

import (
	"fmt"
	"sort"
	"strings"
)

// Canonical file kind values returned in API responses and accepted by ?kind=.
const (
	Other      = "other"
	Text       = "text"
	Code       = "code"
	Image      = "image"
	Video      = "video"
	Audio      = "audio"
	PDF        = "pdf"
	Document   = "document"
	Archive    = "archive"
	Executable = "executable"
	Model      = "model"
	Font       = "font"
)

// Risk tags attached when filename and sniffed magic bytes indicate spoofing or
// dangerous masquerading. Empty string means no anomaly detected.
const (
	RiskNone      = ""
	RiskSpoofed   = "spoofed"    // Real executable/shortcut (PE/ELF/Mach-O/LNK) disguised under a non-executable extension.
	RiskDoubleExt = "double_ext" // Decoy document/media extension followed by an executable/script extension (e.g. invoice.pdf.exe).
	RiskMismatch  = "mismatch"   // Claimed strong-magic format (e.g. .png/.jpg/.pdf) contradicts actual file header.
)

var validKinds = map[string]bool{
	Other: true, Text: true, Code: true, Image: true, Video: true, Audio: true,
	PDF: true, Document: true, Archive: true, Executable: true, Model: true, Font: true,
}

type rule struct {
	kind string
	exts []string
}

var extToKind = func() map[string]string {
	rules := []rule{
		{Executable, strings.Fields("exe msi msix msp com dll sys scr cpl ocx appx apk deb rpm dmg appimage lnk pif hta elf so dylib run")},
		{Image, strings.Fields("jpg jpeg jpe jfif png apng gif webp bmp ico svg svgz tif tiff heic heif avif jxl raw dng psd")},
		{Video, strings.Fields("mp4 webm m4v mov mkv avi flv wmv mpeg mpg mts m2ts 3gp ogv asf")},
		{Audio, strings.Fields("mp3 wav flac ogg oga opus m4a m4b aac alac wma aiff aif mid midi ape wv mka dsf")},
		{PDF, []string{"pdf"}},
		{Document, strings.Fields("doc docx docm xls xlsx xlsm ppt pptx pptm rtf odt ods odp pages numbers key epub wps")},
		{Archive, strings.Fields("zip zipx rar 7z tar gz gzip tgz bz bz2 tbz tbz2 xz txz zst tzst lz lz4 cab iso jar war")},
		{Text, strings.Fields("txt text md markdown mdx rst log csv tsv srt vtt lrc nfo")},
		{Code, strings.Fields("pug jade html htm css scss sass less xml xsl vue svelte js jsx mjs cjs ts tsx " +
			"json jsonc jsonl yaml yml toml ini cfg conf sql graphql jmn cmake diff patch " +
			"c h cc hh cxx hxx cpp hpp cs java kt kts swift go rs py pyw php rb lua dart " +
			"sh bash zsh fish ps1 bat cmd vbs vbe jse wsf wsh reg command asm gradle dockerfile")},
		{Model, strings.Fields("prt step stp iges igs x_t x_b stl obj 3mf gltf glb fbx dwg dxf blend sldprt sldasm")},
		{Font, strings.Fields("ttf otf ttc woff woff2 eot")},
	}
	m := make(map[string]string, 256)
	for _, r := range rules {
		for _, ext := range r.exts {
			if _, exists := m[ext]; !exists {
				m[ext] = r.kind
			}
		}
	}
	return m
}()

var specialCodeNames = map[string]bool{
	"dockerfile": true, "makefile": true, "cmakelists.txt": true,
	".gitignore": true, ".gitattributes": true, ".env": true, ".editorconfig": true,
}

var specialTextNames = map[string]bool{
	"readme": true, "license": true, "licence": true, "changelog": true, "authors": true,
}

// Executable / native binary / shortcut MIMEs detected from magic bytes.
var executableMIMEs = map[string]bool{
	"application/x-msdownload":                      true,
	"application/x-msdos-program":                   true,
	"application/x-ms-dos-executable":               true,
	"application/x-dosexec":                         true,
	"application/vnd.microsoft.portable-executable": true,
	"application/x-executable":                      true,
	"application/x-elf":                             true,
	"application/x-mach-binary":                     true,
	"application/x-ms-shortcut":                     true,
	"application/x-msi":                             true,
	"application/vnd.android.package-archive":       true,
	"application/vnd.debian.binary-package":         true,
	"application/x-rpm":                             true,
}

// Extensions where a real native binary (PE/ELF/Mach-O/LNK) is normal and NOT spoofed.
var nativeExecExts = map[string]bool{
	"":    true, // extensionless Linux/macOS binaries (e.g. "transit", "a.out")
	"exe": true, "dll": true, "sys": true, "scr": true, "cpl": true, "ocx": true, "com": true,
	"msi": true, "msix": true, "msp": true, "lnk": true, "pif": true,
	"elf": true, "so": true, "dylib": true, "bundle": true, "bin": true, "run": true, "out": true,
	"appimage": true, "deb": true, "rpm": true, "dmg": true, "apk": true, "appx": true,
	"o": true, "a": true, "pyd": true, "node": true, "efi": true, "ko": true,
}

// Extensions that trigger double-extension warnings when preceded by a decoy document/media suffix.
var launchExts = map[string]bool{
	"exe": true, "scr": true, "com": true, "pif": true, "lnk": true, "msi": true, "msp": true,
	"cpl": true, "hta": true, "bat": true, "cmd": true, "vbs": true, "vbe": true, "js": true,
	"jse": true, "wsf": true, "wsh": true, "ps1": true, "reg": true, "sh": true, "command": true,
	"appimage": true, "dmg": true, "apk": true,
}

var decoyInnerExts = map[string]bool{
	"pdf": true, "doc": true, "docx": true, "xls": true, "xlsx": true, "ppt": true, "pptx": true,
	"txt": true, "rtf": true, "csv": true, "jpg": true, "jpeg": true, "png": true, "gif": true,
	"webp": true, "bmp": true, "mp3": true, "wav": true, "flac": true, "mp4": true, "mov": true,
	"avi": true, "mkv": true, "zip": true, "rar": true, "7z": true,
}

var officeMIMEs = map[string]bool{
	"application/msword":            true,
	"application/vnd.ms-excel":      true,
	"application/vnd.ms-powerpoint": true,
	"application/rtf":               true,
}

var archiveMIMEs = map[string]bool{
	"application/gzip":             true,
	"application/x-gzip":           true,
	"application/x-tar":            true,
	"application/x-bzip2":          true,
	"application/x-xz":             true,
	"application/x-7z-compressed":  true,
	"application/x-rar-compressed": true,
	"application/vnd.rar":          true,
	"application/zstd":             true,
}

var codeMIMEs = map[string]bool{
	"text/html":              true,
	"text/css":               true,
	"text/javascript":        true,
	"text/xml":               true,
	"text/x-shellscript":     true,
	"application/javascript": true,
	"application/xml":        true,
	"application/json":       true,
	"application/x-sh":       true,
	"application/yaml":       true,
}

// Strong-magic extensions whose real header MUST match one of the listed MIMEs.
// Formats reliably sniffed since v1.0 (plus newly sniffed formats) are enforced here.
var strongMagicExpected = map[string][]string{
	"png":  {"image/png"},
	"apng": {"image/png"},
	"jpg":  {"image/jpeg"},
	"jpeg": {"image/jpeg"},
	"jpe":  {"image/jpeg"},
	"jfif": {"image/jpeg"},
	"gif":  {"image/gif"},
	"webp": {"image/webp"},
	"bmp":  {"image/bmp"},
	"pdf":  {"application/pdf"},
	"mp4":  {"video/mp4", "audio/mp4"},
	"m4v":  {"video/mp4"},
	"webm": {"video/webm"},
	"wav":  {"audio/wave", "audio/wav", "audio/x-wav"},
	"zip":  {"application/zip", "application/x-zip-compressed"},
	"gz":   {"application/x-gzip", "application/gzip"},
	"gzip": {"application/x-gzip", "application/gzip"},
	"tgz":  {"application/x-gzip", "application/gzip"},
}

// Newer magic-sniffed formats: if sniffed as a *different* concrete MIME (e.g.
// HTML, text, PDF, image, zip, script) they mismatch; legacy octet-stream stays
// tolerated unless newly sniffed so pre-v10 archives/media don't false-positive.
var softMagicExpected = map[string][]string{
	"heic": {"image/heic", "image/heif"},
	"heif": {"image/heic", "image/heif"},
	"avif": {"image/avif"},
	"mov":  {"video/quicktime", "video/mp4"},
	"mkv":  {"video/x-matroska", "video/webm"},
	"avi":  {"video/x-msvideo"},
	"flv":  {"video/x-flv"},
	"flac": {"audio/flac"},
	"aif":  {"audio/aiff"},
	"aiff": {"audio/aiff"},
	"7z":   {"application/x-7z-compressed"},
	"rar":  {"application/vnd.rar", "application/x-rar-compressed"},
	"zst":  {"application/zstd"},
	"tzst": {"application/zstd"},
}

func mimeMatches(mime string, allowed []string) bool {
	for _, a := range allowed {
		if mime == a {
			return true
		}
	}
	return false
}

// Valid reports whether kind is one of the 12 canonical category names.
func Valid(kind string) bool {
	return validKinds[kind]
}

// ParseKinds parses a comma-separated ?kind= filter into deduplicated sorted
// canonical kind names. An empty input returns nil, nil.
func ParseKinds(raw string) ([]string, error) {
	raw = strings.TrimSpace(raw)
	if raw == "" {
		return nil, nil
	}
	parts := strings.Split(raw, ",")
	seen := make(map[string]bool, len(parts))
	out := make([]string, 0, len(parts))
	for _, part := range parts {
		k := strings.ToLower(strings.TrimSpace(part))
		if !validKinds[k] {
			return nil, fmt.Errorf("invalid kind %q", part)
		}
		if !seen[k] {
			seen[k] = true
			out = append(out, k)
		}
	}
	sort.Strings(out)
	return out, nil
}

// Extension returns the lowercase filename extension without the leading dot.
func Extension(name string) string {
	base := baseName(name)
	dot := strings.LastIndexByte(base, '.')
	if dot <= 0 || dot == len(base)-1 {
		return ""
	}
	return base[dot+1:]
}

func hasDoubleExt(base, ext string) bool {
	if !launchExts[ext] {
		return false
	}
	stem := strings.TrimSuffix(base, "."+ext)
	dot := strings.LastIndexByte(stem, '.')
	if dot <= 0 || dot == len(stem)-1 {
		return false
	}
	inner := stem[dot+1:]
	return decoyInnerExts[inner]
}

func baseName(name string) string {
	if idx := strings.LastIndexAny(name, `/\`); idx >= 0 {
		name = name[idx+1:]
	}
	return strings.ToLower(strings.TrimSpace(name))
}

func baseMIME(contentType string) string {
	if idx := strings.IndexByte(contentType, ';'); idx >= 0 {
		contentType = contentType[:idx]
	}
	return strings.ToLower(strings.TrimSpace(contentType))
}

func byName(base, ext string) string {
	if specialCodeNames[base] {
		return Code
	}
	if specialTextNames[base] {
		return Text
	}
	if k, ok := extToKind[ext]; ok {
		return k
	}
	return Other
}

func kindFromMIMEOnly(mime string) string {
	switch {
	case executableMIMEs[mime]:
		return Executable
	case mime == "application/pdf":
		return PDF
	case strings.HasPrefix(mime, "image/"):
		return Image
	case strings.HasPrefix(mime, "audio/"):
		return Audio
	case strings.HasPrefix(mime, "video/"):
		return Video
	case mime == "application/ogg":
		return Audio
	case strings.HasPrefix(mime, "font/"):
		return Font
	case strings.HasPrefix(mime, "model/"):
		return Model
	case strings.HasPrefix(mime, "application/vnd.openxmlformats-officedocument."),
		strings.HasPrefix(mime, "application/vnd.oasis.opendocument."),
		officeMIMEs[mime]:
		return Document
	case mime == "application/zip", mime == "application/x-zip-compressed", archiveMIMEs[mime]:
		return Archive
	case codeMIMEs[mime], strings.HasSuffix(mime, "+json"), strings.HasSuffix(mime, "+xml"), strings.HasPrefix(mime, "text/x-"):
		return Code
	case strings.HasPrefix(mime, "text/"):
		return Text
	default:
		return Other
	}
}

// Classify returns the canonical file kind from filename and server-detected MIME.
func Classify(name, contentType string) string {
	kind, _ := ClassifyWithRisk(name, contentType)
	return kind
}

// ClassifyWithRisk returns the canonical file kind and any spoofing/mismatch risk tag.
func ClassifyWithRisk(name, contentType string) (string, string) {
	base := baseName(name)
	ext := Extension(name)
	named := byName(base, ext)
	mime := baseMIME(contentType)
	doubleExt := hasDoubleExt(base, ext)

	// 1. Real native executable / shortcut detected by magic bytes (PE, LNK, ELF, Mach-O, DEB, RPM).
	if executableMIMEs[mime] {
		if !nativeExecExts[ext] {
			// Highest risk: real binary/shortcut disguised under a non-executable extension (e.g. photo.png).
			return Executable, RiskSpoofed
		}
		if doubleExt {
			return Executable, RiskDoubleExt
		}
		return Executable, RiskNone
	}

	// 2. Executable filename (even when bytes aren't a recognized binary header).
	if named == Executable {
		if doubleExt {
			return Executable, RiskDoubleExt
		}
		return Executable, RiskNone
	}

	// 3. Double extension launching script (e.g. invoice.pdf.bat, photo.jpg.ps1).
	if doubleExt {
		return Code, RiskDoubleExt
	}

	// 4. Strong-magic format verification: claimed extension MUST match sniffed header.
	if allowed, strict := strongMagicExpected[ext]; strict && mime != "" && !mimeMatches(mime, allowed) {
		// Strip the false claimed type and fall back strictly to the real sniffed MIME (or other).
		return kindFromMIMEOnly(mime), RiskMismatch
	}
	if allowed, soft := softMagicExpected[ext]; soft && mime != "" && mime != "application/octet-stream" && !mimeMatches(mime, allowed) {
		return kindFromMIMEOnly(mime), RiskMismatch
	}

	// 5. Normal classification (ZIP office/model containers, text/code/SVG, MIME priority).
	if mime == "application/pdf" {
		return PDF, RiskNone
	}
	if strings.HasPrefix(mime, "image/") {
		return Image, RiskNone
	}
	if strings.HasPrefix(mime, "audio/") {
		return Audio, RiskNone
	}
	if strings.HasPrefix(mime, "video/") {
		return Video, RiskNone
	}
	if mime == "application/ogg" {
		if named == Video {
			return Video, RiskNone
		}
		return Audio, RiskNone
	}
	if strings.HasPrefix(mime, "font/") {
		return Font, RiskNone
	}
	if strings.HasPrefix(mime, "model/") {
		return Model, RiskNone
	}
	if strings.HasPrefix(mime, "application/vnd.openxmlformats-officedocument.") ||
		strings.HasPrefix(mime, "application/vnd.oasis.opendocument.") ||
		officeMIMEs[mime] {
		return Document, RiskNone
	}
	if mime == "application/zip" || mime == "application/x-zip-compressed" {
		if named == Document || named == Model {
			return named, RiskNone
		}
		return Archive, RiskNone
	}
	if archiveMIMEs[mime] {
		return Archive, RiskNone
	}
	if (ext == "svg" || ext == "svgz") && (mime == "text/plain" || mime == "text/xml" || mime == "application/xml") {
		return Image, RiskNone
	}
	if mime == "text/plain" {
		if named == Code || named == Model {
			return named, RiskNone
		}
		return Text, RiskNone
	}
	if codeMIMEs[mime] || strings.HasSuffix(mime, "+json") || strings.HasSuffix(mime, "+xml") || strings.HasPrefix(mime, "text/x-") {
		// Detect HTML or shebang script disguised under non-code document/media/archive extension.
		if (mime == "text/html" || mime == "text/x-shellscript") &&
			(named == Document || named == Image || named == Video || named == Audio || named == PDF || named == Archive) {
			return Code, RiskMismatch
		}
		return Code, RiskNone
	}
	if strings.HasPrefix(mime, "text/") {
		return Text, RiskNone
	}
	return named, RiskNone
}
