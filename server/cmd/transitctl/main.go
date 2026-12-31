//go:build linux

// transitctl sends one root control command to a running transit server over
// its local Unix socket. It never opens the database itself.
package main

import (
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"os"
	"strconv"
	"strings"
	"text/tabwriter"
	"time"

	"transit/internal/admin"
	"transit/internal/config"
)

const defaultSocket = "/run/transit/ctl.sock"

func main() {
	socket, args, err := extractSocket(os.Args[1:])
	if err != nil {
		fatal(err)
	}
	if len(args) == 0 {
		usage()
		os.Exit(2)
	}
	request, err := buildRequest(args)
	if err != nil {
		fatal(err)
	}
	response, err := call(socket, request)
	if err != nil {
		fatal(err)
	}
	if !response.OK {
		fatal(errors.New(response.Error))
	}
	if err := printResult(args, response.Data); err != nil {
		fatal(err)
	}
}

func fatal(err error) {
	fmt.Fprintln(os.Stderr, "transitctl:", err)
	os.Exit(1)
}

func usage() {
	fmt.Fprint(os.Stderr, `用法: transitctl [--socket PATH] <命令>

  invite new [--expires 7d]
  user list [--inactive 90d] [--sort id|used]
  user show <用户名>
  user reset <用户名>
  user quota <用户名> <100GiB> --reason "..."
  user role <用户名> <admin|user> --reason "..."
  user limit <用户名> <上行B/s如5MiB或0> <下行B/s如10MiB或0> --reason "..."
  user freeze <用户名> --reason "..."
  user unfreeze <用户名> [--reason "..."]
  user ban <用户名> --reason "..."
  user unban <用户名> [--reason "..."]
  user delete <用户名> --reason "..."
  ip list
  ip ban <IP> [--days 7] [--reason "..."]
  ip unban <IP>
  fsck [--apply]

默认 socket: `+defaultSocket+`
`)
}

// extractSocket pulls --socket out of any position so it may precede or follow
// the subcommand.
func extractSocket(args []string) (string, []string, error) {
	socket := defaultSocket
	rest := make([]string, 0, len(args))
	for index := 0; index < len(args); index++ {
		arg := args[index]
		switch {
		case arg == "--socket" || arg == "-socket":
			if index+1 >= len(args) {
				return "", nil, errors.New("--socket needs a path")
			}
			socket = args[index+1]
			index++
		case strings.HasPrefix(arg, "--socket="):
			socket = strings.TrimPrefix(arg, "--socket=")
		default:
			rest = append(rest, arg)
		}
	}
	if socket == "" {
		return "", nil, errors.New("--socket needs a path")
	}
	return socket, rest, nil
}

// splitFlags separates positional arguments from "--key value" and
// "--key=value" pairs. Go's flag package stops at the first positional
// argument, and the documented commands put flags last.
func splitFlags(args []string) ([]string, map[string]string, error) {
	positional := make([]string, 0, len(args))
	values := make(map[string]string)
	for index := 0; index < len(args); index++ {
		arg := args[index]
		if !strings.HasPrefix(arg, "-") || arg == "-" {
			positional = append(positional, arg)
			continue
		}
		name := strings.TrimLeft(arg, "-")
		if name == "" {
			return nil, nil, fmt.Errorf("invalid flag %q", arg)
		}
		if cut := strings.IndexByte(name, '='); cut >= 0 {
			values[name[:cut]] = name[cut+1:]
			continue
		}
		if index+1 >= len(args) {
			return nil, nil, fmt.Errorf("flag --%s needs a value", name)
		}
		index++
		values[name] = args[index]
	}
	return positional, values, nil
}

func allowFlags(values map[string]string, allowed ...string) error {
	for name := range values {
		known := false
		for _, candidate := range allowed {
			if name == candidate {
				known = true
				break
			}
		}
		if !known {
			return fmt.Errorf("unknown flag --%s", name)
		}
	}
	return nil
}

func buildRequest(args []string) (admin.Request, error) {
	switch args[0] {
	case "invite":
		return inviteRequest(args[1:])
	case "user":
		return userRequest(args[1:])
	case "ip":
		return ipRequest(args[1:])
	case "fsck":
		return fsckRequest(args[1:])
	case "help", "-h", "--help":
		usage()
		os.Exit(0)
	}
	return admin.Request{}, fmt.Errorf("unknown command %q (try: transitctl help)", args[0])
}

func inviteRequest(args []string) (admin.Request, error) {
	const form = "用法: transitctl invite new [--expires 7d]"
	if len(args) == 0 || args[0] != "new" {
		return admin.Request{}, errors.New(form)
	}
	positional, values, err := splitFlags(args[1:])
	if err != nil {
		return admin.Request{}, err
	}
	if err := allowFlags(values, "expires"); err != nil {
		return admin.Request{}, err
	}
	if len(positional) != 0 {
		return admin.Request{}, errors.New(form)
	}
	expires := values["expires"]
	if expires != "" {
		if _, err := admin.ParseDuration(expires); err != nil {
			return admin.Request{}, fmt.Errorf("--expires: %w", err)
		}
	}
	return marshalRequest(admin.CmdInviteNew, admin.InviteArgs{Expires: expires})
}

func userRequest(args []string) (admin.Request, error) {
	if len(args) == 0 {
		return admin.Request{}, errors.New("用法: transitctl user <list|show|reset|quota> ...")
	}
	switch args[0] {
	case "list":
		const form = "用法: transitctl user list [--inactive 90d] [--sort id|used]"
		positional, values, err := splitFlags(args[1:])
		if err != nil {
			return admin.Request{}, err
		}
		if err := allowFlags(values, "inactive", "sort"); err != nil {
			return admin.Request{}, err
		}
		if len(positional) != 0 {
			return admin.Request{}, errors.New(form)
		}
		query := admin.UserListArgs{Inactive: values["inactive"], Sort: values["sort"]}
		if query.Inactive != "" {
			if _, err := admin.ParseDuration(query.Inactive); err != nil {
				return admin.Request{}, fmt.Errorf("--inactive: %w", err)
			}
		}
		if query.Sort != "" && query.Sort != "id" && query.Sort != "used" {
			return admin.Request{}, errors.New("--sort must be \"id\" or \"used\"")
		}
		return marshalRequest(admin.CmdUserList, query)
	case "show", "reset":
		const form = "用法: transitctl user %s <用户名>"
		positional, values, err := splitFlags(args[1:])
		if err != nil {
			return admin.Request{}, err
		}
		if err := allowFlags(values); err != nil {
			return admin.Request{}, err
		}
		if len(positional) != 1 {
			return admin.Request{}, fmt.Errorf(form, args[0])
		}
		command := admin.CmdUserShow
		if args[0] == "reset" {
			command = admin.CmdUserReset
		}
		return marshalRequest(command, admin.UserArgs{Username: positional[0]})
	case "quota":
		const form = `用法: transitctl user quota <用户名> <100GiB> --reason "..."`
		positional, values, err := splitFlags(args[1:])
		if err != nil {
			return admin.Request{}, err
		}
		if err := allowFlags(values, "reason"); err != nil {
			return admin.Request{}, err
		}
		if len(positional) != 2 {
			return admin.Request{}, errors.New(form)
		}
		size, err := config.ParseByteSize(positional[1])
		if err != nil {
			return admin.Request{}, err
		}
		reason := values["reason"]
		if reason == "" {
			return admin.Request{}, errors.New("--reason is required")
		}
		return marshalRequest(admin.CmdUserQuota, admin.QuotaArgs{
			Username: positional[0], QuotaBytes: int64(size), Reason: reason,
		})
	case "role":
		const form = `用法: transitctl user role <用户名> <admin|user> --reason "..."`
		positional, values, err := splitFlags(args[1:])
		if err != nil {
			return admin.Request{}, err
		}
		if err := allowFlags(values, "reason"); err != nil {
			return admin.Request{}, err
		}
		if len(positional) != 2 {
			return admin.Request{}, errors.New(form)
		}
		if positional[1] != "admin" && positional[1] != "user" {
			return admin.Request{}, errors.New("role must be admin or user")
		}
		reason := values["reason"]
		if reason == "" {
			return admin.Request{}, errors.New("--reason is required")
		}
		return marshalRequest(admin.CmdUserRole, admin.RoleArgs{
			Username: positional[0], Role: positional[1], Reason: reason,
		})
	case "freeze":
		const form = `用法: transitctl user freeze <用户名> --reason "..."`
		positional, values, err := splitFlags(args[1:])
		if err != nil {
			return admin.Request{}, err
		}
		if err := allowFlags(values, "reason"); err != nil {
			return admin.Request{}, err
		}
		if len(positional) != 1 {
			return admin.Request{}, errors.New(form)
		}
		reason := values["reason"]
		if reason == "" {
			return admin.Request{}, errors.New("--reason is required")
		}
		return marshalRequest(admin.CmdUserFreeze, admin.FreezeArgs{
			Username: positional[0], Reason: reason,
		})
	case "unfreeze":
		const form = `用法: transitctl user unfreeze <用户名> [--reason "..."]`
		positional, values, err := splitFlags(args[1:])
		if err != nil {
			return admin.Request{}, err
		}
		if err := allowFlags(values, "reason"); err != nil {
			return admin.Request{}, err
		}
		if len(positional) != 1 {
			return admin.Request{}, errors.New(form)
		}
		return marshalRequest(admin.CmdUserUnfreeze, admin.UnfreezeArgs{
			Username: positional[0], Reason: values["reason"],
		})
	case "ban":
		const form = `用法: transitctl user ban <用户名> --reason "..."`
		positional, values, err := splitFlags(args[1:])
		if err != nil {
			return admin.Request{}, err
		}
		if err := allowFlags(values, "reason"); err != nil {
			return admin.Request{}, err
		}
		if len(positional) != 1 {
			return admin.Request{}, errors.New(form)
		}
		reason := values["reason"]
		if reason == "" {
			return admin.Request{}, errors.New("--reason is required")
		}
		return marshalRequest(admin.CmdUserBan, admin.FreezeArgs{
			Username: positional[0], Reason: reason,
		})
	case "unban":
		const form = `用法: transitctl user unban <用户名> [--reason "..."]`
		positional, values, err := splitFlags(args[1:])
		if err != nil {
			return admin.Request{}, err
		}
		if err := allowFlags(values, "reason"); err != nil {
			return admin.Request{}, err
		}
		if len(positional) != 1 {
			return admin.Request{}, errors.New(form)
		}
		return marshalRequest(admin.CmdUserUnban, admin.UnfreezeArgs{
			Username: positional[0], Reason: values["reason"],
		})
	case "limit":
		const form = `用法: transitctl user limit <用户名> <上行速率如5MiB或0> <下行速率如10MiB或0> --reason "..."`
		positional, values, err := splitFlags(args[1:])
		if err != nil {
			return admin.Request{}, err
		}
		if err := allowFlags(values, "reason"); err != nil {
			return admin.Request{}, err
		}
		if len(positional) != 3 {
			return admin.Request{}, errors.New(form)
		}
		up, err := parseRateArg(positional[1])
		if err != nil {
			return admin.Request{}, err
		}
		down, err := parseRateArg(positional[2])
		if err != nil {
			return admin.Request{}, err
		}
		reason := values["reason"]
		if reason == "" {
			return admin.Request{}, errors.New("--reason is required")
		}
		return marshalRequest(admin.CmdUserLimit, admin.RateLimitArgs{
			Username: positional[0], UploadLimitBPS: up, DownloadLimitBPS: down, Reason: reason,
		})
	case "delete":
		const form = `用法: transitctl user delete <用户名> --reason "..."`
		positional, values, err := splitFlags(args[1:])
		if err != nil {
			return admin.Request{}, err
		}
		if err := allowFlags(values, "reason"); err != nil {
			return admin.Request{}, err
		}
		if len(positional) != 1 {
			return admin.Request{}, errors.New(form)
		}
		reason := values["reason"]
		if reason == "" {
			return admin.Request{}, errors.New("--reason is required")
		}
		return marshalRequest(admin.CmdUserDelete, admin.DeleteUserArgs{
			Username: positional[0], Reason: reason,
		})
	}
	return admin.Request{}, fmt.Errorf("unknown user command %q", args[0])
}

func ipRequest(args []string) (admin.Request, error) {
	if len(args) == 0 {
		return admin.Request{}, errors.New("用法: transitctl ip <list|ban|unban> ...")
	}
	switch args[0] {
	case "list":
		positional, values, err := splitFlags(args[1:])
		if err != nil {
			return admin.Request{}, err
		}
		if err := allowFlags(values); err != nil {
			return admin.Request{}, err
		}
		if len(positional) != 0 {
			return admin.Request{}, errors.New("用法: transitctl ip list")
		}
		return admin.Request{Command: admin.CmdIPList}, nil
	case "ban":
		const form = `用法: transitctl ip ban <IP> [--days 7] [--reason "..."]`
		positional, values, err := splitFlags(args[1:])
		if err != nil {
			return admin.Request{}, err
		}
		if err := allowFlags(values, "days", "reason"); err != nil {
			return admin.Request{}, err
		}
		if len(positional) != 1 {
			return admin.Request{}, errors.New(form)
		}
		days := 0
		if text, ok := values["days"]; ok {
			parsed, err := strconv.Atoi(text)
			if err != nil || parsed <= 0 {
				return admin.Request{}, errors.New("--days must be a positive whole number")
			}
			days = parsed
		}
		return marshalRequest(admin.CmdIPBan, admin.IPArgs{
			IP: positional[0], Days: days, Reason: values["reason"],
		})
	case "unban":
		positional, values, err := splitFlags(args[1:])
		if err != nil {
			return admin.Request{}, err
		}
		if err := allowFlags(values, "reason"); err != nil {
			return admin.Request{}, err
		}
		if len(positional) != 1 {
			return admin.Request{}, errors.New("用法: transitctl ip unban <IP>")
		}
		return marshalRequest(admin.CmdIPUnban, admin.IPArgs{
			IP: positional[0], Reason: values["reason"],
		})
	}
	return admin.Request{}, fmt.Errorf("unknown ip command %q", args[0])
}

func fsckRequest(args []string) (admin.Request, error) {
	const form = "用法: transitctl fsck [--apply]"
	apply := false
	for _, arg := range args {
		switch arg {
		case "--apply", "--apply=true":
			apply = true
		case "--apply=false":
			apply = false
		default:
			return admin.Request{}, fmt.Errorf("未知参数 %q\n%s", arg, form)
		}
	}
	return marshalRequest(admin.CmdFsck, admin.FsckArgs{Apply: apply})
}

func marshalRequest(command string, args any) (admin.Request, error) {
	payload, err := json.Marshal(args)
	if err != nil {
		return admin.Request{}, err
	}
	return admin.Request{Command: command, Args: payload}, nil
}

func call(socket string, request admin.Request) (admin.Response, error) {
	conn, err := net.DialTimeout("unix", socket, 5*time.Second)
	if err != nil {
		return admin.Response{}, fmt.Errorf("connect to %s: %w", socket, err)
	}
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(30 * time.Second))
	if err := json.NewEncoder(conn).Encode(request); err != nil {
		return admin.Response{}, fmt.Errorf("send command: %w", err)
	}
	var response admin.Response
	if err := json.NewDecoder(conn).Decode(&response); err != nil {
		return admin.Response{}, fmt.Errorf("read response: %w", err)
	}
	return response, nil
}

func printResult(args []string, data json.RawMessage) error {
	if len(args) == 0 {
		return nil
	}
	switch args[0] {
	case "invite":
		return printCode(data, "邀请码")
	case "user":
		if len(args) < 2 {
			return nil
		}
		switch args[1] {
		case "reset":
			return printCode(data, "重置码")
		case "list":
			return printUserList(data)
		case "show", "quota", "role", "freeze", "unfreeze", "ban", "unban", "limit":
			return printUser(data)
		case "delete":
			fmt.Println("账号已删除")
			return nil
		}
	case "ip":
		if len(args) < 2 {
			return nil
		}
		if args[1] == "list" {
			return printIPList(data)
		}
		return printIP(data)
	case "fsck":
		return printFsck(data)
	}
	return nil
}

func printFsck(data json.RawMessage) error {
	var report struct {
		Scanned     int  `json:"scanned"`
		Orphans     int  `json:"orphans"`
		Missing     int  `json:"missing"`
		Mismatched  int  `json:"mismatched"`
		Quarantined int  `json:"quarantined"`
		Applied     bool `json:"applied"`
		Truncated   bool `json:"truncated"`
		Issues      []struct {
			Kind   string `json:"kind"`
			ID     string `json:"id"`
			Detail string `json:"detail"`
		} `json:"issues"`
	}
	if err := json.Unmarshal(data, &report); err != nil {
		return err
	}
	fmt.Printf("扫描记录: %d\n", report.Scanned)
	fmt.Printf("孤儿文件: %d\n", report.Orphans)
	fmt.Printf("缺失文件: %d\n", report.Missing)
	fmt.Printf("大小不符: %d\n", report.Mismatched)
	if report.Applied {
		fmt.Printf("已隔离:   %d\n", report.Quarantined)
	}
	for _, issue := range report.Issues {
		if issue.Detail != "" {
			fmt.Printf("  %-8s %s  %s\n", issue.Kind, issue.ID, issue.Detail)
			continue
		}
		fmt.Printf("  %-8s %s\n", issue.Kind, issue.ID)
	}
	if report.Truncated {
		fmt.Println("（问题列表已截断）")
	}
	return nil
}

func printCode(data json.RawMessage, label string) error {
	var result admin.CodeResult
	if err := json.Unmarshal(data, &result); err != nil {
		return err
	}
	fmt.Printf("%s: %s\n", label, result.Code)
	fmt.Printf("过期时间: %s\n", formatTime(result.ExpiresAt))
	return nil
}

func printUserList(data json.RawMessage) error {
	var list admin.UserList
	if err := json.Unmarshal(data, &list); err != nil {
		return err
	}
	if len(list.Items) == 0 {
		fmt.Println("（没有账号）")
		return nil
	}
	writer := tabwriter.NewWriter(os.Stdout, 0, 0, 2, ' ', 0)
	fmt.Fprintln(writer, "ID\t用户名\t角色\t状态\t登录天\t配额\t已用\t总流量\t近30天\t限速(上/下)\t最后登录")
	for _, user := range list.Items {
		fmt.Fprintf(writer, "%d\t%s\t%s\t%s\t%d\t%s\t%s\t%s\t%s\t%s/%s\t%s\n",
			user.ID, user.Username, user.Role, user.Status, user.LoginDays, humanBytes(user.QuotaBytes),
			humanBytes(user.UsedBytes), humanBytes(user.TotalTrafficBytes), humanBytes(user.Traffic30dBytes),
			humanRate(user.UploadLimitBPS), humanRate(user.DownloadLimitBPS), formatTime(user.LastLogin))
	}
	return writer.Flush()
}

func printUser(data json.RawMessage) error {
	var user admin.UserView
	if err := json.Unmarshal(data, &user); err != nil {
		return err
	}
	fmt.Printf("ID: %d\n用户名: %s\n角色: %s\n状态: %s\n登录天数: %d 天\n配额: %s\n已用: %s（%d 个文件）\n限速: 上传 %s / 下载 %s\n累计上传: %d 次（%s）\n累计下载: %d 次（%s）\n总流量: %s（近7天 %s / 近30天 %s）\n创建: %s\n最后登录: %s\n",
		user.ID, user.Username, user.Role, user.Status, user.LoginDays, humanBytes(user.QuotaBytes),
		humanBytes(user.UsedBytes), user.Files, humanRate(user.UploadLimitBPS), humanRate(user.DownloadLimitBPS),
		user.UploadCount, humanBytes(user.UploadBytes), user.DownloadCount, humanBytes(user.DownloadBytes),
		humanBytes(user.TotalTrafficBytes), humanBytes(user.Traffic7dBytes), humanBytes(user.Traffic30dBytes),
		formatTime(user.CreatedAt), formatTime(user.LastLogin))
	return nil
}

func printIPList(data json.RawMessage) error {
	var list admin.IPList
	if err := json.Unmarshal(data, &list); err != nil {
		return err
	}
	if len(list.Items) == 0 {
		fmt.Println("（没有 IP 记录）")
		return nil
	}
	writer := tabwriter.NewWriter(os.Stdout, 0, 0, 2, ' ', 0)
	fmt.Fprintln(writer, "IP 键\t撞击\t最后撞击\t封禁至\t原因")
	for _, record := range list.Items {
		fmt.Fprintf(writer, "%s\t%d\t%s\t%s\t%s\n",
			record.Key, record.Strikes, formatTime(record.LastStrike),
			formatTime(record.BannedUntil), record.Reason)
	}
	return writer.Flush()
}

func printIP(data json.RawMessage) error {
	var record admin.IPView
	if err := json.Unmarshal(data, &record); err != nil {
		return err
	}
	fmt.Printf("IP 键: %s\n", record.Key)
	if record.BannedUntil > 0 {
		fmt.Printf("封禁至: %s\n原因: %s\n", formatTime(record.BannedUntil), record.Reason)
	} else {
		fmt.Println("已解除封禁")
	}
	return nil
}

func humanBytes(size int64) string {
	const unit = 1024
	if size < unit {
		return fmt.Sprintf("%d B", size)
	}
	div, exponent := int64(unit), 0
	for value := size / unit; value >= unit && exponent < 4; value /= unit {
		div *= unit
		exponent++
	}
	return fmt.Sprintf("%.1f %ciB", float64(size)/float64(div), "KMGTP"[exponent])
}

func formatTime(unix int64) string {
	if unix <= 0 {
		return "-"
	}
	return time.Unix(unix, 0).Local().Format("2006-01-02 15:04")
}

func parseRateArg(raw string) (int64, error) {
	if strings.TrimSpace(raw) == "0" {
		return 0, nil
	}
	v, err := config.ParseByteSize(raw)
	if err != nil {
		return 0, err
	}
	return int64(v), nil
}

func humanRate(bps int64) string {
	if bps <= 0 {
		return "不限"
	}
	return humanBytes(bps) + "/s"
}
