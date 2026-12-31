package httpapi

import (
	"errors"
	"log"
	"net/http"
	"os"
	"strconv"
	"time"

	"transit/internal/auth"
	"transit/internal/guard"
	"transit/internal/preview"
	"transit/internal/sharing"
	"transit/internal/transfer"
)

const (
	previewScopeOwner  = "owner"
	previewScopePublic = "public"
)

// listPublic serves the shared timeline.
func (a *API) listPublic(w http.ResponseWriter, r *http.Request) {
	if _, ok := a.requireUser(w, r); !ok {
		return
	}
	limit := 30
	if raw := r.URL.Query().Get("limit"); raw != "" {
		parsed, err := strconv.Atoi(raw)
		if err != nil || parsed < 1 || parsed > 100 {
			fail(w, 400, "invalid_limit", "limit must be between 1 and 100")
			return
		}
		limit = parsed
	}
	items, next, err := a.publicArea.ListFiltered(r.Context(), r.URL.Query().Get("cursor"), limit, r.URL.Query().Get("kind"))
	if err != nil {
		shareError(w, err)
		return
	}
	var cursor any
	if next != "" {
		cursor = next
	}
	respond(w, 200, map[string]any{"items": items, "next_cursor": cursor})
}

func (a *API) publishFile(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	item, err := a.publicArea.Publish(r.Context(), user.ID, r.PathValue("id"))
	if err != nil {
		shareError(w, err)
		return
	}
	a.notify(user.ID)
	respond(w, 200, item)
}

func (a *API) publishFileAnonymous(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	item, err := a.publicArea.PublishAnonymous(r.Context(), user.ID, r.PathValue("id"))
	if err != nil {
		shareError(w, err)
		return
	}
	a.notify(user.ID)
	respond(w, 200, item)
}

func (a *API) unpublishFile(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	fileID := r.PathValue("id")
	if err := a.publicArea.Unpublish(r.Context(), user.ID, fileID); err != nil {
		shareError(w, err)
		return
	}
	if a.streaming != nil {
		a.streaming.Drop(transfer.ScopeFor(transfer.Public, fileID))
	}
	a.notify(user.ID)
	w.WriteHeader(204)
}

func (a *API) downloadPublic(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	item, handle, err := a.publicArea.Open(r.Context(), r.PathValue("id"))
	if err != nil {
		shareError(w, err)
		return
	}
	started := time.Now()
	written, status := a.serveDownload(w, r, download{
		viewerID:         user.ID,
		downloadLimitBPS: user.DownloadLimitBPS,
		scope:            transfer.ScopeFor(transfer.Public, item.ID),
		fileID:           item.ID,
		name:             item.Name,
		contentType:      item.ContentType,
		digest:           item.SHA256,
		updatedAt:        item.UpdatedAt,
		handle:           handle,
	})
	if status < 300 && r.Method != http.MethodHead {
		a.publicArea.RecordDownloadHit(r.Context(), user.ID, a.peer(r), a.peerKey(r), item, written, time.Since(started), countsAsDownload(r, status))
	}
}

func (a *API) publicMedia(w http.ResponseWriter, r *http.Request) {
	if _, ok := a.requireUser(w, r); !ok {
		return
	}
	item, err := a.publicArea.Get(r.Context(), r.PathValue("id"))
	if err != nil {
		shareError(w, err)
		return
	}
	if item.Risk != "" {
		w.WriteHeader(http.StatusNoContent)
		return
	}
	a.serveMedia(w, r, item.ID, item.Name, item.ContentType)
}

func (a *API) createShare(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	var request struct {
		RequiresCode bool   `json:"requires_code"`
		ExpiresIn    string `json:"expires_in"`
	}
	if !body(w, r, &request) {
		return
	}
	created, err := a.shares.Create(r.Context(), user.ID, r.PathValue("id"), request.RequiresCode, request.ExpiresIn)
	if err != nil {
		shareError(w, err)
		return
	}
	a.notify(user.ID)
	respond(w, http.StatusCreated, created)
}

func (a *API) listShares(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	items, err := a.shares.List(r.Context(), user.ID)
	if err != nil {
		shareError(w, err)
		return
	}
	respond(w, 200, map[string]any{"items": items})
}

func (a *API) revokeShare(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	shareID, err := strconv.ParseInt(r.PathValue("sid"), 10, 64)
	if err != nil || shareID <= 0 {
		fail(w, 400, "invalid_input", "invalid share id")
		return
	}
	if err := a.shares.Revoke(r.Context(), user.ID, shareID); err != nil {
		shareError(w, err)
		return
	}
	// Cancelling a link takes effect immediately: cut whatever is still being
	// read through it, without touching other access paths to the same file.
	if a.streaming != nil {
		a.streaming.Drop(transfer.ScopeFor(transfer.Share, strconv.FormatInt(shareID, 10)))
	}
	a.notify(user.ID)
	w.WriteHeader(204)
}

func (a *API) inspectShare(w http.ResponseWriter, r *http.Request) {
	info, err := a.shares.Inspect(r.Context(), a.viewerID(r), r.PathValue("token"))
	if err != nil {
		shareError(w, err)
		return
	}
	respond(w, 200, info)
}

func (a *API) unlockShare(w http.ResponseWriter, r *http.Request) {
	viewerID := a.viewerID(r)
	if viewerID == 0 {
		fail(w, 401, "unauthenticated", "login required")
		return
	}
	linkToken := r.PathValue("token")
	var request struct {
		Code string `json:"code"`
	}
	if !body(w, r, &request) {
		return
	}
	info, err := a.shares.Inspect(r.Context(), viewerID, linkToken)
	if err != nil {
		shareError(w, err)
		return
	}
	decision, err := a.protection.PickupLock(r.Context(), info.ShareID)
	if err != nil {
		log.Printf("pickup lock check: %v", err)
		fail(w, 500, "internal_error", "internal server error")
		return
	}
	if decision != nil {
		limitDecision(w, decision)
		return
	}
	shareID, err := a.shares.Unlock(r.Context(), viewerID, linkToken, request.Code)
	if errors.Is(err, sharing.ErrCode) {
		ip := guard.ClientIP(r.Context())
		if !ip.IsValid() {
			fail(w, 400, "invalid_code", "invalid pickup code")
			return
		}
		decision, failureErr := a.protection.PickupFailure(r.Context(), guard.Client{IP: ip, UserID: viewerID}, shareID)
		if failureErr != nil {
			log.Printf("pickup failure: %v", failureErr)
		}
		if decision != nil && !decision.Warning {
			limitDecision(w, decision)
			return
		}
		fail(w, 400, "invalid_code", "invalid pickup code")
		return
	}
	if err != nil {
		shareError(w, err)
		return
	}
	respond(w, 200, map[string]any{"unlocked": true, "share_id": shareID})
}

func (a *API) downloadShare(w http.ResponseWriter, r *http.Request) {
	viewer, ok := a.viewer(r)
	if !ok {
		fail(w, 401, "unauthenticated", "login required")
		return
	}
	viewerID := viewer.ID
	target, handle, err := a.shares.Open(r.Context(), viewerID, r.PathValue("token"))
	if err != nil {
		shareError(w, err)
		return
	}
	started := time.Now()
	written, status := a.serveDownload(w, r, download{
		viewerID:         viewerID,
		downloadLimitBPS: viewer.DownloadLimitBPS,
		scope:            transfer.ScopeFor(transfer.Share, strconv.FormatInt(target.ShareID, 10)),
		fileID:           target.File.ID,
		name:             target.File.Name,
		contentType:      target.File.ContentType,
		digest:           target.File.SHA256,
		updatedAt:        target.File.UpdatedAt,
		handle:           handle,
	})
	if status < 300 && r.Method != http.MethodHead {
		a.shares.RecordDownloadHit(r.Context(), viewerID, a.peer(r), a.peerKey(r), target.File, written, time.Since(started), countsAsDownload(r, status))
	}
}

func (a *API) previewOwnFile(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	item, err := a.library.GetAny(r.Context(), user.ID, r.PathValue("id"))
	if err != nil {
		fileError(w, err)
		return
	}
	if item.ExpiresAt != nil && *item.ExpiresAt <= time.Now().Unix() {
		shareError(w, sharing.ErrExpired)
		return
	}
	if item.Risk != "" {
		fail(w, 415, "not_previewable", "this file type is not previewable")
		return
	}
	a.issuePreview(w, item.ID, user.ID, previewScopeOwner, item.ContentType)
}

func (a *API) previewPublicFile(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	item, err := a.publicArea.Get(r.Context(), r.PathValue("id"))
	if err != nil {
		shareError(w, err)
		return
	}
	if item.Risk != "" {
		fail(w, 415, "not_previewable", "this file type is not previewable")
		return
	}
	a.issuePreview(w, item.ID, user.ID, previewScopePublic, item.ContentType)
}

func (a *API) previewShareFile(w http.ResponseWriter, r *http.Request) {
	viewerID := a.viewerID(r)
	if viewerID == 0 {
		fail(w, 401, "unauthenticated", "login required")
		return
	}
	info, err := a.shares.Inspect(r.Context(), viewerID, r.PathValue("token"))
	if err != nil {
		shareError(w, err)
		return
	}
	if !info.Unlocked {
		fail(w, 403, "unlock_required", "this link requires a pickup code")
		return
	}
	if info.Risk != "" {
		fail(w, 415, "not_previewable", "this file type is not previewable")
		return
	}
	a.issuePreview(w, info.FileID, viewerID,
		transfer.ScopeFor(transfer.Share, strconv.FormatInt(info.ShareID, 10)), info.ContentType)
}

func (a *API) issuePreview(w http.ResponseWriter, fileID string, userID int64, scope, contentType string) {
	if !a.preview.Previewable(contentType) {
		fail(w, 415, "not_previewable", "this file type is not previewable")
		return
	}
	link, err := a.preview.Sign(fileID, userID, scope, contentType)
	if err != nil {
		log.Printf("sign preview url: %v", err)
		fail(w, 500, "internal_error", "internal server error")
		return
	}
	respond(w, 200, map[string]any{
		"url":        link,
		"expires_in": int64(a.preview.TTL(contentType).Seconds()),
	})
}

type download struct {
	viewerID         int64
	downloadLimitBPS int64
	fileID           string
	scope            string
	name             string
	size             int64
	contentType      string
	risk             string
	digest           string
	updatedAt        int64
	handle           *os.File
}

// serveDownload streams one file, registering it so a revocation can cut the
// connection midway. It returns what was actually written and the status.
func (a *API) serveDownload(w http.ResponseWriter, r *http.Request, item download) (int64, int) {
	defer item.handle.Close()
	release, decision := a.protection.AcquireDownload(item.viewerID)
	if a.protection.Respond(w, r, decision, nil) {
		return 0, decision.Status
	}
	defer release()
	if a.streaming != nil {
		release := a.streaming.Add(item.scope, item.handle)
		defer release()
		releaseFile := a.streaming.Add(transfer.ScopeFor("file", item.fileID), item.handle)
		defer releaseFile()
	}
	w.Header().Set("Content-Type", item.contentType)
	w.Header().Set("Content-Disposition", contentDisposition(item.name))
	w.Header().Set("ETag", `"`+item.digest+`"`)
	if a.streaming != nil && item.viewerID > 0 {
		a.streaming.SyncLimit(item.viewerID, transfer.DirDownload, item.downloadLimitBPS)
	}
	tracker := &responseTracker{ResponseWriter: w, hub: a.streaming, ctx: r.Context(), userID: item.viewerID}
	http.ServeContent(tracker, r, "", time.Unix(item.updatedAt, 0), item.handle)
	return tracker.written, tracker.status
}

func (a *API) viewer(r *http.Request) (auth.User, bool) {
	value := token(r)
	if value == "" {
		return auth.User{}, false
	}
	user, _, err := a.auth.Authenticate(r.Context(), value)
	if err != nil {
		return auth.User{}, false
	}
	return user, true
}

func (a *API) viewerID(r *http.Request) int64 {
	user, ok := a.viewer(r)
	if !ok {
		return 0
	}
	return user.ID
}

// peer returns the client address, or an empty string when it cannot be parsed.
func (a *API) peer(r *http.Request) string {
	ip := guard.ClientIP(r.Context())
	if !ip.IsValid() {
		return ""
	}
	return ip.String()
}

func (a *API) peerKey(r *http.Request) string {
	ip := guard.ClientIP(r.Context())
	if !ip.IsValid() {
		return ""
	}
	return a.protection.IPKey(ip)
}

func limitDecision(w http.ResponseWriter, decision *guard.Decision) {
	if decision.RetryAfter > 0 {
		w.Header().Set("Retry-After", strconv.Itoa(int(decision.RetryAfter.Seconds()+0.5)))
	}
	fail(w, decision.Status, decision.Code, decision.Message)
}

func shareError(w http.ResponseWriter, err error) {
	switch {
	case errors.Is(err, sharing.ErrNotFound):
		fail(w, 404, "not_found", "resource not found")
	case errors.Is(err, sharing.ErrExpired):
		fail(w, 410, "share_expired", "this link has expired")
	case errors.Is(err, sharing.ErrRevoked):
		fail(w, 410, "share_revoked", "this link has been revoked")
	case errors.Is(err, sharing.ErrGone):
		fail(w, 500, "content_missing", "file content is missing on disk")
	case errors.Is(err, sharing.ErrNotUnlocked):
		fail(w, 403, "unlock_required", "this link requires a pickup code")
	case errors.Is(err, sharing.ErrCode):
		fail(w, 400, "invalid_code", "invalid pickup code")
	case errors.Is(err, sharing.ErrInput):
		fail(w, 400, "invalid_input", err.Error())
	case errors.Is(err, preview.ErrNotPreviewable):
		fail(w, 415, "not_previewable", "this file type is not previewable")
	default:
		log.Printf("sharing operation failed: %v", err)
		fail(w, 500, "internal_error", "internal server error")
	}
}
