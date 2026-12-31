//go:build linux

package httpapi

import (
	"encoding/json"
	"errors"
	"io"
	"log"
	"net/http"
	"strconv"
	"strings"

	"transit/internal/admin"
	"transit/internal/auth"
)

// registerAdminRoutes exposes account governance, code issuance, rate limits,
// IP bans, notices, and audit logs. Cross-account file inspection/deletion,
// account deletion, and host disk maintenance stay strictly on host transitctl.
func (a *API) registerAdminRoutes(control func(string, http.HandlerFunc)) {
	control("GET /api/v1/admin/overview", a.adminOverview)
	control("GET /api/v1/admin/traffic", a.adminTraffic)
	control("GET /api/v1/admin/system", a.adminSystem)
	control("GET /api/v1/admin/config", a.adminConfig)
	control("GET /api/v1/admin/users", a.adminListUsers)
	control("GET /api/v1/admin/users/{id}", a.adminGetUser)
	control("PATCH /api/v1/admin/users/{id}/quota", a.adminSetQuota)
	control("PATCH /api/v1/admin/users/{id}/rate-limit", a.adminSetRateLimit)
	control("PATCH /api/v1/admin/users/{id}/role", a.adminSetRole)
	control("POST /api/v1/admin/users/{id}/freeze", a.adminFreezeUser)
	control("POST /api/v1/admin/users/{id}/unfreeze", a.adminUnfreezeUser)
	control("POST /api/v1/admin/users/{id}/ban", a.adminBanUser)
	control("POST /api/v1/admin/users/{id}/unban", a.adminUnbanUser)
	control("POST /api/v1/admin/users/{id}/reset-code", a.adminResetCode)
	control("POST /api/v1/admin/users/{id}/revoke-sessions", a.adminRevokeSessions)
	control("POST /api/v1/admin/users/{id}/notice", a.adminSendNotice)
	control("POST /api/v1/admin/notices/broadcast", a.adminBroadcastNotice)
	control("GET /api/v1/admin/invites", a.adminListInvites)
	control("POST /api/v1/admin/invites", a.adminCreateInvite)
	control("DELETE /api/v1/admin/invites/{id}", a.adminRevokeInvite)
	control("GET /api/v1/admin/codes", a.adminListCodes)
	control("DELETE /api/v1/admin/reset-codes/{id}", a.adminRevokeResetCode)
	control("GET /api/v1/admin/ips", a.adminListIPs)
	control("POST /api/v1/admin/ips/ban", a.adminBanIP)
	control("POST /api/v1/admin/ips/unban", a.adminUnbanIP)
	control("GET /api/v1/admin/audit", a.adminListAudit)
}

func (a *API) requireAdmin(w http.ResponseWriter, r *http.Request) (auth.User, bool) {
	user, ok := a.requireUser(w, r)
	if !ok {
		return auth.User{}, false
	}
	if user.Role != "admin" {
		fail(w, 403, "forbidden", "administrator privileges required")
		return auth.User{}, false
	}
	return user, true
}

func adminActor(user auth.User) string {
	return "admin:" + user.Username
}

func parsePositiveID(w http.ResponseWriter, raw, label string) (int64, bool) {
	id, err := strconv.ParseInt(raw, 10, 64)
	if err != nil || id <= 0 {
		fail(w, 400, "invalid_input", "invalid "+label)
		return 0, false
	}
	return id, true
}

func parseAdminLimit(w http.ResponseWriter, r *http.Request, defaultLimit int) (int, bool) {
	raw := strings.TrimSpace(r.URL.Query().Get("limit"))
	if raw == "" {
		return defaultLimit, true
	}
	parsed, err := strconv.Atoi(raw)
	if err != nil || parsed < 1 || parsed > 100 {
		fail(w, 400, "invalid_limit", "limit must be between 1 and 100")
		return 0, false
	}
	return parsed, true
}

func optionalBody(w http.ResponseWriter, r *http.Request, value any) bool {
	if r.Body == nil {
		return true
	}
	r.Body = http.MaxBytesReader(w, r.Body, 64<<10)
	decoder := json.NewDecoder(r.Body)
	decoder.DisallowUnknownFields()
	if err := decoder.Decode(value); err != nil {
		if errors.Is(err, io.EOF) {
			return true
		}
		fail(w, 400, "invalid_json", "invalid JSON request")
		return false
	}
	if err := decoder.Decode(new(any)); err != io.EOF {
		fail(w, 400, "invalid_json", "expected one JSON object")
		return false
	}
	return true
}

func adminError(w http.ResponseWriter, err error) {
	switch {
	case errors.Is(err, admin.ErrNotFound):
		fail(w, 404, "not_found", "resource not found")
	case errors.Is(err, admin.ErrInput):
		fail(w, 400, "invalid_input", err.Error())
	case errors.Is(err, admin.ErrForbidden):
		fail(w, 403, "forbidden", err.Error())
	case errors.Is(err, admin.ErrConflict):
		fail(w, 409, "conflict", err.Error())
	case errors.Is(err, admin.ErrUnavailable):
		fail(w, 503, "unavailable", err.Error())
	default:
		log.Printf("admin operation failed: %v", err)
		fail(w, 500, "internal_error", "internal server error")
	}
}

func (a *API) adminOverview(w http.ResponseWriter, r *http.Request) {
	if _, ok := a.requireAdmin(w, r); !ok {
		return
	}
	overview, err := a.admin.Overview(r.Context())
	if err != nil {
		adminError(w, err)
		return
	}
	respond(w, 200, overview)
}

func (a *API) adminConfig(w http.ResponseWriter, r *http.Request) {
	if _, ok := a.requireAdmin(w, r); !ok {
		return
	}
	respond(w, 200, a.admin.ConfigView())
}

func (a *API) adminListUsers(w http.ResponseWriter, r *http.Request) {
	if _, ok := a.requireAdmin(w, r); !ok {
		return
	}
	limit, ok := parseAdminLimit(w, r, 50)
	if !ok {
		return
	}
	q := r.URL.Query()
	items, next, err := a.admin.ListUsers(r.Context(), admin.UserFilter{
		Query:    q.Get("q"),
		Status:   q.Get("status"),
		Role:     q.Get("role"),
		Inactive: q.Get("inactive"),
		Sort:     q.Get("sort"),
		Cursor:   q.Get("cursor"),
		Limit:    limit,
	})
	if err != nil {
		adminError(w, err)
		return
	}
	var cursor any
	if next != "" {
		cursor = next
	}
	respond(w, 200, map[string]any{"items": items, "next_cursor": cursor})
}

func (a *API) adminGetUser(w http.ResponseWriter, r *http.Request) {
	if _, ok := a.requireAdmin(w, r); !ok {
		return
	}
	targetID, ok := parsePositiveID(w, r.PathValue("id"), "user id")
	if !ok {
		return
	}
	view, err := a.admin.GetUserByID(r.Context(), targetID)
	if err != nil {
		adminError(w, err)
		return
	}
	respond(w, 200, view)
}

func (a *API) adminSetQuota(w http.ResponseWriter, r *http.Request) {
	actor, ok := a.requireAdmin(w, r)
	if !ok {
		return
	}
	targetID, ok := parsePositiveID(w, r.PathValue("id"), "user id")
	if !ok {
		return
	}
	var request struct {
		QuotaBytes *int64 `json:"quota_bytes"`
		Reason     string `json:"reason"`
		Notify     *bool  `json:"notify"`
	}
	if !body(w, r, &request) {
		return
	}
	if request.QuotaBytes == nil {
		fail(w, 400, "invalid_input", "quota_bytes is required")
		return
	}
	notify := true
	if request.Notify != nil {
		notify = *request.Notify
	}
	view, err := a.admin.SetUserQuota(r.Context(), adminActor(actor), targetID, *request.QuotaBytes, request.Reason, notify)
	if err != nil {
		adminError(w, err)
		return
	}
	respond(w, 200, view)
}

func (a *API) adminSetRateLimit(w http.ResponseWriter, r *http.Request) {
	actor, ok := a.requireAdmin(w, r)
	if !ok {
		return
	}
	targetID, ok := parsePositiveID(w, r.PathValue("id"), "user id")
	if !ok {
		return
	}
	var request struct {
		UploadLimitBPS   *int64 `json:"upload_limit_bps"`
		DownloadLimitBPS *int64 `json:"download_limit_bps"`
		Reason           string `json:"reason"`
		Notify           *bool  `json:"notify"`
	}
	if !body(w, r, &request) {
		return
	}
	if request.UploadLimitBPS == nil && request.DownloadLimitBPS == nil {
		fail(w, 400, "invalid_input", "upload_limit_bps or download_limit_bps is required")
		return
	}
	current, err := a.admin.GetUserByID(r.Context(), targetID)
	if err != nil {
		adminError(w, err)
		return
	}
	up := current.UploadLimitBPS
	down := current.DownloadLimitBPS
	if request.UploadLimitBPS != nil {
		up = *request.UploadLimitBPS
	}
	if request.DownloadLimitBPS != nil {
		down = *request.DownloadLimitBPS
	}
	notify := true
	if request.Notify != nil {
		notify = *request.Notify
	}
	view, err := a.admin.SetUserRateLimit(r.Context(), adminActor(actor), targetID, up, down, request.Reason, notify)
	if err != nil {
		adminError(w, err)
		return
	}
	respond(w, 200, view)
}

func (a *API) adminSetRole(w http.ResponseWriter, r *http.Request) {
	actor, ok := a.requireAdmin(w, r)
	if !ok {
		return
	}
	targetID, ok := parsePositiveID(w, r.PathValue("id"), "user id")
	if !ok {
		return
	}
	var request struct {
		Role   string `json:"role"`
		Reason string `json:"reason"`
	}
	if !body(w, r, &request) {
		return
	}
	view, err := a.admin.SetUserRole(r.Context(), adminActor(actor), actor.ID, targetID, request.Role, request.Reason)
	if err != nil {
		adminError(w, err)
		return
	}
	respond(w, 200, view)
}

func (a *API) adminFreezeUser(w http.ResponseWriter, r *http.Request) {
	actor, ok := a.requireAdmin(w, r)
	if !ok {
		return
	}
	targetID, ok := parsePositiveID(w, r.PathValue("id"), "user id")
	if !ok {
		return
	}
	var request struct {
		Reason string `json:"reason"`
	}
	if !body(w, r, &request) {
		return
	}
	view, err := a.admin.FreezeUser(r.Context(), adminActor(actor), actor.ID, targetID, request.Reason)
	if err != nil {
		adminError(w, err)
		return
	}
	respond(w, 200, view)
}

func (a *API) adminUnfreezeUser(w http.ResponseWriter, r *http.Request) {
	actor, ok := a.requireAdmin(w, r)
	if !ok {
		return
	}
	targetID, ok := parsePositiveID(w, r.PathValue("id"), "user id")
	if !ok {
		return
	}
	var request struct {
		Reason string `json:"reason"`
	}
	if !optionalBody(w, r, &request) {
		return
	}
	view, err := a.admin.UnfreezeUser(r.Context(), adminActor(actor), targetID, request.Reason)
	if err != nil {
		adminError(w, err)
		return
	}
	respond(w, 200, view)
}

func (a *API) adminBanUser(w http.ResponseWriter, r *http.Request) {
	actor, ok := a.requireAdmin(w, r)
	if !ok {
		return
	}
	targetID, ok := parsePositiveID(w, r.PathValue("id"), "user id")
	if !ok {
		return
	}
	var request struct {
		Reason string `json:"reason"`
	}
	if !body(w, r, &request) {
		return
	}
	view, err := a.admin.BanUser(r.Context(), adminActor(actor), actor.ID, targetID, request.Reason)
	if err != nil {
		adminError(w, err)
		return
	}
	respond(w, 200, view)
}

func (a *API) adminUnbanUser(w http.ResponseWriter, r *http.Request) {
	actor, ok := a.requireAdmin(w, r)
	if !ok {
		return
	}
	targetID, ok := parsePositiveID(w, r.PathValue("id"), "user id")
	if !ok {
		return
	}
	var request struct {
		Reason string `json:"reason"`
	}
	if !optionalBody(w, r, &request) {
		return
	}
	view, err := a.admin.UnbanUser(r.Context(), adminActor(actor), targetID, request.Reason)
	if err != nil {
		adminError(w, err)
		return
	}
	respond(w, 200, view)
}

func (a *API) adminResetCode(w http.ResponseWriter, r *http.Request) {
	actor, ok := a.requireAdmin(w, r)
	if !ok {
		return
	}
	targetID, ok := parsePositiveID(w, r.PathValue("id"), "user id")
	if !ok {
		return
	}
	var request struct {
		Reason string `json:"reason"`
	}
	if !optionalBody(w, r, &request) {
		return
	}
	result, err := a.admin.IssueResetCode(r.Context(), adminActor(actor), targetID, request.Reason)
	if err != nil {
		adminError(w, err)
		return
	}
	respond(w, 201, result)
}

func (a *API) adminRevokeSessions(w http.ResponseWriter, r *http.Request) {
	actor, ok := a.requireAdmin(w, r)
	if !ok {
		return
	}
	targetID, ok := parsePositiveID(w, r.PathValue("id"), "user id")
	if !ok {
		return
	}
	var request struct {
		Reason string `json:"reason"`
	}
	if !optionalBody(w, r, &request) {
		return
	}
	revoked, err := a.admin.RevokeUserSessions(r.Context(), adminActor(actor), actor.ID, targetID, request.Reason)
	if err != nil {
		adminError(w, err)
		return
	}
	respond(w, 200, map[string]any{"revoked": revoked})
}

func (a *API) adminSendNotice(w http.ResponseWriter, r *http.Request) {
	actor, ok := a.requireAdmin(w, r)
	if !ok {
		return
	}
	targetID, ok := parsePositiveID(w, r.PathValue("id"), "user id")
	if !ok {
		return
	}
	var request struct {
		Message string `json:"message"`
	}
	if !body(w, r, &request) {
		return
	}
	noticeID, err := a.admin.SendNotice(r.Context(), adminActor(actor), targetID, request.Message)
	if err != nil {
		adminError(w, err)
		return
	}
	respond(w, 201, map[string]any{"id": noticeID})
}

func (a *API) adminBroadcastNotice(w http.ResponseWriter, r *http.Request) {
	actor, ok := a.requireAdmin(w, r)
	if !ok {
		return
	}
	var request struct {
		Message string `json:"message"`
	}
	if !body(w, r, &request) {
		return
	}
	sent, err := a.admin.BroadcastNotice(r.Context(), adminActor(actor), request.Message)
	if err != nil {
		adminError(w, err)
		return
	}
	respond(w, 201, map[string]any{"recipients": sent})
}

func (a *API) adminListInvites(w http.ResponseWriter, r *http.Request) {
	if _, ok := a.requireAdmin(w, r); !ok {
		return
	}
	limit, ok := parseAdminLimit(w, r, 50)
	if !ok {
		return
	}
	items, err := a.admin.ListInvites(r.Context(), r.URL.Query().Get("status"), limit)
	if err != nil {
		adminError(w, err)
		return
	}
	respond(w, 200, map[string]any{"items": items})
}

func (a *API) adminCreateInvite(w http.ResponseWriter, r *http.Request) {
	actor, ok := a.requireAdmin(w, r)
	if !ok {
		return
	}
	var request struct {
		ExpiresIn string `json:"expires_in"`
		Reason    string `json:"reason"`
	}
	if !optionalBody(w, r, &request) {
		return
	}
	result, err := a.admin.CreateInvite(r.Context(), adminActor(actor), request.ExpiresIn, request.Reason)
	if err != nil {
		adminError(w, err)
		return
	}
	respond(w, 201, result)
}

func (a *API) adminRevokeInvite(w http.ResponseWriter, r *http.Request) {
	actor, ok := a.requireAdmin(w, r)
	if !ok {
		return
	}
	var request struct {
		Reason string `json:"reason"`
	}
	if !optionalBody(w, r, &request) {
		return
	}
	if err := a.admin.RevokeInvite(r.Context(), adminActor(actor), r.PathValue("id"), request.Reason); err != nil {
		adminError(w, err)
		return
	}
	w.WriteHeader(http.StatusNoContent)
}

func (a *API) adminListIPs(w http.ResponseWriter, r *http.Request) {
	if _, ok := a.requireAdmin(w, r); !ok {
		return
	}
	bannedOnly := r.URL.Query().Get("banned_only") == "true" || r.URL.Query().Get("banned_only") == "1"
	list, err := a.admin.ListIPs(r.Context(), bannedOnly)
	if err != nil {
		adminError(w, err)
		return
	}
	respond(w, 200, list)
}

func (a *API) adminBanIP(w http.ResponseWriter, r *http.Request) {
	actor, ok := a.requireAdmin(w, r)
	if !ok {
		return
	}
	var request struct {
		IP     string `json:"ip"`
		Days   int    `json:"days"`
		Reason string `json:"reason"`
	}
	if !body(w, r, &request) {
		return
	}
	view, err := a.admin.BanIP(r.Context(), adminActor(actor), request.IP, request.Days, request.Reason)
	if err != nil {
		adminError(w, err)
		return
	}
	respond(w, 200, view)
}

func (a *API) adminUnbanIP(w http.ResponseWriter, r *http.Request) {
	actor, ok := a.requireAdmin(w, r)
	if !ok {
		return
	}
	var request struct {
		IP     string `json:"ip"`
		Reason string `json:"reason"`
	}
	if !body(w, r, &request) {
		return
	}
	view, err := a.admin.UnbanIP(r.Context(), adminActor(actor), request.IP, request.Reason)
	if err != nil {
		adminError(w, err)
		return
	}
	respond(w, 200, view)
}

func (a *API) adminListAudit(w http.ResponseWriter, r *http.Request) {
	if _, ok := a.requireAdmin(w, r); !ok {
		return
	}
	limit, ok := parseAdminLimit(w, r, 50)
	if !ok {
		return
	}
	q := r.URL.Query()
	items, next, err := a.admin.ListAudit(r.Context(), q.Get("actor"), q.Get("action"), q.Get("cursor"), limit)
	if err != nil {
		adminError(w, err)
		return
	}
	var cursor any
	if next != "" {
		cursor = next
	}
	respond(w, 200, map[string]any{"items": items, "next_cursor": cursor})
}

func (a *API) adminTraffic(w http.ResponseWriter, r *http.Request) {
	if _, ok := a.requireAdmin(w, r); !ok {
		return
	}
	q := r.URL.Query()
	daysRaw := strings.TrimSpace(q.Get("days"))
	tzRaw := strings.TrimSpace(q.Get("tz_offset_minutes"))
	if daysRaw == "" || tzRaw == "" {
		fail(w, 400, "invalid_input", "days and tz_offset_minutes are required")
		return
	}
	days, err := strconv.Atoi(daysRaw)
	if err != nil {
		fail(w, 400, "invalid_input", "invalid days")
		return
	}
	tzOffset, err := strconv.Atoi(tzRaw)
	if err != nil {
		fail(w, 400, "invalid_input", "invalid tz_offset_minutes")
		return
	}
	series, err := a.admin.Traffic(r.Context(), days, tzOffset)
	if err != nil {
		adminError(w, err)
		return
	}
	respond(w, 200, series)
}

func (a *API) adminSystem(w http.ResponseWriter, r *http.Request) {
	if _, ok := a.requireAdmin(w, r); !ok {
		return
	}
	respond(w, 200, a.admin.SystemMetrics())
}

func (a *API) adminListCodes(w http.ResponseWriter, r *http.Request) {
	if _, ok := a.requireAdmin(w, r); !ok {
		return
	}
	q := r.URL.Query()
	if rawKeys, hasKeys := q["key"]; hasKeys && len(rawKeys) > 0 {
		if len(rawKeys) > 100 {
			fail(w, 400, "invalid_input", "at most 100 keys are allowed")
			return
		}
		keys := make([]admin.CodeKey, 0, len(rawKeys))
		for _, raw := range rawKeys {
			kind, id, ok := strings.Cut(strings.TrimSpace(raw), ":")
			if !ok || (kind != "invite" && kind != "reset") || id == "" {
				fail(w, 400, "invalid_input", "key must use format invite:<id> or reset:<id>")
				return
			}
			keys = append(keys, admin.CodeKey{Kind: kind, ID: id})
		}
		items, err := a.admin.LookupCodes(r.Context(), keys)
		if err != nil {
			adminError(w, err)
			return
		}
		respond(w, 200, map[string]any{"items": items, "next_cursor": nil})
		return
	}
	limit, ok := parseAdminLimit(w, r, 50)
	if !ok {
		return
	}
	items, next, err := a.admin.ListCodes(r.Context(), q.Get("kind"), q.Get("status"), q.Get("cursor"), limit)
	if err != nil {
		adminError(w, err)
		return
	}
	var cursor any
	if next != "" {
		cursor = next
	}
	respond(w, 200, map[string]any{"items": items, "next_cursor": cursor})
}

func (a *API) adminRevokeResetCode(w http.ResponseWriter, r *http.Request) {
	actor, ok := a.requireAdmin(w, r)
	if !ok {
		return
	}
	var request struct {
		Reason string `json:"reason"`
	}
	if !optionalBody(w, r, &request) {
		return
	}
	if err := a.admin.RevokeResetCode(r.Context(), adminActor(actor), r.PathValue("id"), request.Reason); err != nil {
		adminError(w, err)
		return
	}
	w.WriteHeader(http.StatusNoContent)
}
