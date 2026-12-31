package httpapi

import (
	"errors"
	"log"
	"net/http"
	"strconv"

	"transit/internal/auth"
	"transit/internal/notices"
)

// deleteAccountConfirmation is the phrase the user has to type. It is a fixed
// string so the client can show it verbatim.
const deleteAccountConfirmation = "delete my account"

func (a *API) listNotices(w http.ResponseWriter, r *http.Request) {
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
	items, cursor, err := a.notices.Page(r.Context(), user.ID, r.URL.Query().Get("cursor"), limit)
	if errors.Is(err, notices.ErrCursor) {
		fail(w, 400, "invalid_cursor", "invalid notice cursor")
		return
	}
	if err != nil {
		log.Printf("list notices: %v", err)
		fail(w, 500, "internal_error", "internal server error")
		return
	}
	var next any
	if cursor != "" {
		next = cursor
	}
	respond(w, 200, map[string]any{"items": items, "next_cursor": next})
}

func (a *API) readNotice(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	id, err := strconv.ParseInt(r.PathValue("id"), 10, 64)
	if err != nil || id <= 0 {
		fail(w, 400, "invalid_input", "invalid notice id")
		return
	}
	err = a.notices.MarkRead(r.Context(), user.ID, id)
	switch {
	case errors.Is(err, notices.ErrNotFound):
		fail(w, 404, "notice_not_found", "notice not found")
		return
	case err != nil:
		log.Printf("mark notice read: %v", err)
		fail(w, 500, "internal_error", "internal server error")
		return
	}
	w.WriteHeader(204)
}

// deleteAccount removes the caller's account. It takes effect immediately: live
// transfers are cut, unfinished uploads are discarded and the files are queued
// for disk deletion.
func (a *API) deleteAccount(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	var request struct {
		Password     string `json:"password"`
		Confirmation string `json:"confirmation"`
	}
	if !body(w, r, &request) {
		return
	}
	if request.Confirmation != deleteAccountConfirmation {
		fail(w, 400, "invalid_confirmation", `type "delete my account" to confirm`)
		return
	}
	fileIDs, uploadIDs, err := a.auth.DeleteAccount(r.Context(), user.ID, request.Password)
	if errors.Is(err, auth.ErrCredentials) {
		fail(w, 403, "invalid_password", "password is incorrect")
		return
	}
	if err != nil {
		serviceError(w, err)
		return
	}
	for _, fileID := range fileIDs {
		if a.streaming != nil {
			a.streaming.DropFile(fileID)
		}
	}
	if a.uploads != nil {
		for _, uploadID := range uploadIDs {
			a.uploads.Discard(uploadID)
		}
	}
	a.setCookie(w, "", 0)
	w.WriteHeader(204)
}

func (a *API) readAllNotices(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	if err := a.notices.MarkAllRead(r.Context(), user.ID); err != nil {
		log.Printf("mark all notices read: %v", err)
		fail(w, 500, "internal_error", "internal server error")
		return
	}
	w.WriteHeader(http.StatusNoContent)
}
