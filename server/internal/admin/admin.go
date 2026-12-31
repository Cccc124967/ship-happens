//go:build linux

package admin

import (
	"context"
	"database/sql"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"net"
	"net/netip"
	"os"
	"path/filepath"
	"time"

	"golang.org/x/sys/unix"

	"transit/internal/auth"
	"transit/internal/config"
	"transit/internal/events"
	"transit/internal/guard"
	"transit/internal/maintenance"
	"transit/internal/storage"
	"transit/internal/store"
	"transit/internal/transfer"
	"transit/internal/upload"
)

// ClientTimeout bounds how long an idle control connection may linger.
const ClientTimeout = 30 * time.Second

// Server answers root-only control commands on a Unix socket.
type Server struct {
	cfg          config.Config
	db           *store.Store
	accounts     *auth.Service
	housekeeping *maintenance.Store
	disk         *storage.Store
	streaming    *transfer.Hub
	events       *events.Hub
	uploads      *upload.Service
	traffic      *trafficCache
	metrics      *SystemMonitor
	now          func() time.Time
}

func New(cfg config.Config, db *store.Store, accounts *auth.Service, housekeeping *maintenance.Store) *Server {
	return &Server{
		cfg:          cfg,
		db:           db,
		accounts:     accounts,
		housekeeping: housekeeping,
		traffic:      newTrafficCache(),
		metrics:      newSystemMonitor(defaultMetricsInterval, defaultSystemProbes()),
		now:          time.Now,
	}
}

// Listen creates the control socket and serves until ctx is cancelled. It
// removes a stale socket left by a previous process but refuses to steal a live
// one. The socket directory is 0700 and the socket itself 0600.
func (s *Server) Listen(ctx context.Context) error {
	listener, err := s.listen()
	if err != nil {
		return err
	}
	defer listener.Close()
	defer os.Remove(s.cfg.CtlSocket)

	go func() {
		<-ctx.Done()
		listener.Close()
	}()

	for {
		conn, err := listener.Accept()
		if err != nil {
			if ctx.Err() != nil || errors.Is(err, net.ErrClosed) {
				return nil
			}
			return err
		}
		go s.serve(ctx, conn)
	}
}

func (s *Server) listen() (*net.UnixListener, error) {
	path := s.cfg.CtlSocket
	directory := filepath.Dir(path)
	if err := os.MkdirAll(directory, 0700); err != nil {
		return nil, fmt.Errorf("create control socket directory: %w", err)
	}
	// MkdirAll leaves an existing directory's mode alone, so tighten it explicitly.
	if err := os.Chmod(directory, 0700); err != nil {
		return nil, fmt.Errorf("secure control socket directory: %w", err)
	}

	if info, err := os.Lstat(path); err == nil {
		if info.Mode()&os.ModeSocket == 0 {
			return nil, fmt.Errorf("control socket path %q exists and is not a socket", path)
		}
		if conn, dialErr := net.DialTimeout("unix", path, time.Second); dialErr == nil {
			conn.Close()
			return nil, fmt.Errorf("control socket %q is already in use", path)
		}
		if err := os.Remove(path); err != nil {
			return nil, fmt.Errorf("remove stale control socket: %w", err)
		}
	} else if !errors.Is(err, os.ErrNotExist) {
		return nil, err
	}

	listener, err := net.Listen("unix", path)
	if err != nil {
		return nil, err
	}
	unixListener, ok := listener.(*net.UnixListener)
	if !ok {
		listener.Close()
		return nil, errors.New("unix listener has an unexpected type")
	}
	if err := os.Chmod(path, 0600); err != nil {
		listener.Close()
		os.Remove(path)
		return nil, fmt.Errorf("secure control socket: %w", err)
	}
	return unixListener, nil
}

func (s *Server) serve(ctx context.Context, conn net.Conn) {
	defer conn.Close()
	if err := checkPeer(conn); err != nil {
		log.Printf("transitctl: rejected connection: %v", err)
		_ = json.NewEncoder(conn).Encode(Response{Error: "root access required"})
		return
	}
	decoder := json.NewDecoder(conn)
	encoder := json.NewEncoder(conn)
	for {
		_ = conn.SetReadDeadline(time.Now().Add(ClientTimeout))
		var request Request
		if err := decoder.Decode(&request); err != nil {
			return
		}
		if err := encoder.Encode(s.dispatch(ctx, &request)); err != nil {
			return
		}
	}
}

// checkPeer requires a real root peer. A bind mount or an overly permissive
// parent directory cannot widen this: the kernel reports the connecting uid.
func checkPeer(conn net.Conn) error {
	unixConn, ok := conn.(*net.UnixConn)
	if !ok {
		return errors.New("not a Unix connection")
	}
	raw, err := unixConn.SyscallConn()
	if err != nil {
		return err
	}
	var cred *unix.Ucred
	var credErr error
	if err := raw.Control(func(fd uintptr) {
		cred, credErr = unix.GetsockoptUcred(int(fd), unix.SOL_SOCKET, unix.SO_PEERCRED)
	}); err != nil {
		return err
	}
	if credErr != nil {
		return credErr
	}
	if cred.Uid != 0 {
		return fmt.Errorf("peer uid %d is not root", cred.Uid)
	}
	return nil
}

func (s *Server) dispatch(ctx context.Context, request *Request) Response {
	switch request.Command {
	case CmdInviteNew:
		return s.inviteNew(ctx, request.Args)
	case CmdUserReset:
		return s.userReset(ctx, request.Args)
	case CmdUserList:
		return s.userList(ctx, request.Args)
	case CmdUserShow:
		return s.userShow(ctx, request.Args)
	case CmdUserQuota:
		return s.userQuota(ctx, request.Args)
	case CmdUserRole:
		return s.userRole(ctx, request.Args)
	case CmdUserFreeze:
		return s.userFreeze(ctx, request.Args)
	case CmdUserUnfreeze:
		return s.userUnfreeze(ctx, request.Args)
	case CmdUserBan:
		return s.userBan(ctx, request.Args)
	case CmdUserUnban:
		return s.userUnban(ctx, request.Args)
	case CmdUserLimit:
		return s.userLimit(ctx, request.Args)
	case CmdUserDelete:
		return s.userDelete(ctx, request.Args)
	case CmdIPList:
		return s.ipList(ctx)
	case CmdIPBan:
		return s.ipBan(ctx, request.Args)
	case CmdIPUnban:
		return s.ipUnban(ctx, request.Args)
	case CmdFsck:
		return s.fsck(ctx, request.Args)
	default:
		return fail("unknown command %q", request.Command)
	}
}

// fsck compares file records with the disk. Reporting is read-only; --apply
// quarantines unreferenced files and therefore has to be audited first.
func (s *Server) fsck(ctx context.Context, raw json.RawMessage) Response {
	var args FsckArgs
	if err := decodeArgs(raw, &args); err != nil {
		return fail("invalid arguments: %v", err)
	}
	if s.housekeeping == nil {
		return fail("maintenance is not configured")
	}
	if args.Apply {
		const action, target, reason = "fsck.apply", "filesystem", "quarantine unreferenced files"
		if err := s.db.Write(ctx, func(tx *sql.Tx) error {
			return s.audit(ctx, tx, action, target, reason)
		}); err != nil {
			return fail("audit: %v", err)
		}
		s.logAudit(action, target, reason)
	}
	report, err := s.housekeeping.Fsck(ctx, args.Apply)
	if err != nil {
		return fail("fsck: %v", err)
	}
	return ok(report)
}

func (s *Server) inviteNew(ctx context.Context, raw json.RawMessage) Response {
	var args InviteArgs
	if err := decodeArgs(raw, &args); err != nil {
		return fail("invalid arguments: %v", err)
	}
	ttl := s.cfg.Codes.InviteTTL.Duration
	if args.Expires != "" {
		parsed, err := ParseDuration(args.Expires)
		if err != nil {
			return fail("expires: %v", err)
		}
		ttl = parsed
	}
	code, err := s.accounts.NewInvite(ctx, ttl)
	if err != nil {
		return fail("issue invite: %v", err)
	}
	return ok(CodeResult{Code: code, ExpiresAt: s.now().Add(ttl).Unix()})
}

func (s *Server) userReset(ctx context.Context, raw json.RawMessage) Response {
	var args UserArgs
	if err := decodeArgs(raw, &args); err != nil {
		return fail("invalid arguments: %v", err)
	}
	if args.Username == "" {
		return fail("username is required")
	}
	code, err := s.accounts.NewReset(ctx, args.Username)
	if errors.Is(err, sql.ErrNoRows) {
		return fail("user %q not found", args.Username)
	}
	if err != nil {
		return fail("issue reset code: %v", err)
	}
	return ok(CodeResult{Code: code, ExpiresAt: s.now().Add(s.cfg.Codes.ResetTTL.Duration).Unix()})
}

// UserListArgs filters and orders user.list.
type UserListArgs struct {
	Inactive string `json:"inactive,omitempty"`
	Sort     string `json:"sort,omitempty"`
}

func (s *Server) userList(ctx context.Context, raw json.RawMessage) Response {
	var args UserListArgs
	if err := decodeArgs(raw, &args); err != nil {
		return fail("invalid arguments: %v", err)
	}
	items, _, err := s.ListUsers(ctx, UserFilter{
		Inactive: args.Inactive,
		Sort:     args.Sort,
		Limit:    maxAdminPage,
	})
	if err != nil {
		return fail("%v", err)
	}
	return ok(UserList{Items: items})
}

func (s *Server) userShow(ctx context.Context, raw json.RawMessage) Response {
	var args UserArgs
	if err := decodeArgs(raw, &args); err != nil {
		return fail("invalid arguments: %v", err)
	}
	if args.Username == "" {
		return fail("username is required")
	}
	view, err := s.GetUserByName(ctx, args.Username)
	if errors.Is(err, ErrNotFound) {
		return fail("user %q not found", args.Username)
	}
	if err != nil {
		return fail("read user: %v", err)
	}
	return ok(view)
}

func (s *Server) lookupUser(ctx context.Context, username string) (UserView, error) {
	v, err := s.GetUserByName(ctx, username)
	if errors.Is(err, ErrNotFound) {
		return UserView{}, sql.ErrNoRows
	}
	return v, err
}

func (s *Server) userRole(ctx context.Context, raw json.RawMessage) Response {
	var args RoleArgs
	if err := decodeArgs(raw, &args); err != nil {
		return fail("invalid arguments: %v", err)
	}
	if args.Username == "" {
		return fail("username is required")
	}
	current, err := s.GetUserByName(ctx, args.Username)
	if errors.Is(err, ErrNotFound) {
		return fail("user %q not found", args.Username)
	}
	if err != nil {
		return fail("read user: %v", err)
	}
	view, err := s.SetUserRole(ctx, "root", 0, current.ID, args.Role, args.Reason)
	if err != nil {
		return fail("%v", err)
	}
	return ok(view)
}

func (s *Server) userFreeze(ctx context.Context, raw json.RawMessage) Response {
	var args FreezeArgs
	if err := decodeArgs(raw, &args); err != nil {
		return fail("invalid arguments: %v", err)
	}
	if args.Username == "" {
		return fail("username is required")
	}
	current, err := s.GetUserByName(ctx, args.Username)
	if errors.Is(err, ErrNotFound) {
		return fail("user %q not found", args.Username)
	}
	if err != nil {
		return fail("read user: %v", err)
	}
	view, err := s.FreezeUser(ctx, "root", 0, current.ID, args.Reason)
	if err != nil {
		return fail("%v", err)
	}
	return ok(view)
}

func (s *Server) userUnfreeze(ctx context.Context, raw json.RawMessage) Response {
	var args UnfreezeArgs
	if err := decodeArgs(raw, &args); err != nil {
		return fail("invalid arguments: %v", err)
	}
	if args.Username == "" {
		return fail("username is required")
	}
	current, err := s.GetUserByName(ctx, args.Username)
	if errors.Is(err, ErrNotFound) {
		return fail("user %q not found", args.Username)
	}
	if err != nil {
		return fail("read user: %v", err)
	}
	view, err := s.UnfreezeUser(ctx, "root", current.ID, args.Reason)
	if err != nil {
		return fail("%v", err)
	}
	return ok(view)
}

func (s *Server) userBan(ctx context.Context, raw json.RawMessage) Response {
	var args FreezeArgs
	if err := decodeArgs(raw, &args); err != nil {
		return fail("invalid arguments: %v", err)
	}
	if args.Username == "" {
		return fail("username is required")
	}
	current, err := s.GetUserByName(ctx, args.Username)
	if errors.Is(err, ErrNotFound) {
		return fail("user %q not found", args.Username)
	}
	if err != nil {
		return fail("read user: %v", err)
	}
	view, err := s.BanUser(ctx, "root", 0, current.ID, args.Reason)
	if err != nil {
		return fail("%v", err)
	}
	return ok(view)
}

func (s *Server) userUnban(ctx context.Context, raw json.RawMessage) Response {
	var args UnfreezeArgs
	if err := decodeArgs(raw, &args); err != nil {
		return fail("invalid arguments: %v", err)
	}
	if args.Username == "" {
		return fail("username is required")
	}
	current, err := s.GetUserByName(ctx, args.Username)
	if errors.Is(err, ErrNotFound) {
		return fail("user %q not found", args.Username)
	}
	if err != nil {
		return fail("read user: %v", err)
	}
	view, err := s.UnbanUser(ctx, "root", current.ID, args.Reason)
	if err != nil {
		return fail("%v", err)
	}
	return ok(view)
}

func (s *Server) userLimit(ctx context.Context, raw json.RawMessage) Response {
	var args RateLimitArgs
	if err := decodeArgs(raw, &args); err != nil {
		return fail("invalid arguments: %v", err)
	}
	if args.Username == "" {
		return fail("username is required")
	}
	current, err := s.GetUserByName(ctx, args.Username)
	if errors.Is(err, ErrNotFound) {
		return fail("user %q not found", args.Username)
	}
	if err != nil {
		return fail("read user: %v", err)
	}
	view, err := s.SetUserRateLimit(ctx, "root", current.ID, args.UploadLimitBPS, args.DownloadLimitBPS, args.Reason, true)
	if err != nil {
		return fail("%v", err)
	}
	return ok(view)
}

func (s *Server) userDelete(ctx context.Context, raw json.RawMessage) Response {
	var args DeleteUserArgs
	if err := decodeArgs(raw, &args); err != nil {
		return fail("invalid arguments: %v", err)
	}
	if args.Username == "" {
		return fail("username is required")
	}
	current, err := s.GetUserByName(ctx, args.Username)
	if errors.Is(err, ErrNotFound) {
		return fail("user %q not found", args.Username)
	}
	if err != nil {
		return fail("read user: %v", err)
	}
	if err := s.DeleteUser(ctx, "root", current.ID, args.Reason); err != nil {
		return fail("%v", err)
	}
	return ok(map[string]any{"deleted": current.Username})
}

func (s *Server) userQuota(ctx context.Context, raw json.RawMessage) Response {
	var args QuotaArgs
	if err := decodeArgs(raw, &args); err != nil {
		return fail("invalid arguments: %v", err)
	}
	if args.Username == "" {
		return fail("username is required")
	}
	if args.QuotaBytes < 0 {
		return fail("quota must be nonnegative")
	}
	if args.Reason == "" {
		return fail("--reason is required for quota changes")
	}
	key := auth.UsernameKey(args.Username)
	err := s.db.Write(ctx, func(tx *sql.Tx) error {
		result, err := tx.ExecContext(ctx, "UPDATE users SET quota_bytes=? WHERE username_key=?", args.QuotaBytes, key)
		if err != nil {
			return err
		}
		rows, err := result.RowsAffected()
		if err != nil {
			return err
		}
		if rows != 1 {
			return sql.ErrNoRows
		}
		return s.audit(ctx, tx, "user.quota", args.Username, args.Reason)
	})
	if errors.Is(err, sql.ErrNoRows) {
		return fail("user %q not found", args.Username)
	}
	if err != nil {
		return fail("update quota: %v", err)
	}
	s.logAudit("user.quota", args.Username, args.Reason)

	view, err := s.lookupUser(ctx, args.Username)
	if err != nil {
		return fail("read user: %v", err)
	}
	return ok(view)
}

func (s *Server) ipList(ctx context.Context) Response {
	rows, err := s.db.Reader().QueryContext(ctx, `SELECT ip_key, strikes, last_strike,
  COALESCE(banned_until, 0), COALESCE(last_reason, '') FROM ip_strikes
  ORDER BY COALESCE(banned_until, 0) DESC, last_strike DESC`)
	if err != nil {
		return fail("query IP records: %v", err)
	}
	defer rows.Close()

	result := IPList{Items: []IPView{}}
	for rows.Next() {
		var view IPView
		if err := rows.Scan(&view.Key, &view.Strikes, &view.LastStrike, &view.BannedUntil, &view.Reason); err != nil {
			return fail("read IP record: %v", err)
		}
		result.Items = append(result.Items, view)
	}
	if err := rows.Err(); err != nil {
		return fail("read IP records: %v", err)
	}
	return ok(result)
}

func (s *Server) ipBan(ctx context.Context, raw json.RawMessage) Response {
	var args IPArgs
	if err := decodeArgs(raw, &args); err != nil {
		return fail("invalid arguments: %v", err)
	}
	key, err := s.ipKey(args.IP)
	if err != nil {
		return fail("%v", err)
	}
	days := args.Days
	if days <= 0 {
		days = 7
	}
	if days > 3650 {
		return fail("--days must be at most 3650")
	}
	reason := args.Reason
	if reason == "" {
		reason = "manual ban"
	}
	now := s.now()
	until := now.Add(time.Duration(days) * 24 * time.Hour).Unix()
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		_, err := tx.ExecContext(ctx, `INSERT INTO ip_strikes(ip_key, strikes, last_strike, banned_until, last_reason)
  VALUES(?, 3, ?, ?, ?)
  ON CONFLICT(ip_key) DO UPDATE SET strikes=3, last_strike=excluded.last_strike,
    banned_until=excluded.banned_until, last_reason=excluded.last_reason`,
			key, now.Unix(), until, reason)
		if err != nil {
			return err
		}
		return s.audit(ctx, tx, "ip.ban", key, reason)
	})
	if err != nil {
		return fail("ban IP: %v", err)
	}
	s.logAudit("ip.ban", key, reason)
	return ok(IPView{Key: key, Strikes: 3, LastStrike: now.Unix(), BannedUntil: until, Reason: reason})
}

func (s *Server) ipUnban(ctx context.Context, raw json.RawMessage) Response {
	var args IPArgs
	if err := decodeArgs(raw, &args); err != nil {
		return fail("invalid arguments: %v", err)
	}
	key, err := s.ipKey(args.IP)
	if err != nil {
		return fail("%v", err)
	}
	reason := args.Reason
	if reason == "" {
		reason = "manual unban"
	}
	err = s.db.Write(ctx, func(tx *sql.Tx) error {
		result, err := tx.ExecContext(ctx, "DELETE FROM ip_strikes WHERE ip_key=?", key)
		if err != nil {
			return err
		}
		rows, err := result.RowsAffected()
		if err != nil {
			return err
		}
		if rows == 0 {
			return sql.ErrNoRows
		}
		return s.audit(ctx, tx, "ip.unban", key, reason)
	})
	if errors.Is(err, sql.ErrNoRows) {
		return fail("no ban record for %q", key)
	}
	if err != nil {
		return fail("unban IP: %v", err)
	}
	s.logAudit("ip.unban", key, reason)
	return ok(IPView{Key: key})
}

func (s *Server) ipKey(value string) (string, error) {
	if value == "" {
		return "", errors.New("IP address is required")
	}
	addr, err := netip.ParseAddr(value)
	if err != nil {
		return "", fmt.Errorf("invalid IP address %q", value)
	}
	if addr.Zone() != "" {
		return "", fmt.Errorf("invalid IP address %q", value)
	}
	return guard.IPKey(s.cfg, addr), nil
}

// audit writes the root_audit row inside the caller's transaction so an
// unaudited mutation can never commit.
func (s *Server) audit(ctx context.Context, tx *sql.Tx, action, target, reason string) error {
	_, err := tx.ExecContext(ctx, "INSERT INTO root_audit(at, action, target, reason, result) VALUES(?,?,?,?,?)",
		s.now().Unix(), action, target, reason, "done")
	return err
}

// logAudit mirrors the committed audit row to stderr for the Docker log driver.
func (s *Server) logAudit(action, target, reason string) {
	log.Printf("root_audit action=%s target=%q reason=%q result=done", action, target, reason)
}

func decodeArgs(raw json.RawMessage, target any) error {
	if len(raw) == 0 {
		return nil
	}
	return json.Unmarshal(raw, target)
}

func ok(data any) Response {
	payload, err := json.Marshal(data)
	if err != nil {
		return Response{Error: "internal error: cannot encode response"}
	}
	return Response{OK: true, Data: payload}
}

func fail(format string, args ...any) Response {
	return Response{Error: fmt.Sprintf(format, args...)}
}
