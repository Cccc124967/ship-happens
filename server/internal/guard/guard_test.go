package guard

import (
	"context"
	"database/sql"
	"errors"
	"fmt"
	"net/http"
	"net/http/httptest"
	"net/netip"
	"sync"
	"testing"
	"time"

	"transit/internal/config"
	"transit/internal/store"
)

func setup(t *testing.T) (*Guard, *store.Store) {
	t.Helper()
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
	db, err := store.Open(context.Background(), t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { db.Close() })
	return New(cfg, db), db
}

func publicIP() netip.Addr { return netip.MustParseAddr("198.51.100.8") }

func TestResolveAndNormalization(t *testing.T) {
	g, db := setup(t)
	g.cfg.TrustedProxies = []netip.Prefix{netip.MustParsePrefix("172.18.0.0/16")}
	cases := []struct {
		name, peer string
		headers    []string
		want       string
		status     int
	}{
		{"loopback", "127.0.0.1:1000", []string{"garbage"}, "127.0.0.1", 0},
		{"IPv6 loopback", "[::1]:1000", []string{"198.51.100.1"}, "127.0.0.1", 0},
		{"trusted", "172.18.0.1:1000", []string{"198.51.100.1"}, "198.51.100.1", 0},
		{"mapped client", "172.18.0.1:1000", []string{"::ffff:198.51.100.1"}, "198.51.100.1", 0},
		{"mapped proxy", "[::ffff:172.18.0.1]:1000", []string{"198.51.100.1"}, "198.51.100.1", 0},
		{"untrusted", "198.51.100.9:1000", []string{"127.0.0.1"}, "", 403},
		{"missing", "172.18.0.1:1000", nil, "", 400},
		{"duplicate", "172.18.0.1:1000", []string{"198.51.100.1", "198.51.100.2"}, "", 400},
		{"comma list", "172.18.0.1:1000", []string{"198.51.100.1, 198.51.100.2"}, "", 400},
		{"zone", "172.18.0.1:1000", []string{"fe80::1%eth0"}, "", 400},
		{"malformed peer", "bad", nil, "", 403},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			r := httptest.NewRequest("GET", "/", nil)
			r.RemoteAddr = tc.peer
			for _, header := range tc.headers {
				r.Header.Add("X-Real-IP", header)
			}
			r.Header.Set("X-Forwarded-For", "127.0.0.1")
			ip, decision := g.Resolve(r)
			if tc.status == 0 {
				if decision != nil || ip.String() != tc.want {
					t.Fatalf("ip=%v decision=%v", ip, decision)
				}
			} else if decision == nil || decision.Status != tc.status {
				t.Fatalf("decision=%v", decision)
			}
		})
	}
	request := httptest.NewRequest("GET", "/", nil)
	request.RemoteAddr = "172.18.0.1:1000"
	response := httptest.NewRecorder()
	g.Middleware(http.HandlerFunc(func(http.ResponseWriter, *http.Request) { t.Fatal("invalid proxy reached handler") })).ServeHTTP(response, request)
	var count int
	if err := db.Reader().QueryRow("SELECT COUNT(*) FROM ip_strikes").Scan(&count); err != nil || count != 0 {
		t.Fatalf("invalid header recorded strike: %d %v", count, err)
	}
	if g.IPKey(netip.MustParseAddr("::ffff:192.0.2.1")) != "192.0.2.1" {
		t.Fatal("mapped IPv4 key")
	}
	if g.IPKey(netip.MustParseAddr("2001:db8:1:2::1")) != g.IPKey(netip.MustParseAddr("2001:db8:1:2::ffff")) {
		t.Fatal("IPv6 /64 not shared")
	}
}

func TestBanEscalationPersistenceExpiryAndDecay(t *testing.T) {
	g, db := setup(t)
	ctx := context.Background()
	now := time.Unix(1800000000, 0)
	g.now = func() time.Time { return now }
	first, err := g.Strike(ctx, publicIP(), "test")
	if err != nil || first.Status != 429 || first.RetryAfter != time.Minute {
		t.Fatalf("first=%+v err=%v", first, err)
	}
	second, err := g.CheckIP(ctx, publicIP())
	if err != nil || second.Status != 429 || !second.Warning || second.RetryAfter != 10*time.Minute {
		t.Fatalf("second=%+v err=%v", second, err)
	}
	third, err := g.CheckIP(ctx, publicIP())
	if err != nil || third.Status != 403 || !third.Close || third.BannedUntil != now.Add(7*24*time.Hour).Unix() {
		t.Fatalf("third=%+v err=%v", third, err)
	}
	restarted := New(g.cfg, db)
	restarted.now = g.now
	restored, err := restarted.CheckIP(ctx, publicIP())
	if err != nil || restored.BannedUntil != third.BannedUntil {
		t.Fatalf("restored=%+v err=%v", restored, err)
	}
	now = now.Add(48 * time.Hour)
	unchanged, err := restarted.CheckIP(ctx, publicIP())
	if err != nil || unchanged.BannedUntil != third.BannedUntil {
		t.Fatalf("ban changed=%+v err=%v", unchanged, err)
	}
	now = time.Unix(third.BannedUntil, 0)
	if decision, err := g.CheckIP(ctx, publicIP()); err != nil || decision != nil {
		t.Fatalf("expired=%v %v", decision, err)
	}
	reset, err := g.Strike(ctx, publicIP(), "after expiry")
	if err != nil || reset.RetryAfter != time.Minute {
		t.Fatalf("decay=%+v %v", reset, err)
	}
	// Administrative deletion is observed on the next request without an in-memory cache.
	if err := db.Write(ctx, func(tx *sql.Tx) error { _, err := tx.Exec("DELETE FROM ip_strikes"); return err }); err != nil {
		t.Fatal(err)
	}
	if decision, err := g.CheckIP(ctx, publicIP()); err != nil || decision != nil {
		t.Fatalf("unban=%v %v", decision, err)
	}
}

func TestLANExemptionUsesClientAddress(t *testing.T) {
	g, db := setup(t)
	for _, value := range []string{"192.168.1.5", "10.0.0.2", "::1", "fc00::1", "fe80::1"} {
		ip := netip.MustParseAddr(value)
		for i := 0; i < 4; i++ {
			decision, err := g.Strike(context.Background(), ip, "test")
			if err != nil || decision != nil {
				t.Fatalf("LAN ban %s: %v %v", value, decision, err)
			}
		}
	}
	var count int
	if err := db.Reader().QueryRow("SELECT COUNT(*) FROM ip_strikes WHERE banned_until IS NOT NULL").Scan(&count); err != nil || count != 0 {
		t.Fatalf("LAN persisted ban: %d %v", count, err)
	}
	request := httptest.NewRequest("GET", "/", nil)
	request.RemoteAddr = "172.18.0.1:1234"
	request.Header.Set("X-Real-IP", publicIP().String())
	ip, decision := g.Resolve(request)
	if decision != nil {
		t.Fatal(decision)
	}
	if decision, err := g.Strike(context.Background(), ip, "test"); err != nil || decision == nil {
		t.Fatalf("public client exempted by bridge: %v %v", decision, err)
	}
}

func TestControlWindowAndAccountSharing(t *testing.T) {
	g, _ := setup(t)
	ctx := context.Background()
	now := time.Unix(1800000000, 0)
	g.now = func() time.Time { return now }
	g.cfg.Rate.ControlPer10s = 3
	for i := 0; i < 3; i++ {
		ip := netip.MustParseAddr(fmt.Sprintf("198.51.100.%d", i+1))
		if d, err := g.Control(ctx, ip, 42); err != nil || d != nil {
			t.Fatalf("under limit: %v %v", d, err)
		}
	}
	first, err := g.Control(ctx, publicIP(), 42)
	if err != nil || first.Code != "control_rate_limited" || first.RetryAfter != 10*time.Second {
		t.Fatalf("first limit: %+v %v", first, err)
	}
	repeated, err := g.Control(ctx, publicIP(), 42)
	if err != nil || repeated.Code != "ip_cooldown" {
		t.Fatalf("repeat: %+v %v", repeated, err)
	}
	if d, err := g.Control(ctx, netip.MustParseAddr("203.0.113.1"), 43); err != nil || d != nil {
		t.Fatal("unrelated account limited")
	}
	now = now.Add(10 * time.Second)
	if d, err := g.Control(ctx, netip.MustParseAddr("203.0.113.2"), 42); err != nil || d != nil {
		t.Fatalf("window did not expire: %v %v", d, err)
	}
}

func TestLoginFailuresCountBothDimensions(t *testing.T) {
	g, _ := setup(t)
	ctx := context.Background()
	for i := 0; i < 5; i++ {
		d, err := g.LoginFailure(ctx, publicIP(), fmt.Sprintf("account%d", i))
		if err != nil {
			t.Fatal(err)
		}
		if (i == 4) != (d != nil) {
			t.Fatalf("IP threshold at %d: %v", i, d)
		}
	}
	for i := 0; i < 5; i++ {
		ip := netip.MustParseAddr(fmt.Sprintf("203.0.113.%d", i+1))
		d, err := g.LoginFailure(ctx, ip, "SAME_ACCOUNT")
		if err != nil {
			t.Fatal(err)
		}
		if (i == 4) != (d != nil) {
			t.Fatalf("account threshold at %d: %v", i, d)
		}
	}
}

func seed(t *testing.T, db *store.Store) {
	t.Helper()
	err := db.Write(context.Background(), func(tx *sql.Tx) error {
		_, err := tx.Exec(`INSERT INTO users(id,username,username_key,pw_hash,quota_bytes,created_at) VALUES
   (1,'Alice','ALICE','hash',100,1),(2,'Other','OTHER','hash',100,1);
   INSERT INTO files(id,owner_id,name,size,sha256,content_type,created_at,updated_at) VALUES('file',1,'file',1,x'01','text/plain',1,1);
   INSERT INTO shares(id,token,file_id,created_at,expires_at) VALUES(1,'one','file',1,100),(2,'two','file',1,100);`)
		return err
	})
	if err != nil {
		t.Fatal(err)
	}
}

func TestUploadConcurrencyIsTransactionalAndPersistent(t *testing.T) {
	g, db := setup(t)
	seed(t, db)
	ctx := context.Background()
	var wait sync.WaitGroup
	outcomes := make(chan error, 6)
	for i := 0; i < 6; i++ {
		wait.Add(1)
		go func(i int) {
			defer wait.Done()
			outcomes <- db.Write(ctx, func(tx *sql.Tx) error {
				if err := g.CheckUpload(ctx, tx, 1); err != nil {
					return err
				}
				_, err := tx.Exec("INSERT INTO uploads(id,owner_id,name,declared_size,created_at,last_active) VALUES(?,1,'file',1,?,?)",
					fmt.Sprint(i), time.Now().Unix(), time.Now().Unix())
				return err
			})
		}(i)
	}
	wait.Wait()
	close(outcomes)
	success := 0
	for err := range outcomes {
		if err == nil {
			success++
			continue
		}
		var d *Decision
		if !errors.As(err, &d) || d.Code != "upload_concurrency" {
			t.Fatal(err)
		}
	}
	if success != 2 {
		t.Fatalf("uploads admitted=%d", success)
	}
	restarted := New(g.cfg, db)
	err := db.Write(ctx, func(tx *sql.Tx) error { return restarted.CheckUpload(ctx, tx, 1) })
	var d *Decision
	if !errors.As(err, &d) {
		t.Fatalf("restart lost upload slots: %v", err)
	}
	if err := db.Write(ctx, func(tx *sql.Tx) error { return restarted.CheckUpload(ctx, tx, 2) }); err != nil {
		t.Fatal(err)
	}
	if err := db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.Exec("UPDATE uploads SET last_active=?", time.Now().Add(-25*time.Hour).Unix())
		return err
	}); err != nil {
		t.Fatal(err)
	}
	if err := db.Write(ctx, func(tx *sql.Tx) error { return restarted.CheckUpload(ctx, tx, 1) }); err != nil {
		t.Fatalf("expired upload occupied slot: %v", err)
	}
}

func TestPickupLinkLockAndFailureDimensions(t *testing.T) {
	g, db := setup(t)
	seed(t, db)
	ctx := context.Background()
	now := time.Unix(1800000000, 0)
	g.now = func() time.Time { return now }
	g.cfg.Rate.PickupFailPer15m = 100
	for i := 0; i < 10; i++ {
		d, err := g.PickupFailure(ctx, Client{IP: publicIP(), UserID: 1}, 1)
		if err != nil {
			t.Fatal(err)
		}
		if (i == 9) != (d != nil) {
			t.Fatalf("lock at failure %d: %v", i, d)
		}
	}
	restarted := New(g.cfg, db)
	restarted.now = g.now
	lock, err := restarted.PickupLock(ctx, 1)
	if err != nil || lock == nil || lock.RetryAfter != time.Hour {
		t.Fatalf("persisted lock=%+v %v", lock, err)
	}
	now = now.Add(time.Hour)
	if d, err := g.PickupFailure(ctx, Client{IP: publicIP(), UserID: 1}, 1); err != nil || d != nil {
		t.Fatalf("expired lock=%v %v", d, err)
	}
	var count int
	if err := db.Reader().QueryRow("SELECT fail_count FROM shares WHERE id=1").Scan(&count); err != nil || count != 1 {
		t.Fatalf("new lock cycle=%d %v", count, err)
	}
	g = New(g.cfg, db)
	g.cfg.Rate.PickupFailPer15m = 3
	for i := 0; i < 3; i++ {
		ip := netip.MustParseAddr(fmt.Sprintf("203.0.113.%d", i+1))
		d, err := g.PickupFailure(ctx, Client{IP: ip, UserID: 2}, int64(i%2+1))
		if err != nil {
			t.Fatal(err)
		}
		if (i == 2) != (d != nil) {
			t.Fatalf("cross-link account limit=%v at %d", d, i)
		}
	}
}
