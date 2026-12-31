package guard

import (
	"context"
	"encoding/json"
	"log"
	"math"
	"net/http"
	"net/netip"
	"strconv"
	"time"
)

type Client struct {
	IP     netip.Addr
	UserID int64
}
type requestState struct {
	ip             netip.Addr
	failureCounted bool
}
type contextKey struct{}

// Identify returns an authenticated account ID, or zero for an anonymous request.
type Identify func(*http.Request) (int64, error)

func ClientIP(ctx context.Context) netip.Addr {
	state, _ := ctx.Value(contextKey{}).(*requestState)
	if state == nil {
		return netip.Addr{}
	}
	return state.ip
}

func (g *Guard) Middleware(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Cache-Control", "no-store")
		w.Header().Set("X-Content-Type-Options", "nosniff")
		ip, decision := g.Resolve(r)
		if g.Respond(w, r, decision, nil) {
			return
		}
		decision, err := g.CheckIP(r.Context(), ip)
		if g.Respond(w, r, decision, err) {
			return
		}
		state := &requestState{ip: ip}
		r = r.WithContext(context.WithValue(r.Context(), contextKey{}, state))
		observed := &responseObserver{ResponseWriter: w, guard: g, request: r, state: state}
		next.ServeHTTP(observed, r)
		if !observed.wroteHeader {
			observed.WriteHeader(http.StatusOK)
		}
	})
}

// ControlHandler is mounted explicitly on control routes, including the not-found handler.
// Data routes are mounted separately, keeping Range and PATCH traffic out of this counter.
func (g *Guard) ControlHandler(identify Identify, next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		userID, err := identify(r)
		if g.Respond(w, r, nil, err) {
			return
		}
		decision, err := g.Control(r.Context(), ClientIP(r.Context()), userID)
		if g.Respond(w, r, decision, err) {
			return
		}
		next.ServeHTTP(w, r)
	})
}

func (g *Guard) DownloadHandler(identify Identify, next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		userID, err := identify(r)
		if g.Respond(w, r, nil, err) {
			return
		}
		release, decision := g.AcquireDownload(userID)
		if g.Respond(w, r, decision, nil) {
			return
		}
		defer release()
		next.ServeHTTP(w, r)
	})
}

// FailedLogin counts credential failures separately from the generic 401 scanner.
func (g *Guard) FailedLogin(w http.ResponseWriter, r *http.Request, usernameKey string) bool {
	state := r.Context().Value(contextKey{}).(*requestState)
	state.failureCounted = true
	decision, err := g.LoginFailure(r.Context(), state.ip, usernameKey)
	return g.Respond(w, r, decision, err)
}

func (g *Guard) Respond(w http.ResponseWriter, r *http.Request, decision *Decision, err error) bool {
	if err != nil {
		log.Printf("request protection failed: %v", err)
		decision = &Decision{Status: 503, Code: "protection_unavailable", Message: "request protection temporarily unavailable"}
	}
	if decision == nil {
		return false
	}
	w.Header().Del("Content-Length")
	w.Header().Del("Content-Encoding")
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Cache-Control", "no-store")
	if decision.RetryAfter > 0 {
		seconds := int64(math.Ceil(float64(decision.RetryAfter) / float64(time.Second)))
		w.Header().Set("Retry-After", strconv.FormatInt(seconds, 10))
	}
	if decision.Close {
		r.Close = true
		w.Header().Set("Connection", "close")
	}
	details := map[string]any{"code": decision.Code, "message": decision.Message}
	if decision.BannedUntil > 0 {
		details["banned_until"] = decision.BannedUntil
	}
	if decision.Warning {
		details["warning"] = "further violations will result in an IP ban"
	}
	w.WriteHeader(decision.Status)
	_ = json.NewEncoder(w).Encode(map[string]any{"error": details})
	return true
}

type responseObserver struct {
	http.ResponseWriter
	guard       *Guard
	request     *http.Request
	state       *requestState
	wroteHeader bool
	suppressed  bool
}

func (w *responseObserver) Unwrap() http.ResponseWriter { return w.ResponseWriter }

func (w *responseObserver) WriteHeader(status int) {
	if w.wroteHeader {
		return
	}
	if status >= 100 && status < 200 {
		w.ResponseWriter.WriteHeader(status)
		return
	}
	w.wroteHeader = true
	if (status == 401 || status == 404) && !w.state.failureCounted {
		decision, err := w.guard.scan(w.request.Context(), w.state.ip)
		if w.guard.Respond(w.ResponseWriter, w.request, decision, err) {
			w.suppressed = true
			return
		}
	}
	w.ResponseWriter.WriteHeader(status)
}

func (w *responseObserver) Write(data []byte) (int, error) {
	if !w.wroteHeader {
		w.WriteHeader(http.StatusOK)
	}
	if w.suppressed {
		return len(data), nil
	}
	return w.ResponseWriter.Write(data)
}

func (w *responseObserver) Flush() {
	if !w.wroteHeader {
		w.WriteHeader(http.StatusOK)
	}
	_ = http.NewResponseController(w.ResponseWriter).Flush()
}
