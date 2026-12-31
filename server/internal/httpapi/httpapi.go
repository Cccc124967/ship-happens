package httpapi

import (
	"context"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"net/url"
	"os"
	"strconv"
	"strings"
	"time"

	"transit/internal/admin"
	"transit/internal/auth"
	"transit/internal/clipboard"
	"transit/internal/config"
	"transit/internal/events"
	"transit/internal/files"
	"transit/internal/filetype"
	"transit/internal/folders"
	"transit/internal/guard"
	"transit/internal/media"
	"transit/internal/notices"
	"transit/internal/preview"
	"transit/internal/sharing"
	"transit/internal/thumbs"
	"transit/internal/transfer"
	"transit/internal/upload"
	"transit/web"
)

const sessionCookie = "transit_session"

type API struct {
	protection *guard.Guard
	cfg        config.Config
	auth       *auth.Service
	uploads    *upload.Service
	library    *files.Service
	folders    *folders.Service
	publicArea *sharing.Public
	shares     *sharing.Service
	preview    *preview.Service
	streaming  *transfer.Hub
	notices    *notices.Service
	clipboard  *clipboard.Service
	thumbs     *thumbs.Service
	media      *media.Service
	admin      *admin.Server
	events     *events.Hub
	host       string
}

// Deps carries the optional services. A nil service disables its routes, which
// keeps the tests that only exercise the account layer short.
type Deps struct {
	Accounts   *auth.Service
	Protection *guard.Guard
	Uploads    *upload.Service
	Files      *files.Service
	Folders    *folders.Service
	Public     *sharing.Public
	Shares     *sharing.Service
	Preview    *preview.Service
	Streaming  *transfer.Hub
	Notices    *notices.Service
	Clipboard  *clipboard.Service
	Thumbs     *thumbs.Service
	Media      *media.Service
	Admin      *admin.Server
	Events     *events.Hub
}

func New(cfg config.Config, deps Deps) http.Handler {
	origin, _ := url.Parse(cfg.PublicOrigin)
	previewOrigin, _ := url.Parse(cfg.PreviewOrigin)
	service := deps.Accounts
	uploads, library := deps.Uploads, deps.Files
	api := &API{
		cfg:        cfg,
		auth:       service,
		uploads:    uploads,
		library:    library,
		folders:    deps.Folders,
		publicArea: deps.Public,
		shares:     deps.Shares,
		preview:    deps.Preview,
		streaming:  deps.Streaming,
		notices:    deps.Notices,
		clipboard:  deps.Clipboard,
		thumbs:     deps.Thumbs,
		media:      deps.Media,
		admin:      deps.Admin,
		events:     deps.Events,
		host:       strings.ToLower(origin.Hostname()),
		protection: deps.Protection,
	}
	previewMux := http.NewServeMux()
	if deps.Preview != nil {
		previewMux.HandleFunc("GET /p/{id}", api.servePreview)
	}
	previewMux.HandleFunc("/", func(w http.ResponseWriter, r *http.Request) {
		fail(w, 404, "not_found", "resource not found")
	})
	protection := deps.Protection
	mux := http.NewServeMux()
	identify := func(r *http.Request) (int64, error) {
		value := token(r)
		if value == "" {
			return 0, nil
		}
		user, _, err := service.Authenticate(r.Context(), value)
		if errors.Is(err, auth.ErrSession) {
			return 0, nil
		}
		return user.ID, err
	}
	control := func(pattern string, handler http.HandlerFunc) {
		mux.Handle(pattern, protection.ControlHandler(identify, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			if !api.allowRequest(w, r) {
				return
			}
			handler.ServeHTTP(w, r)
		})))
	}
	control("POST /api/v1/register", api.register)
	control("POST /api/v1/login", api.login)
	control("POST /api/v1/password/reset", api.resetPassword)
	control("GET /api/v1/me", api.me)
	control("GET /api/v1/me/stats", api.meStats)
	control("GET /api/v1/limits", api.limits)
	control("POST /api/v1/logout", api.logout)
	control("POST /api/v1/password", api.changePassword)
	control("PUT /api/v1/preferences", api.updatePreferences)
	control("GET /api/v1/sessions", api.sessions)
	control("DELETE /api/v1/sessions/{id}", api.revokeSession)
	control("DELETE /api/v1/sessions", api.revokeOtherSessions)
	control("DELETE /api/v1/account", api.deleteAccount)
	if deps.Notices != nil {
		control("GET /api/v1/notices", api.listNotices)
		control("POST /api/v1/notices/{id}/read", api.readNotice)
		control("POST /api/v1/notices/read-all", api.readAllNotices)
	}
	if deps.Admin != nil {
		api.registerAdminRoutes(control)
	}
	// Upload data paths are deliberately outside ControlHandler: byte traffic
	// must not consume the request budget that protects the control plane.
	data := func(pattern string, handler http.HandlerFunc) {
		mux.Handle(pattern, http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			if !api.allowRequest(w, r) {
				return
			}
			handler.ServeHTTP(w, r)
		}))
	}
	if deps.Events != nil {
		data("GET /api/v1/events", api.serveEvents)
	}
	if uploads != nil {
		data("POST /api/v1/uploads", api.createUpload)
		data("HEAD /api/v1/uploads/{id}", api.headUpload)
		data("PATCH /api/v1/uploads/{id}", api.patchUpload)
		data("DELETE /api/v1/uploads/{id}", api.abortUpload)
	}
	if deps.Folders != nil {
		data("GET /api/v1/folders", api.listFolders)
		control("POST /api/v1/folders", api.createFolders)
	}
	if library != nil {
		data("GET /api/v1/files", api.listFiles)
		data("GET /api/v1/files/{id}", api.getFile)
		data("PATCH /api/v1/files/{id}", api.updateFile)
		data("DELETE /api/v1/files/{id}", api.deleteFile)
		data("GET /api/v1/files/{id}/content", api.downloadFile)
		data("GET /api/v1/files/{id}/thumb", api.fileThumb)
		data("GET /api/v1/files/{id}/media", api.fileMedia)
	}
	if deps.Public != nil {
		data("GET /api/v1/public", api.listPublic)
		data("PUT /api/v1/files/{id}/public", api.publishFile)
		data("PUT /api/v1/files/{id}/public/anonymous", api.publishFileAnonymous)
		data("DELETE /api/v1/files/{id}/public", api.unpublishFile)
		data("GET /api/v1/public/{id}/content", api.downloadPublic)
		data("GET /api/v1/public/{id}/media", api.publicMedia)
	}
	if deps.Shares != nil {
		data("POST /api/v1/files/{id}/shares", api.createShare)
		data("GET /api/v1/shares", api.listShares)
		data("DELETE /api/v1/shares/{sid}", api.revokeShare)
		data("GET /api/v1/s/{token}", api.inspectShare)
		data("POST /api/v1/s/{token}/unlock", api.unlockShare)
		data("GET /api/v1/s/{token}/content", api.downloadShare)
	}
	if deps.Clipboard != nil {
		data("GET /api/v1/clipboard", api.listClips)
		data("POST /api/v1/clipboard", api.createClip)
		data("DELETE /api/v1/clipboard/{id}", api.deleteClip)
	}
	if deps.Preview != nil {
		data("POST /api/v1/files/{id}/preview-url", api.previewOwnFile)
		data("POST /api/v1/public/{id}/preview-url", api.previewPublicFile)
		data("POST /api/v1/s/{token}/preview-url", api.previewShareFile)
	}
	// Only the main host serves the browser application. API misses stay JSON.
	data("GET /{$}", web.ServeHTTP)
	data("GET /s/{token}", web.ServeHTTP)
	data("GET /assets/{path...}", web.ServeHTTP)
	data("GET /sw.js", web.ServeHTTP)
	control("/", func(w http.ResponseWriter, r *http.Request) { fail(w, 404, "not_found", "resource not found") })
	return protection.Middleware(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Cache-Control", "no-store")
		w.Header().Set("X-Content-Type-Options", "nosniff")
		if r.URL.Path == "/healthz" && r.Method == http.MethodGet {
			peer, err := guard.PeerIP(r.RemoteAddr)
			if err != nil || !peer.IsLoopback() {
				fail(w, 403, "forbidden", "local access required")
				return
			}
			w.WriteHeader(http.StatusOK)
			return
		}

		if previewOrigin != nil && strings.EqualFold(hostOnly(r.Host), previewOrigin.Hostname()) {
			previewMux.ServeHTTP(w, r)
			return
		}
		mux.ServeHTTP(w, r)
	}))
}

func token(r *http.Request) string {
	if header := r.Header.Get("Authorization"); header != "" {
		fields := strings.Fields(header)
		if len(fields) == 2 && strings.EqualFold(fields[0], "Bearer") {
			return fields[1]
		}
		return ""
	}
	cookie, err := r.Cookie(sessionCookie)
	if err != nil {
		return ""
	}
	return cookie.Value
}

func body(w http.ResponseWriter, r *http.Request, value any) bool {
	r.Body = http.MaxBytesReader(w, r.Body, 64<<10)
	decoder := json.NewDecoder(r.Body)
	decoder.DisallowUnknownFields()
	if err := decoder.Decode(value); err != nil {
		fail(w, 400, "invalid_json", "invalid JSON request")
		return false
	}
	if err := decoder.Decode(new(any)); err != io.EOF {
		fail(w, 400, "invalid_json", "expected one JSON object")
		return false
	}
	return true
}

func respond(w http.ResponseWriter, status int, value any) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(value)
}

func fail(w http.ResponseWriter, status int, code, message string) {
	respond(w, status, map[string]any{"error": map[string]string{"code": code, "message": message}})
}

func serviceError(w http.ResponseWriter, err error) {
	var (
		frozen *auth.FrozenError
		banned *auth.BannedError
	)
	switch {
	case errors.Is(err, auth.ErrCredentials):
		fail(w, 401, "invalid_credentials", auth.ErrCredentials.Error())
	case errors.Is(err, auth.ErrSession):
		fail(w, 401, "unauthenticated", auth.ErrSession.Error())
	case errors.Is(err, auth.ErrCode):
		fail(w, 400, "invalid_code", auth.ErrCode.Error())
	case errors.Is(err, auth.ErrUsername):
		fail(w, 409, "username_taken", auth.ErrUsername.Error())
	case errors.Is(err, auth.ErrInput):
		fail(w, 400, "invalid_input", err.Error())
	case errors.As(err, &banned):
		fail(w, 403, "account_banned", banned.Error())
	case errors.As(err, &frozen):
		fail(w, 403, "account_frozen", frozen.Error())
	default:
		log.Printf("account operation failed: %v", err)
		fail(w, 500, "internal_error", "internal server error")
	}
}

// setCookie uses a browser session cookie when expires is zero. An empty
// value deletes the cookie regardless of how it was originally issued.
func (a *API) setCookie(w http.ResponseWriter, value string, expires int64) {
	cookie := &http.Cookie{
		Name: sessionCookie, Value: value, Path: "/", HttpOnly: true,
		Secure: a.cfg.CookieSecure, SameSite: http.SameSiteLaxMode,
	}
	switch {
	case value == "":
		cookie.MaxAge = -1
		cookie.Expires = time.Unix(0, 0)
	case expires != 0:
		cookie.Expires = time.Unix(expires, 0)
		cookie.MaxAge = max(0, int(time.Until(cookie.Expires).Seconds()))
	}
	http.SetCookie(w, cookie)
}

func (a *API) register(w http.ResponseWriter, r *http.Request) {
	var request struct {
		Username   string `json:"username"`
		Password   string `json:"password"`
		InviteCode string `json:"invite_code"`
	}
	if !body(w, r, &request) {
		return
	}
	user, err := a.auth.Register(r.Context(), request.Username, request.Password, request.InviteCode)
	if err != nil {
		serviceError(w, err)
		return
	}
	respond(w, 201, user)
}

func (a *API) login(w http.ResponseWriter, r *http.Request) {
	var request struct {
		Username   string `json:"username"`
		Password   string `json:"password"`
		RememberMe *bool  `json:"remember_me"`
	}
	if !body(w, r, &request) {
		return
	}
	login, err := a.auth.Login(r.Context(), request.Username, request.Password, token(r))
	if errors.Is(err, auth.ErrCredentials) && a.protection.FailedLogin(w, r, auth.UsernameKey(request.Username)) {
		return
	}
	if err != nil {
		serviceError(w, err)
		return
	}
	// Keep the cookie behavior of older API clients that omit the field.
	cookieExpires := login.ExpiresAt
	if request.RememberMe != nil && !*request.RememberMe {
		cookieExpires = 0
	}
	for _, kickedID := range login.KickedUsers {
		a.notify(kickedID)
	}
	a.setCookie(w, login.Token, cookieExpires)
	respond(w, 200, login)
}

func (a *API) me(w http.ResponseWriter, r *http.Request) {
	user, _, err := a.auth.Authenticate(r.Context(), token(r))
	if err != nil {
		serviceError(w, err)
		return
	}
	respond(w, 200, user)
}

func (a *API) meStats(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	stats, err := a.auth.Stats(r.Context(), user.ID)
	if err != nil {
		serviceError(w, err)
		return
	}
	respond(w, 200, stats)
}

// updatePreferences stores account-wide switches such as the cover visibility.
func (a *API) updatePreferences(w http.ResponseWriter, r *http.Request) {
	var request struct {
		Thumbnails *bool `json:"thumbnails"`
	}
	if !body(w, r, &request) {
		return
	}
	if request.Thumbnails == nil {
		fail(w, 400, "invalid_input", "nothing to update")
		return
	}
	user, err := a.auth.SetThumbnails(r.Context(), token(r), *request.Thumbnails)
	if err != nil {
		serviceError(w, err)
		return
	}
	a.notify(user.ID)
	respond(w, 200, user)
}

func (a *API) logout(w http.ResponseWriter, r *http.Request) {
	value := token(r)
	if _, _, err := a.auth.Authenticate(r.Context(), value); err != nil {
		serviceError(w, err)
		return
	}
	if err := a.auth.Logout(r.Context(), value); err != nil {
		serviceError(w, err)
		return
	}
	a.setCookie(w, "", 0)
	w.WriteHeader(204)
}

func (a *API) changePassword(w http.ResponseWriter, r *http.Request) {
	var request struct {
		Current string `json:"current_password"`
		New     string `json:"new_password"`
	}
	if !body(w, r, &request) {
		return
	}
	if err := a.auth.ChangePassword(r.Context(), token(r), request.Current, request.New); err != nil {
		if errors.Is(err, auth.ErrCredentials) {
			fail(w, 403, "invalid_password", "current password is incorrect")
			return
		}
		serviceError(w, err)
		return
	}
	w.WriteHeader(204)
}

func (a *API) resetPassword(w http.ResponseWriter, r *http.Request) {
	var request struct {
		Username string `json:"username"`
		Code     string `json:"reset_code"`
		Password string `json:"new_password"`
	}
	if !body(w, r, &request) {
		return
	}
	if err := a.auth.ResetPassword(r.Context(), request.Username, request.Code, request.Password); err != nil {
		serviceError(w, err)
		return
	}
	w.WriteHeader(204)
}

func (a *API) sessions(w http.ResponseWriter, r *http.Request) {
	limit := 50
	if raw := r.URL.Query().Get("limit"); raw != "" {
		parsed, err := strconv.Atoi(raw)
		if err != nil || parsed < 1 || parsed > 100 {
			fail(w, 400, "invalid_limit", "limit must be between 1 and 100")
			return
		}
		limit = parsed
	}
	cursor, err := base64.RawURLEncoding.DecodeString(r.URL.Query().Get("cursor"))
	if err != nil || (len(cursor) != 0 && len(cursor) != 32) {
		fail(w, 400, "invalid_cursor", "invalid cursor")
		return
	}
	items, err := a.auth.Sessions(r.Context(), token(r), string(cursor), limit)
	if err != nil {
		serviceError(w, err)
		return
	}
	var next any
	if len(items) == limit {
		next = base64.RawURLEncoding.EncodeToString([]byte(items[len(items)-1].ID))
	}
	respond(w, 200, map[string]any{"items": items, "next_cursor": next})
}

func (a *API) revokeSession(w http.ResponseWriter, r *http.Request) {
	if err := a.auth.RevokeSession(r.Context(), token(r), r.PathValue("id")); err != nil {
		serviceError(w, err)
		return
	}
	w.WriteHeader(204)
}

func (a *API) revokeOtherSessions(w http.ResponseWriter, r *http.Request) {
	if err := a.auth.RevokeOtherSessions(r.Context(), token(r)); err != nil {
		serviceError(w, err)
		return
	}
	w.WriteHeader(http.StatusNoContent)
}

func (a *API) allowRequest(w http.ResponseWriter, r *http.Request) bool {
	if hostOnly(r.Host) != a.host {
		fail(w, 404, "not_found", "unknown host")
		return false
	}
	// Cookie writes require an exact Origin. Unauthenticated browser writes
	// also reject a supplied foreign Origin to prevent login CSRF.
	unsafe := r.Method != http.MethodGet && r.Method != http.MethodHead && r.Method != http.MethodOptions
	_, hasCookie := r.Cookie(sessionCookie)
	cookieAuth := r.Header.Get("Authorization") == "" && hasCookie == nil
	if unsafe && ((cookieAuth && r.Header.Get("Origin") != a.cfg.PublicOrigin) ||
		(r.Header.Get("Origin") != "" && r.Header.Get("Origin") != a.cfg.PublicOrigin)) {
		fail(w, 403, "invalid_origin", "request origin does not match the public origin")
		return false
	}
	return true
}

// hostOnly returns the lowercase hostname of a Host header value or URL host,
// without the port and without IPv6 brackets. A reverse proxy normally forwards
// `$host` (no port) while the browser's Origin carries the port it used, so both
// sides are compared by hostname only.
func hostOnly(value string) string {
	host := strings.ToLower(value)
	if name, _, err := net.SplitHostPort(host); err == nil {
		return name
	}
	return strings.TrimSuffix(strings.TrimPrefix(host, "["), "]")
}

func (a *API) requireUser(w http.ResponseWriter, r *http.Request) (auth.User, bool) {
	user, _, err := a.auth.Authenticate(r.Context(), token(r))
	if err != nil {
		serviceError(w, err)
		return auth.User{}, false
	}
	return user, true
}

// notify wakes the other devices of the account after a visible change.
func (a *API) notify(userID int64) {
	if a.events != nil && userID > 0 {
		a.events.Publish(userID)
	}
}

// serveEvents streams account changes as Server-Sent Events. The payload is
// empty on purpose: a client that receives anything refreshes its current view,
// which is always correct and keeps this endpoint small.
func (a *API) serveEvents(w http.ResponseWriter, r *http.Request) {
	if a.events == nil {
		fail(w, 503, "unavailable", "event stream is not available")
		return
	}
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	stream, cancel, ok := a.events.Subscribe(user.ID)
	if !ok {
		fail(w, 429, "stream_concurrency", "too many event streams")
		return
	}
	defer cancel()

	w.Header().Set("Content-Type", "text/event-stream")
	w.Header().Set("Cache-Control", "no-store")
	w.Header().Set("X-Accel-Buffering", "no")
	w.WriteHeader(http.StatusOK)
	writer := http.NewResponseController(w)
	if _, err := io.WriteString(w, "event: resync\ndata: {}\n\n"); err != nil {
		return
	}
	if err := writer.Flush(); err != nil {
		return
	}
	heartbeat := time.NewTicker(25 * time.Second)
	defer heartbeat.Stop()
	for {
		select {
		case <-r.Context().Done():
			return
		case <-a.events.Done():
			return
		case <-heartbeat.C:
			if _, err := io.WriteString(w, ": ping\n\n"); err != nil {
				return
			}
		case <-stream:
			if _, err := io.WriteString(w, "event: change\ndata: {}\n\n"); err != nil {
				return
			}
		}
		if err := writer.Flush(); err != nil {
			return
		}
	}
}

func (a *API) createUpload(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	var request upload.CreateRequest
	if !body(w, r, &request) {
		return
	}
	created, err := a.uploads.Create(r.Context(), user.ID, request)
	if err != nil {
		uploadError(w, err)
		return
	}
	w.Header().Set("Location", "/api/v1/uploads/"+created.ID)
	w.Header().Set("Upload-Offset", "0")
	w.Header().Set("Upload-Length", strconv.FormatInt(created.Size, 10))
	respond(w, 201, created)
}

func (a *API) headUpload(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	current, err := a.uploads.Get(r.Context(), user.ID, r.PathValue("id"))
	if err != nil {
		uploadError(w, err)
		return
	}
	w.Header().Set("Upload-Offset", strconv.FormatInt(current.Received, 10))
	w.Header().Set("Upload-Length", strconv.FormatInt(current.Size, 10))
	w.WriteHeader(http.StatusOK)
}

func (a *API) patchUpload(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	raw := r.Header.Get("Upload-Offset")
	offset, err := strconv.ParseInt(raw, 10, 64)
	if raw == "" || err != nil || offset < 0 {
		fail(w, 400, "invalid_offset", "Upload-Offset must be a non-negative integer")
		return
	}
	var reader io.Reader = r.Body
	if a.streaming != nil {
		reader = a.streaming.LimitReader(r.Context(), user.ID, user.UploadLimitBPS, r.Body)
	}
	result, err := a.uploads.Write(r.Context(), user.ID, r.PathValue("id"), offset, reader)
	if err != nil {
		uploadError(w, err)
		return
	}
	w.Header().Set("Upload-Offset", strconv.FormatInt(result.Received, 10))
	if result.Completed {
		w.Header().Set("X-File-Id", result.FileID)
		a.auth.RecordUploadTransfer(r.Context(), user.ID, a.peer(r), a.peerKey(r),
			result.FileID, result.Upload.Name, result.Upload.Size)
		a.notify(user.ID)
	}
	w.WriteHeader(204)
}

func (a *API) abortUpload(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	if err := a.uploads.Abort(r.Context(), user.ID, r.PathValue("id")); err != nil {
		uploadError(w, err)
		return
	}
	w.WriteHeader(204)
}

func uploadError(w http.ResponseWriter, err error) {
	var decision *guard.Decision
	switch {
	case errors.Is(err, folders.ErrNotFound), errors.Is(err, folders.ErrInput):
		folderError(w, err)
	case errors.As(err, &decision):
		limitDecision(w, decision)
	case errors.Is(err, upload.ErrNotFound):
		fail(w, 404, "upload_not_found", "upload session not found")
	case errors.Is(err, upload.ErrOffset):
		fail(w, 409, "upload_offset_mismatch", err.Error())
	case errors.Is(err, upload.ErrQuota):
		fail(w, 403, "quota_exceeded", "account quota would be exceeded")
	case errors.Is(err, upload.ErrSpace):
		fail(w, 507, "insufficient_storage", "server is out of free space")
	case errors.Is(err, upload.ErrTooLarge):
		fail(w, 413, "file_too_large", err.Error())
	case errors.Is(err, upload.ErrInput):
		fail(w, 400, "invalid_input", err.Error())
	default:
		log.Printf("upload operation failed: %v", err)
		fail(w, 500, "internal_error", "internal server error")
	}
}

func (a *API) listFiles(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	limit := 50
	if raw := r.URL.Query().Get("limit"); raw != "" {
		parsed, err := strconv.Atoi(raw)
		if err != nil || parsed < 1 || parsed > 100 {
			fail(w, 400, "invalid_limit", "limit must be between 1 and 100")
			return
		}
		limit = parsed
	}
	params := r.URL.Query()
	items, next, err := a.library.ListFiltered(r.Context(), user.ID, params.Get("cursor"), limit, params.Get("sort"), params.Get("folder_id"), params.Get("kind"))
	if err != nil {
		fileError(w, err)
		return
	}
	var cursor any
	if next != "" {
		cursor = next
	}
	respond(w, 200, map[string]any{"items": items, "next_cursor": cursor})
}

func (a *API) getFile(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	item, err := a.library.Get(r.Context(), user.ID, r.PathValue("id"))
	if err != nil {
		fileError(w, err)
		return
	}
	respond(w, 200, item)
}

func (a *API) updateFile(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	var request struct {
		Name      *string `json:"name"`
		Retention *string `json:"retention"`
	}
	if !body(w, r, &request) {
		return
	}
	item, err := a.library.Update(r.Context(), user.ID, r.PathValue("id"), request.Name, request.Retention)
	if err != nil {
		fileError(w, err)
		return
	}
	a.notify(user.ID)
	respond(w, 200, item)
}

func (a *API) deleteFile(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	if err := a.library.Delete(r.Context(), user.ID, r.PathValue("id")); err != nil {
		fileError(w, err)
		return
	}
	if a.streaming != nil {
		a.streaming.DropFile(r.PathValue("id"))
	}
	a.notify(user.ID)
	w.WriteHeader(204)
}

func (a *API) downloadFile(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	item, handle, err := a.library.Open(r.Context(), user.ID, r.PathValue("id"))
	if err != nil {
		fileError(w, err)
		return
	}
	started := time.Now()
	written, status := a.serveDownload(w, r, download{
		viewerID:         user.ID,
		downloadLimitBPS: user.DownloadLimitBPS,
		scope:            transfer.ScopeFor(transfer.Owner, strconv.FormatInt(user.ID, 10)),
		fileID:           item.ID,
		name:             item.Name,
		contentType:      item.ContentType,
		digest:           item.SHA256,
		updatedAt:        item.UpdatedAt,
		handle:           handle,
	})
	// Cache revalidations and unsatisfiable ranges are not downloads.
	if status >= 300 || r.Method == http.MethodHead {
		return
	}
	a.library.RecordDownloadHit(r.Context(), user.ID, a.peer(r), a.peerKey(r), item,
		written, time.Since(started), countsAsDownload(r, status))
}

// thumbable reports the types ffmpeg can turn into a still frame. SVG and PDF
// keep their own renderers/badges. Checking kind lets legacy octet-stream media
// files generate thumbnails too.
func thumbable(name, contentType, kind string) bool {
	ext := filetype.Extension(name)
	if ext == "svg" || ext == "svgz" || strings.HasPrefix(strings.ToLower(contentType), "image/svg+xml") {
		return false
	}
	return strings.HasPrefix(contentType, "image/") ||
		strings.HasPrefix(contentType, "video/") ||
		strings.HasPrefix(contentType, "audio/") ||
		kind == filetype.Image || kind == filetype.Video || kind == filetype.Audio
}

// fileThumb serves the cached frame. A miss is 204, never 404: the guard counts
// 404 responses as scanning and the card simply falls back to its badge.
func (a *API) fileThumb(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	item, err := a.library.Get(r.Context(), user.ID, r.PathValue("id"))
	if err != nil {
		fileError(w, err)
		return
	}
	// The account-wide privacy switch wins over everything else: no new covers
	// are rendered and cached ones are no longer served.
	if !user.Thumbnails {
		w.WriteHeader(http.StatusNoContent)
		return
	}
	if item.Risk != "" || a.thumbs == nil || !thumbable(item.Name, item.ContentType, item.Kind) {
		w.WriteHeader(http.StatusNoContent)
		return
	}
	path, err := a.thumbs.Thumb(r.Context(), item.ID, item.ContentType)
	if err != nil {
		w.WriteHeader(http.StatusNoContent)
		return
	}
	handle, err := os.Open(path)
	if err != nil {
		w.WriteHeader(http.StatusNoContent)
		return
	}
	defer handle.Close()
	info, err := handle.Stat()
	if err != nil {
		w.WriteHeader(http.StatusNoContent)
		return
	}
	w.Header().Set("Cache-Control", "private, max-age=31536000, immutable")
	http.ServeContent(w, r, item.ID+".jpg", info.ModTime(), handle)
}

// fileMedia serves normalized audio/video/image metadata extracted on demand by
// ffprobe and cached in SQLite. Non-media or unprobeable files return 204
// instead of 404 so the guard never treats normal inspections as scanning.
func (a *API) fileMedia(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	item, err := a.library.Get(r.Context(), user.ID, r.PathValue("id"))
	if err != nil {
		fileError(w, err)
		return
	}
	if item.Risk != "" {
		w.WriteHeader(http.StatusNoContent)
		return
	}
	a.serveMedia(w, r, item.ID, item.Name, item.ContentType)
}

func (a *API) serveMedia(w http.ResponseWriter, r *http.Request, id, name, contentType string) {
	if a.media == nil || !media.Probeable(name, contentType) {
		w.WriteHeader(http.StatusNoContent)
		return
	}
	payload, err := a.media.Probe(r.Context(), id, name, contentType)
	if err != nil {
		w.WriteHeader(http.StatusNoContent)
		return
	}
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.Header().Set("Cache-Control", "private, max-age=31536000, immutable")
	w.Header().Set("Content-Length", strconv.Itoa(len(payload)))
	w.WriteHeader(http.StatusOK)
	if r.Method != http.MethodHead {
		_, _ = w.Write(payload)
	}
}

// responseTracker counts bytes actually written so a download can be recorded
// with its real size even when Range chunks were served.
type responseTracker struct {
	http.ResponseWriter
	status  int
	written int64
	hub     *transfer.Hub
	ctx     context.Context
	userID  int64
}

func (t *responseTracker) WriteHeader(status int) {
	t.status = status
	t.ResponseWriter.WriteHeader(status)
}

func (t *responseTracker) Write(data []byte) (int, error) {
	if t.status == 0 {
		t.status = 200
	}
	if t.hub == nil || t.userID <= 0 {
		written, err := t.ResponseWriter.Write(data)
		t.written += int64(written)
		return written, err
	}
	total := 0
	for len(data) > 0 {
		chunk := t.hub.PaceChunk(t.userID, transfer.DirDownload)
		if chunk <= 0 {
			n, err := t.ResponseWriter.Write(data)
			t.written += int64(n)
			total += n
			return total, err
		}
		step := len(data)
		if step > chunk {
			step = chunk
		}
		if err := t.hub.Wait(t.ctx, t.userID, transfer.DirDownload, step); err != nil {
			return total, err
		}
		n, err := t.ResponseWriter.Write(data[:step])
		t.written += int64(n)
		total += n
		if err != nil {
			return total, err
		}
		data = data[step:]
	}
	return total, nil
}

// contentDisposition always forces a download. The ASCII fallback keeps
// non-ASCII names readable enough while filename* carries the exact bytes.
func contentDisposition(name string) string {
	var fallback strings.Builder
	for _, character := range name {
		if character < 0x20 || character > 0x7e || character == '"' || character == '\\' {
			fallback.WriteByte('_')
			continue
		}
		fallback.WriteRune(character)
	}
	return `attachment; filename="` + fallback.String() + `"; filename*=UTF-8''` + encodeRFC5987(name)
}

func encodeRFC5987(value string) string {
	var builder strings.Builder
	for _, character := range []byte(value) {
		if (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') ||
			(character >= '0' && character <= '9') || character == '-' || character == '.' ||
			character == '_' || character == '~' {
			builder.WriteByte(character)
			continue
		}
		fmt.Fprintf(&builder, "%%%02X", character)
	}
	return builder.String()
}

func fileError(w http.ResponseWriter, err error) {
	switch {
	case errors.Is(err, folders.ErrNotFound), errors.Is(err, folders.ErrInput):
		folderError(w, err)
	case errors.Is(err, files.ErrNotFound):
		fail(w, 404, "file_not_found", "file not found")
	case errors.Is(err, files.ErrGone):
		fail(w, 500, "content_missing", "file content is missing on disk")
	case errors.Is(err, files.ErrInput):
		fail(w, 400, "invalid_input", err.Error())
	default:
		log.Printf("file operation failed: %v", err)
		fail(w, 500, "internal_error", "internal server error")
	}
}

func (a *API) listClips(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	limit := 50
	if raw := r.URL.Query().Get("limit"); raw != "" {
		parsed, err := strconv.Atoi(raw)
		if err != nil || parsed < 1 || parsed > 100 {
			fail(w, 400, "invalid_limit", "limit must be between 1 and 100")
			return
		}
		limit = parsed
	}
	items, next, err := a.clipboard.List(r.Context(), user.ID, r.URL.Query().Get("cursor"), limit)
	if err != nil {
		clipError(w, err)
		return
	}
	var cursor any
	if next != "" {
		cursor = next
	}
	respond(w, 200, map[string]any{"items": items, "next_cursor": cursor})
}

func (a *API) createClip(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	var request struct {
		Content   string `json:"content"`
		Retention string `json:"retention"`
		ExpiresIn string `json:"expires_in"`
	}
	if !body(w, r, &request) {
		return
	}
	entry, err := a.clipboard.CreateWithRetention(r.Context(), user.ID, request.Content, request.Retention, request.ExpiresIn)
	if err != nil {
		clipError(w, err)
		return
	}
	a.notify(user.ID)
	respond(w, 201, entry)
}

func (a *API) deleteClip(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	if err := a.clipboard.Delete(r.Context(), user.ID, r.PathValue("id")); err != nil {
		clipError(w, err)
		return
	}
	a.notify(user.ID)
	w.WriteHeader(204)
}

func clipError(w http.ResponseWriter, err error) {
	switch {
	case errors.Is(err, clipboard.ErrNotFound):
		fail(w, 404, "clip_not_found", "clipboard entry not found")
	case errors.Is(err, clipboard.ErrInput):
		fail(w, 400, "invalid_input", err.Error())
	default:
		log.Printf("clipboard operation failed: %v", err)
		fail(w, 500, "internal_error", "internal server error")
	}
}

// limits exposes only the UI constraints, never secrets or deployment paths.
func (a *API) limits(w http.ResponseWriter, r *http.Request) {
	if _, ok := a.requireUser(w, r); !ok {
		return
	}
	respond(w, http.StatusOK, map[string]any{
		"max_file_size":             int64(a.cfg.Transfer.MaxFileSize),
		"retention_default_seconds": int64(a.cfg.Retention.Default.Seconds()),
		"retention_max_seconds":     int64(a.cfg.Retention.Max.Seconds()),
		"share_max_expiry_seconds":  int64(a.cfg.Share.MaxExpiry.Seconds()),
		"clipboard_retention":       true,
	})
}

// countsAsDownload returns true for full downloads (200) and initial Range
// chunks starting at byte 0 (e.g. "bytes=0-..." from clients or players).
// Mid-file Range seeks/resumes count only toward download_bytes, not download_count.
func countsAsDownload(r *http.Request, status int) bool {
	if status == http.StatusOK {
		return true
	}
	if status != http.StatusPartialContent {
		return false
	}
	rng := strings.TrimSpace(r.Header.Get("Range"))
	if len(rng) < 6 || !strings.EqualFold(rng[:6], "bytes=") {
		return false
	}
	spec := strings.TrimSpace(rng[6:])
	return strings.HasPrefix(spec, "0-")
}
