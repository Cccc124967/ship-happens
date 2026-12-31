package httpapi

import (
	"errors"
	"log"
	"net/http"
	"strconv"

	"transit/internal/folders"
)

func (a *API) listFolders(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	params := r.URL.Query()
	limit := 50
	if value := params.Get("limit"); value != "" {
		parsed, err := strconv.Atoi(value)
		if err != nil || parsed < 1 || parsed > 100 {
			fail(w, http.StatusBadRequest, "invalid_limit", "limit must be between 1 and 100")
			return
		}
		limit = parsed
	}
	page, err := a.folders.List(r.Context(), user.ID, params.Get("parent_id"), params.Get("cursor"), limit)
	if err != nil {
		folderError(w, err)
		return
	}
	respond(w, http.StatusOK, page)
}

func (a *API) createFolders(w http.ResponseWriter, r *http.Request) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return
	}
	var request struct {
		ParentID string     `json:"parent_id"`
		Paths    [][]string `json:"paths"`
	}
	if !body(w, r, &request) {
		return
	}
	items, err := a.folders.CreatePaths(r.Context(), user.ID, request.ParentID, request.Paths)
	if err != nil {
		folderError(w, err)
		return
	}
	a.notify(user.ID)
	respond(w, http.StatusOK, map[string]any{"items": items})
}

func folderError(w http.ResponseWriter, err error) {
	switch {
	case errors.Is(err, folders.ErrNotFound):
		fail(w, http.StatusNotFound, "folder_not_found", "folder not found")
	case errors.Is(err, folders.ErrInput):
		fail(w, http.StatusBadRequest, "invalid_folder", err.Error())
	default:
		log.Printf("folder operation failed: %v", err)
		fail(w, http.StatusInternalServerError, "internal_error", "internal server error")
	}
}
