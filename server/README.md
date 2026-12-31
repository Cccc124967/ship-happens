# 寄吧 · ship-happens 服务端（Transit Server）

单二进制 Go + SQLite（WAL）自托管文件中转站后端，内嵌极简网页端（`web/`），提供与桌面客户端完整配套的私有文件、公开区（含匿名发布）、取件分享、共享剪切板（含定时销毁）、媒体元信息、跨平台魔数安全嗅探、账号统计及管理员治理接口。

## 核心能力（Schema v13）

- **分片上传与断点续传**：`POST/HEAD/PATCH/DELETE /api/v1/uploads`，默认单文件上限 8 GiB，支持目录归属、临时保留期（记录原始 `upload_retention_seconds`）与配额预留。
- **三分区访问与隔离预览**：
  - **私有区**：目录树、按类型 `?kind=` 筛选、改名、临时/永久切换、Range 续传下载。
  - **公开区**：登录用户共享时间线，支持实名发布（`PUT /api/v1/files/{id}/public`）与独立路径匿名发布（`PUT /api/v1/files/{id}/public/anonymous`，扫描层强制脱敏 `owner`）。
  - **取件分享**：可设有效期与可选取件码（哈希存储），支持一键撤销。
  - **预览隔离域**：通过独立 `preview_origin` 签发短期 `/p/{id}` 链接，与主站 Cookie 域隔离。
- **媒体能力与跨平台魔数防护**：
  - 容器内置 `ffmpeg`/`ffprobe`，按需生成缩略图（`/thumb`）与持久化缓存的音视频/图片元信息（`/media`）。
  - 上传收尾嗅探 Windows PE（`MZ` + `0x3C` `PE\0\0`）、`.lnk`、Linux ELF、macOS Mach-O（含 Fat，排除 Java `.class`）、`.deb`/`.rpm` 与 `#!` 脚本魔数，输出 `risk`（`spoofed` / `double_ext` / `mismatch`）并自动熔断缩略图、探测与在线预览。
- **共享剪切板与到期销毁**：支持 `24h` / `168h` / `720h` 定时销毁与永久保存，启动及周期维护自动清理过期原文并通过 SSE 通知同账号在线设备。
- **管理员治理与隐私边界**：
  - `/api/v1/admin/*`（26 个端点）：全站概览、分时上传/下载流量、1 秒缓存进程运行指标、用户检索/配额/实时令牌桶限速/角色/冻结·封禁/通知、统一发码记录与软作废、IP 防护与审计日志。
  - 全局单管理员会话互斥；跨账号文件操作、删号和磁盘 `fsck` 严禁暴露到 HTTP，仅限宿主机通过 root Unix Socket 工具 `transitctl` 执行。

完整接口文档见 [API.md](API.md)。

## 快速部署（Docker Compose）

### 1. 准备配置与目录

需要 Linux 主机、Docker（含 `docker compose`）以及指向同一上游的两个域名（主站 `public_origin` 与预览隔离域 `preview_origin`）。

```bash
cd server
cp config.example.toml config.toml
# 编辑 config.toml，将 public_origin / preview_origin 改为你的实际域名

mkdir -p data backup
sudo chown -R 65532:65532 data backup
chmod 700 data backup
```

> 如需把数据存放在独立数据盘，可在 `server/.env` 中设置 `TRANSIT_DATA_DIR=/path/to/data` 和 `TRANSIT_BACKUP_DIR=/path/to/backup`（确保目录属主为 `65532:65532`）。

### 2. 构建并启动

```bash
docker compose build
docker compose up -d
docker exec transit /usr/local/bin/transit healthcheck
```

若构建环境访问 Docker Hub 较慢，可指定 Go 基础镜像源：

```bash
docker build --build-arg GO_IMAGE=docker.m.daocloud.io/library/golang:1.23-alpine -t transit:local .
docker compose up -d --no-build
```

### 3. 反向代理要求

将主站域名与预览子域反向代理到宿主机 `http://127.0.0.1:8080`：
- 必须透传真实 `Host` 和客户端 `X-Real-IP`（仅允许可信反代覆盖）；
- 关闭响应缓冲以支持 `/api/v1/events` SSE 推送（服务端已输出 `X-Accel-Buffering: no`）；
- 代理单请求体上限需大于客户端上传分片大小（网页默认 8 MiB）。

### 4. 签发首个邀请码与提权管理员

服务无默认账号，通过宿主机 `transitctl` 签发首个邀请码并在注册后授予管理员角色：

```bash
# 签发一次性注册邀请码（默认 7 天有效）
docker exec -u 0 transit /usr/local/bin/transitctl invite new --expires 7d

# 注册账号后，在宿主机授予首个管理员权限
docker exec -u 0 transit /usr/local/bin/transitctl user role <用户名> admin --reason "init primary admin"

# 常用宿主机运维命令
docker exec -u 0 transit /usr/local/bin/transitctl user list
docker exec -u 0 transit /usr/local/bin/transitctl fsck
```

## 本地测试

服务端构建与测试依赖 Linux（含 `ffmpeg`/`ffprobe` 与 Go 1.23+）：

```bash
go test -count=1 ./cmd/... ./internal/... ./web/...
go vet ./cmd/... ./internal/... ./web/...
```
