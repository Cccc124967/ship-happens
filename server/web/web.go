// Package web serves the bundled browser application. No Node runtime is needed.
package web

import (
	"bytes"
	"embed"
	"io/fs"
	"net/http"
	"regexp"
	"strings"
	"time"
)

//go:embed index.html assets sw.js
var content embed.FS

var pickupPath = regexp.MustCompile(`^/s/[0-9a-f]{32}$`)

// ServeHTTP exposes only the app shell and bundled assets, never directories,
// source tools, API fallbacks, or runtime files.
func ServeHTTP(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodGet && r.Method != http.MethodHead {
		w.Header().Set("Allow", "GET, HEAD")
		http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
		return
	}
	path := strings.TrimPrefix(r.URL.Path, "/")
	if r.URL.Path == "/" || pickupPath.MatchString(r.URL.Path) {
		path = "index.html"
	} else if path == "sw.js" {
		// The service worker must be served from the origin root so it can
		// control the whole app; it also receives the share target POSTs.
		w.Header().Set("Service-Worker-Allowed", "/")
	} else if !strings.HasPrefix(path, "assets/") || !fs.ValidPath(path) {
		http.NotFound(w, r)
		return
	}
	if strings.HasSuffix(path, ".webmanifest") {
		w.Header().Set("Content-Type", "application/manifest+json")
	}
	info, err := fs.Stat(content, path)
	if err != nil || info.IsDir() {
		http.NotFound(w, r)
		return
	}
	data, err := content.ReadFile(path)
	if err != nil {
		http.NotFound(w, r)
		return
	}
	// All file names are stable; force revalidation after an application update.
	w.Header().Set("Cache-Control", "no-cache")
	w.Header().Set("X-Content-Type-Options", "nosniff")
	w.Header().Set("Referrer-Policy", "no-referrer")
	w.Header().Set("X-Frame-Options", "DENY")
	w.Header().Set("Content-Security-Policy", "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; img-src 'self' data: https:; media-src 'self' https:; frame-src 'self' https:; connect-src 'self'; object-src 'none'; base-uri 'none'; form-action 'self'; frame-ancestors 'none'")
	w.Header().Set("Permissions-Policy", "camera=(), microphone=(), geolocation=()")
	http.ServeContent(w, r, path, time.Time{}, bytes.NewReader(data))
}
