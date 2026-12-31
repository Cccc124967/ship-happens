// Package guard enforces client IP trust, request limits and persistent IP bans.
package guard

import (
	"context"
	"crypto/sha256"
	"database/sql"
	"errors"
	"fmt"
	"net/netip"
	"strconv"
	"sync"
	"time"

	"transit/internal/config"
	"transit/internal/store"
)

type Decision struct {
	Status      int
	Code        string
	Message     string
	RetryAfter  time.Duration
	BannedUntil int64
	Warning     bool
	Close       bool
}

func (d *Decision) Error() string { return d.Message }

type Guard struct {
	cfg       config.Config
	db        *store.Store
	now       func() time.Time
	mu        sync.Mutex
	windows   map[string]*window
	downloads map[int64]int
	sweptAt   time.Time
}

func New(cfg config.Config, db *store.Store) *Guard {
	return &Guard{cfg: cfg, db: db, now: time.Now, windows: make(map[string]*window), downloads: make(map[int64]int)}
}

// IPKey normalizes an address to the ban key: IPv4 verbatim, IPv6 by prefix.
func IPKey(cfg config.Config, ip netip.Addr) string {
	ip = ip.Unmap()
	if ip.Is4() {
		return ip.String()
	}
	return netip.PrefixFrom(ip, cfg.Ban.IPv6Prefix).Masked().String()
}

func (g *Guard) IPKey(ip netip.Addr) string { return IPKey(g.cfg, ip) }

func (g *Guard) exempt(ip netip.Addr) bool {
	ip = ip.Unmap()
	return g.cfg.Ban.LANExempt && (ip.IsPrivate() || ip.IsLoopback() || ip.IsLinkLocalUnicast())
}

func (g *Guard) CheckIP(ctx context.Context, ip netip.Addr) (*Decision, error) {
	if !ip.IsValid() || ip.Zone() != "" {
		return nil, fmt.Errorf("invalid client IP")
	}
	var strikes int
	var until sql.NullInt64
	err := g.db.Reader().QueryRowContext(ctx, "SELECT strikes,banned_until FROM ip_strikes WHERE ip_key=?", g.IPKey(ip)).Scan(&strikes, &until)
	if errors.Is(err, sql.ErrNoRows) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	if g.exempt(ip) || !until.Valid || until.Int64 <= g.now().Unix() {
		return nil, nil
	}
	if strikes >= 3 {
		return g.banDecision(strikes, until.Int64), nil
	}
	return g.Strike(ctx, ip, "request during IP cooldown")
}

// Strike serializes updates through SQLite so concurrent requests cannot lose escalation.
func (g *Guard) Strike(ctx context.Context, ip netip.Addr, reason string) (*Decision, error) {
	if !ip.IsValid() || ip.Zone() != "" {
		return nil, fmt.Errorf("invalid client IP")
	}
	var strikes int
	var last int64
	var until sql.NullInt64
	err := g.db.Write(ctx, func(tx *sql.Tx) error {
		now := g.now()
		err := tx.QueryRowContext(ctx, "SELECT strikes,last_strike,banned_until FROM ip_strikes WHERE ip_key=?", g.IPKey(ip)).Scan(&strikes, &last, &until)
		if err != nil && !errors.Is(err, sql.ErrNoRows) {
			return err
		}
		// Requests during a seven-day ban retain its original end time.
		if strikes >= 3 && until.Valid && until.Int64 > now.Unix() {
			return nil
		}
		if now.Sub(time.Unix(last, 0)) >= g.cfg.Ban.Decay.Duration {
			strikes = 0
		}
		strikes++
		if strikes > 3 {
			strikes = 3
		}
		until = sql.NullInt64{}
		if !g.exempt(ip) {
			end := now.Add(g.cfg.Ban.Steps[strikes-1].Duration)
			seconds := end.Unix()
			if end.Nanosecond() != 0 {
				seconds++
			}
			until = sql.NullInt64{Int64: seconds, Valid: true}
		}
		_, err = tx.ExecContext(ctx, `INSERT INTO ip_strikes(ip_key,strikes,last_strike,banned_until,last_reason) VALUES(?,?,?,?,?)
  ON CONFLICT(ip_key) DO UPDATE SET strikes=excluded.strikes,last_strike=excluded.last_strike,banned_until=excluded.banned_until,last_reason=excluded.last_reason`,
			g.IPKey(ip), strikes, now.Unix(), until, reason)
		return err
	})
	if err != nil {
		return nil, err
	}
	if g.exempt(ip) || !until.Valid {
		return nil, nil
	}
	return g.banDecision(strikes, until.Int64), nil
}

func (g *Guard) banDecision(strikes int, until int64) *Decision {
	decision := &Decision{Status: 429, Code: "ip_cooldown", Message: "too many requests", RetryAfter: time.Unix(until, 0).Sub(g.now()), Warning: strikes == 2}
	if strikes >= 3 {
		decision.Status = 403
		decision.Code = "ip_banned"
		decision.Message = "IP temporarily banned"
		decision.BannedUntil = until
		decision.Close = true
	}
	return decision
}

func (g *Guard) Control(ctx context.Context, ip netip.Addr, userID int64) (*Decision, error) {
	if !ip.IsValid() || ip.Zone() != "" {
		return nil, fmt.Errorf("invalid client IP")
	}
	key := "control:ip:" + g.IPKey(ip)
	if userID > 0 {
		key = "control:user:" + strconv.FormatInt(userID, 10)
	}
	g.mu.Lock()
	now := g.now()
	bucket := g.bucket(key, 10*time.Second, now)
	if len(bucket.hits) < g.cfg.Rate.ControlPer10s {
		bucket.hits = append(bucket.hits, now)
		g.mu.Unlock()
		return nil, nil
	}
	repeated := bucket.throttled
	bucket.throttled = true
	retry := bucket.hits[0].Add(bucket.span).Sub(now)
	g.mu.Unlock()
	if repeated {
		decision, err := g.Strike(ctx, ip, "continued control-plane requests after rate limit")
		if err != nil || decision != nil {
			return decision, err
		}
	}
	return &Decision{Status: 429, Code: "control_rate_limited", Message: "control request limit reached", RetryAfter: retry}, nil
}

// LoginFailure receives the normalized username key used by the account service.
func (g *Guard) LoginFailure(ctx context.Context, ip netip.Addr, usernameKey string) (*Decision, error) {
	if !ip.IsValid() || ip.Zone() != "" {
		return nil, fmt.Errorf("invalid client IP")
	}
	account := fmt.Sprintf("%x", sha256.Sum256([]byte(usernameKey)))
	if !g.failure([]string{"login:ip:" + g.IPKey(ip), "login:account:" + account}, g.cfg.Rate.LoginFailPer15m, 15*time.Minute) {
		return nil, nil
	}
	return g.Strike(ctx, ip, "login failures")
}

func (g *Guard) scan(ctx context.Context, ip netip.Addr) (*Decision, error) {
	if !g.failure([]string{"scan:" + g.IPKey(ip)}, g.cfg.Rate.ScanPerMin, time.Minute) {
		return nil, nil
	}
	return g.Strike(ctx, ip, "401/404 scanning")
}

func (g *Guard) failure(keys []string, limit int, span time.Duration) bool {
	g.mu.Lock()
	defer g.mu.Unlock()
	reached := false
	now := g.now()
	for _, key := range keys {
		bucket := g.bucket(key, span, now)
		if len(bucket.hits) >= limit {
			bucket.hits = bucket.hits[1:]
		}
		bucket.hits = append(bucket.hits, now)
		reached = reached || len(bucket.hits) >= limit
	}
	return reached
}
