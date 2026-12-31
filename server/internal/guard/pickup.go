package guard

import (
	"context"
	"database/sql"
	"fmt"
	"strconv"
	"time"
)

// PickupLock is checked after resolving the link and before verifying its code.
func (g *Guard) PickupLock(ctx context.Context, shareID int64) (*Decision, error) {
	var until sql.NullInt64
	err := g.db.Reader().QueryRowContext(ctx, "SELECT locked_until FROM shares WHERE id=?", shareID).Scan(&until)
	if err != nil {
		return nil, err
	}
	return g.pickupDecision(until.Int64), nil
}

func (g *Guard) pickupDecision(until int64) *Decision {
	retry := time.Unix(until, 0).Sub(g.now())
	if retry <= 0 {
		return nil
	}
	return &Decision{Status: 429, Code: "pickup_locked", Message: "pickup code temporarily locked", RetryAfter: retry}
}

// PickupFailure is called once for an incorrect code on an accessible share.
func (g *Guard) PickupFailure(ctx context.Context, ipUser Client, shareID int64) (*Decision, error) {
	if !ipUser.IP.IsValid() || ipUser.IP.Zone() != "" {
		return nil, fmt.Errorf("invalid client IP")
	}
	if ipUser.UserID <= 0 {
		return &Decision{Status: 401, Code: "unauthenticated", Message: "authentication required"}, nil
	}
	var until sql.NullInt64
	var alreadyLocked bool
	err := g.db.Write(ctx, func(tx *sql.Tx) error {
		var failures int
		if err := tx.QueryRowContext(ctx, "SELECT fail_count,locked_until FROM shares WHERE id=?", shareID).Scan(&failures, &until); err != nil {
			return err
		}
		now := g.now()
		if until.Valid && until.Int64 > now.Unix() {
			alreadyLocked = true
			return nil
		}
		if until.Valid {
			failures = 0
			until = sql.NullInt64{}
		}
		failures++
		if failures >= g.cfg.Share.PickupFailLock {
			end := now.Add(g.cfg.Share.PickupLockFor.Duration)
			seconds := end.Unix()
			if end.Nanosecond() != 0 {
				seconds++
			}
			until = sql.NullInt64{Int64: seconds, Valid: true}
		}
		_, err := tx.ExecContext(ctx, "UPDATE shares SET fail_count=?,locked_until=? WHERE id=?", failures, until, shareID)
		return err
	})
	if err != nil {
		return nil, err
	}
	if alreadyLocked {
		return g.pickupDecision(until.Int64), nil
	}
	keys := []string{"pickup:ip:" + g.IPKey(ipUser.IP), "pickup:user:" + strconv.FormatInt(ipUser.UserID, 10)}
	if g.failure(keys, g.cfg.Rate.PickupFailPer15m, 15*time.Minute) {
		decision, err := g.Strike(ctx, ipUser.IP, "pickup code failures")
		if err != nil || decision != nil {
			return decision, err
		}
	}
	return g.pickupDecision(until.Int64), nil
}
