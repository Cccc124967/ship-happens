//go:build linux

package admin

import (
	"context"
	"encoding/json"
	"net"
	"os"
	"path/filepath"
	"testing"
	"time"

	"transit/internal/auth"
	"transit/internal/config"
	"transit/internal/maintenance"
	"transit/internal/storage"
	"transit/internal/store"
)

const testPassword = "correct horse battery staple"

func setup(t *testing.T) (config.Config, *store.Store, *auth.Service) {
	t.Helper()
	cfg, err := config.Load("../../config.example.toml")
	if err != nil {
		t.Fatal(err)
	}
	cfg.DataDir = t.TempDir()
	cfg.CtlSocket = filepath.Join(t.TempDir(), "run", "ctl.sock")
	db, err := store.Open(context.Background(), cfg.DataDir)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { db.Close() })
	service, err := auth.New(db, cfg)
	if err != nil {
		t.Fatal(err)
	}
	return cfg, db, service
}

func decode(t *testing.T, response Response, target any) {
	t.Helper()
	if !response.OK {
		t.Fatalf("command failed: %s", response.Error)
	}
	if err := json.Unmarshal(response.Data, target); err != nil {
		t.Fatal(err)
	}
}

func TestDispatchAdministrativeCommands(t *testing.T) {
	ctx := context.Background()
	cfg, db, service := setup(t)
	server := New(cfg, db, service, nil)

	var code CodeResult
	decode(t, server.dispatch(ctx, &Request{Command: CmdInviteNew}), &code)
	if len(code.Code) != 64 {
		t.Fatalf("invite code %q is not 64 characters", code.Code)
	}
	if _, err := service.Register(ctx, "alice", testPassword, code.Code); err != nil {
		t.Fatal(err)
	}

	var list UserList
	decode(t, server.dispatch(ctx, &Request{Command: CmdUserList}), &list)
	if len(list.Items) != 1 || list.Items[0].Username != "alice" {
		t.Fatalf("unexpected user list: %+v", list.Items)
	}
	if list.Items[0].QuotaBytes != cfg.Quota.DefaultBytes {
		t.Fatalf("default quota %d", list.Items[0].QuotaBytes)
	}

	quota, _ := json.Marshal(QuotaArgs{Username: "alice", QuotaBytes: 1 << 30})
	if response := server.dispatch(ctx, &Request{Command: CmdUserQuota, Args: quota}); response.OK {
		t.Fatal("quota change without a reason must be refused")
	}
	quota, _ = json.Marshal(QuotaArgs{Username: "alice", QuotaBytes: 1 << 30, Reason: "unit test"})
	var view UserView
	decode(t, server.dispatch(ctx, &Request{Command: CmdUserQuota, Args: quota}), &view)
	if view.QuotaBytes != 1<<30 {
		t.Fatalf("quota became %d", view.QuotaBytes)
	}

	var audits int
	if err := db.Reader().QueryRow("SELECT COUNT(*) FROM root_audit WHERE action='user.quota'").Scan(&audits); err != nil || audits != 1 {
		t.Fatalf("audit rows %d: %v", audits, err)
	}

	var missing UserView
	args, _ := json.Marshal(UserArgs{Username: "nobody"})
	if response := server.dispatch(ctx, &Request{Command: CmdUserShow, Args: args}); response.OK {
		t.Fatal("unknown user must fail")
	}
	_ = missing

	ban, _ := json.Marshal(IPArgs{IP: "203.0.113.9", Days: 3, Reason: "unit test"})
	var record IPView
	decode(t, server.dispatch(ctx, &Request{Command: CmdIPBan, Args: ban}), &record)
	if record.Key != "203.0.113.9" || record.BannedUntil == 0 || record.Strikes != 3 {
		t.Fatalf("unexpected ban: %+v", record)
	}

	var ips IPList
	decode(t, server.dispatch(ctx, &Request{Command: CmdIPList}), &ips)
	if len(ips.Items) != 1 {
		t.Fatalf("unexpected IP list: %+v", ips.Items)
	}

	unban, _ := json.Marshal(IPArgs{IP: "203.0.113.9"})
	decode(t, server.dispatch(ctx, &Request{Command: CmdIPUnban, Args: unban}), &record)
	if count := len(ips.Items); count != 1 {
		t.Fatalf("expected one stale record")
	}
	decode(t, server.dispatch(ctx, &Request{Command: CmdIPList}), &ips)
	if len(ips.Items) != 0 {
		t.Fatalf("IP record survived unban: %+v", ips.Items)
	}

	if response := server.dispatch(ctx, &Request{Command: "nope"}); response.OK {
		t.Fatal("unknown command must fail")
	}
}

func TestControlSocketPermissionsAndPeerCheck(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	cfg, db, service := setup(t)
	server := New(cfg, db, service, nil)

	done := make(chan error, 1)
	go func() { done <- server.Listen(ctx) }()
	waitForSocket(t, cfg.CtlSocket)

	directory, err := os.Stat(filepath.Dir(cfg.CtlSocket))
	if err != nil {
		t.Fatal(err)
	}
	if mode := directory.Mode().Perm(); mode != 0700 {
		t.Fatalf("socket directory mode %o", mode)
	}
	socket, err := os.Stat(cfg.CtlSocket)
	if err != nil {
		t.Fatal(err)
	}
	if mode := socket.Mode().Perm(); mode != 0600 {
		t.Fatalf("socket mode %o", mode)
	}

	conn, err := net.Dial("unix", cfg.CtlSocket)
	if err != nil {
		t.Fatal(err)
	}
	var response Response
	if err := json.NewDecoder(conn).Decode(&response); err != nil {
		t.Fatal(err)
	}
	if os.Geteuid() == 0 {
		if err := json.NewEncoder(conn).Encode(Request{Command: CmdInviteNew}); err != nil {
			t.Fatal(err)
		}
		if err := json.NewDecoder(conn).Decode(&response); err != nil || !response.OK {
			t.Fatalf("root round trip failed: %v %s", err, response.Error)
		}
	} else if response.OK || response.Error != "root access required" {
		t.Fatalf("non-root peer was not rejected: %+v", response)
	}
	conn.Close()

	cancel()
	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("listen returned %v", err)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("control socket did not stop after cancellation")
	}
	if _, err := os.Lstat(cfg.CtlSocket); !os.IsNotExist(err) {
		t.Fatalf("socket file left behind: %v", err)
	}
}

func waitForSocket(t *testing.T, path string) {
	t.Helper()
	for attempt := 0; attempt < 100; attempt++ {
		if _, err := os.Lstat(path); err == nil {
			return
		}
		time.Sleep(20 * time.Millisecond)
	}
	t.Fatalf("control socket %q never appeared", path)
}

func TestFsckCommandReportsAndAudits(t *testing.T) {
	ctx := context.Background()
	cfg, db, service := setup(t)
	disk, err := storage.New(cfg.DataDir)
	if err != nil {
		t.Fatal(err)
	}
	server := New(cfg, db, service, maintenance.New(cfg, db, disk))

	var report maintenance.FsckReport
	decode(t, server.dispatch(ctx, &Request{Command: CmdFsck}), &report)
	if report.Applied || report.Scanned != 0 {
		t.Fatalf("dry run report = %+v", report)
	}

	// An unreferenced file on disk is an orphan.
	orphanID, err := storage.NewID()
	if err != nil {
		t.Fatal(err)
	}
	part, err := disk.CreateUpload(orphanID)
	if err != nil {
		t.Fatal(err)
	}
	part.WriteString("orphan")
	part.Close()
	if err := disk.FinalizeUpload(orphanID, orphanID); err != nil {
		t.Fatal(err)
	}

	decode(t, server.dispatch(ctx, &Request{Command: CmdFsck}), &report)
	if report.Orphans != 1 || report.Quarantined != 0 {
		t.Fatalf("report = %+v", report)
	}

	decode(t, server.dispatch(ctx, &Request{Command: CmdFsck, Args: json.RawMessage(`{"apply":true}`)}), &report)
	if !report.Applied || report.Quarantined != 1 {
		t.Fatalf("applied report = %+v", report)
	}
	var audits int
	if err := db.Reader().QueryRow("SELECT COUNT(*) FROM root_audit WHERE action = 'fsck.apply'").Scan(&audits); err != nil {
		t.Fatal(err)
	}
	if audits != 1 {
		t.Fatalf("audit rows = %d, want 1", audits)
	}
}

func TestDispatchRoleFreezeUnfreeze(t *testing.T) {
	ctx := context.Background()
	cfg, db, service := setup(t)
	server := New(cfg, db, service, nil)

	invite, err := service.NewInvite(ctx, time.Hour)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := service.Register(ctx, "alice", "very-strong-password", invite); err != nil {
		t.Fatal(err)
	}

	raw, _ := json.Marshal(RoleArgs{Username: "alice", Role: "admin", Reason: "promote via cli"})
	resp := server.dispatch(ctx, &Request{Command: CmdUserRole, Args: raw})
	if !resp.OK {
		t.Fatalf("user.role failed: %s", resp.Error)
	}
	var view UserView
	if err := json.Unmarshal(resp.Data, &view); err != nil || view.Role != "admin" {
		t.Fatalf("unexpected role view: %+v err=%v", view, err)
	}

	raw, _ = json.Marshal(FreezeArgs{Username: "alice", Reason: "cli freeze"})
	resp = server.dispatch(ctx, &Request{Command: CmdUserFreeze, Args: raw})
	if !resp.OK {
		t.Fatalf("user.freeze failed: %s", resp.Error)
	}
	if err := json.Unmarshal(resp.Data, &view); err != nil || view.Status != "frozen" || view.FrozenReason != "cli freeze" {
		t.Fatalf("unexpected freeze view: %+v err=%v", view, err)
	}

	raw, _ = json.Marshal(UnfreezeArgs{Username: "alice", Reason: "cli unfreeze"})
	resp = server.dispatch(ctx, &Request{Command: CmdUserUnfreeze, Args: raw})
	if !resp.OK {
		t.Fatalf("user.unfreeze failed: %s", resp.Error)
	}
	if err := json.Unmarshal(resp.Data, &view); err != nil || view.Status != "active" {
		t.Fatalf("unexpected unfreeze view: %+v err=%v", view, err)
	}
}

func TestDispatchBanLimitAndDelete(t *testing.T) {
	ctx := context.Background()
	cfg, db, service := setup(t)
	server := New(cfg, db, service, nil)

	invite, err := service.NewInvite(ctx, time.Hour)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := service.Register(ctx, "bob", "very-strong-password", invite); err != nil {
		t.Fatal(err)
	}

	raw, _ := json.Marshal(RateLimitArgs{Username: "bob", UploadLimitBPS: 512000, DownloadLimitBPS: 1024000, Reason: "cap"})
	resp := server.dispatch(ctx, &Request{Command: CmdUserLimit, Args: raw})
	if !resp.OK {
		t.Fatalf("user.limit failed: %s", resp.Error)
	}
	var view UserView
	if err := json.Unmarshal(resp.Data, &view); err != nil || view.UploadLimitBPS != 512000 || view.DownloadLimitBPS != 1024000 {
		t.Fatalf("unexpected limit view: %+v err=%v", view, err)
	}

	raw, _ = json.Marshal(FreezeArgs{Username: "bob", Reason: "abuse"})
	resp = server.dispatch(ctx, &Request{Command: CmdUserBan, Args: raw})
	if !resp.OK {
		t.Fatalf("user.ban failed: %s", resp.Error)
	}
	if err := json.Unmarshal(resp.Data, &view); err != nil || view.Status != "banned" {
		t.Fatalf("unexpected ban view: %+v err=%v", view, err)
	}

	raw, _ = json.Marshal(UnfreezeArgs{Username: "bob", Reason: "restored"})
	resp = server.dispatch(ctx, &Request{Command: CmdUserUnban, Args: raw})
	if !resp.OK {
		t.Fatalf("user.unban failed: %s", resp.Error)
	}
	if err := json.Unmarshal(resp.Data, &view); err != nil || view.Status != "active" {
		t.Fatalf("unexpected unban view: %+v err=%v", view, err)
	}

	raw, _ = json.Marshal(DeleteUserArgs{Username: "bob", Reason: "host cleanup"})
	resp = server.dispatch(ctx, &Request{Command: CmdUserDelete, Args: raw})
	if !resp.OK {
		t.Fatalf("user.delete failed: %s", resp.Error)
	}
}
