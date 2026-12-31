package httpapi

import (
	"context"
	"errors"
	"net/http"
	"net/url"
	"strconv"
	"strings"
	"time"

	"transit/internal/auth"
	"transit/internal/files"
	"transit/internal/preview"
	"transit/internal/sharing"
	"transit/internal/storage"
	"transit/internal/transfer"
)

// servePreview uses the signed viewer and scope, independent of main-site cookies.
func (a *API) servePreview(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Referrer-Policy", "no-referrer")
	query, err := url.ParseQuery(r.URL.RawQuery)
	if err != nil {
		fail(w, 403, "invalid_preview_signature", "invalid or expired preview URL")
		return
	}
	for _, key := range []string{"e", "u", "k", "n", "s"} {
		if len(query[key]) != 1 || query.Get(key) == "" {
			fail(w, 403, "invalid_preview_signature", "invalid or expired preview URL")
			return
		}
	}
	fileID := r.PathValue("id")
	viewerID, userErr := strconv.ParseInt(query.Get("u"), 10, 64)
	expires, expiryErr := strconv.ParseInt(query.Get("e"), 10, 64)
	scope := query.Get("k")
	if userErr != nil || expiryErr != nil || viewerID <= 0 || !storage.ValidID(fileID) ||
		a.preview.Verify(fileID, viewerID, scope, expires, query.Get("n"), query.Get("s")) != nil {
		fail(w, 403, "invalid_preview_signature", "invalid or expired preview URL")
		return
	}
	downLimit, err := a.auth.ActiveDownloadLimit(r.Context(), viewerID)
	if err != nil {
		if errors.Is(err, auth.ErrSession) {
			fail(w, 403, "preview_forbidden", "preview access is no longer available")
		} else {
			serviceError(w, err)
		}
		return
	}
	release, decision := a.protection.AcquireDownload(viewerID)
	if a.protection.Respond(w, r, decision, nil) {
		return
	}
	defer release()
	item, err := a.openPreview(r.Context(), fileID, viewerID, scope)
	if err != nil {
		previewError(w, err)
		return
	}
	defer item.handle.Close()
	if a.streaming != nil {
		releaseScope := a.streaming.Add(item.scope, item.handle)
		defer releaseScope()
		releaseFile := a.streaming.Add(transfer.ScopeFor("file", fileID), item.handle)
		defer releaseFile()
		// A revoke may have completed between opening and registering. Recheck
		// after registration, so either this check or the revoke closes access.
		checked, err := a.openPreview(r.Context(), fileID, viewerID, scope)
		if err != nil {
			previewError(w, err)
			return
		}
		checked.handle.Close()
	}
	if item.risk != "" || !a.preview.Previewable(item.contentType) {
		fail(w, 415, "not_previewable", "this file type is not previewable")
		return
	}
	started := time.Now()
	w.Header().Set("Content-Type", item.contentType)
	w.Header().Set("Content-Disposition", strings.Replace(contentDisposition(item.name), "attachment;", "inline;", 1))
	w.Header().Set("ETag", `"`+item.digest+`"`)
	if a.streaming != nil {
		a.streaming.SyncLimit(viewerID, transfer.DirDownload, downLimit)
	}
	tracker := &responseTracker{ResponseWriter: w, hub: a.streaming, ctx: r.Context(), userID: viewerID}
	http.ServeContent(tracker, r, "", time.Unix(item.updatedAt, 0), item.handle)
	if tracker.status < 300 && r.Method != http.MethodHead && tracker.written > 0 {
		a.auth.RecordPreview(r.Context(), viewerID, a.peer(r), a.peerKey(r), fileID, item.name, item.size, tracker.written, time.Since(started))
	}
}

func (a *API) openPreview(ctx context.Context, fileID string, viewerID int64, scope string) (download, error) {
	switch {
	case scope == previewScopeOwner && a.library != nil:
		item, handle, err := a.library.OpenAny(ctx, viewerID, fileID)
		if err != nil {
			return download{}, err
		}
		if item.ExpiresAt != nil && *item.ExpiresAt <= time.Now().Unix() {
			handle.Close()
			return download{}, sharing.ErrExpired
		}
		return download{fileID: fileID, scope: transfer.ScopeFor(transfer.Owner, strconv.FormatInt(viewerID, 10)),
			name: item.Name, size: item.Size, contentType: item.ContentType, risk: item.Risk, digest: item.SHA256, updatedAt: item.UpdatedAt, handle: handle}, nil
	case scope == previewScopePublic && a.publicArea != nil:
		item, handle, err := a.publicArea.Open(ctx, fileID)
		if err != nil {
			return download{}, err
		}
		return download{fileID: fileID, scope: transfer.ScopeFor(transfer.Public, fileID),
			name: item.Name, size: item.Size, contentType: item.ContentType, risk: item.Risk, digest: item.SHA256, updatedAt: item.UpdatedAt, handle: handle}, nil
	case strings.HasPrefix(scope, "share:") && a.shares != nil:
		shareID, err := strconv.ParseInt(strings.TrimPrefix(scope, "share:"), 10, 64)
		if err != nil || shareID <= 0 {
			return download{}, preview.ErrSignature
		}
		target, handle, err := a.shares.OpenByID(ctx, viewerID, shareID, fileID)
		if err != nil {
			return download{}, err
		}
		item := target.File
		return download{fileID: fileID, scope: transfer.ScopeFor(transfer.Share, strconv.FormatInt(shareID, 10)),
			name: item.Name, size: item.Size, contentType: item.ContentType, risk: item.Risk, digest: item.SHA256, updatedAt: item.UpdatedAt, handle: handle}, nil
	default:
		return download{}, preview.ErrSignature
	}
}

func previewError(w http.ResponseWriter, err error) {
	switch {
	case errors.Is(err, preview.ErrSignature):
		fail(w, 403, "invalid_preview_signature", "invalid or expired preview URL")
	case errors.Is(err, files.ErrNotFound), errors.Is(err, files.ErrGone):
		fileError(w, err)
	default:
		shareError(w, err)
	}
}
