# 寄吧 · ship-happens

Windows x64 文件中转站客户端。支持拖入上传、拖出下载、文件夹传输、断点续传、共享剪切板和音视频、PDF 预览。

**[下载 Windows x64 安装器](https://github.com/Cccc124967/ship-happens/releases/latest/download/Relay-Client-Setup-win-x64.exe)** · [便携 ZIP](https://github.com/Cccc124967/ship-happens/releases/latest/download/Relay-Client-win-x64.zip) · [版本说明](https://github.com/Cccc124967/ship-happens/releases/latest) · [下载源码](https://github.com/Cccc124967/ship-happens/archive/refs/heads/main.zip)

本仓库包含普通版客户端源码（仓库根目录）与配套自托管服务端源码（[`server/`](server/README.md)）。请检出 `main` 分支，旧的 `v1.0.1` 标签早于首次源码提交。

## 安装与升级

运行安装器，点「浏览」选择安装位置，确认目录后点击「立即安装」。也可以把便携 ZIP 解压到空目录，运行 `FileStationDesktop.exe`。首次启动请在登录页点击「服务器」，填写自己的服务地址。

从旧中文名升级到「寄吧」时，旧版更新器会拒绝新产品名，请先退出旧程序并手动安装一次。安装版可选择原安装目录，便携版请解压到新目录。两种方式都沿用原有配置和传输队列。

## 构建普通版

需要 Windows x64、Visual Studio 2026 的 C++ 桌面开发组件、Windows SDK、Vulkan SDK、[CMake 4.2 以上](https://cmake.org/cmake/help/latest/generator/Visual%20Studio%2018%202026.html)、Python 3.9 以上和 PowerShell 7.2 以上。更新助手使用 Windows 的 .NET Framework 编译器，建议安装 .NET Framework 4.8 或更高版本。

在仓库根目录运行下列命令。

```powershell
pwsh -File build.ps1
```

运行 `bin/FileStationDesktop.exe`，在登录页点击「服务器」，填写自己的服务地址并保存。可填写域名、IP、端口及路径前缀。省略协议时使用 HTTPS。地址中请勿填写账号、密码或令牌。

客户端不内置服务地址。服务器设置保存在当前 Windows 用户的 `%LOCALAPPDATA%\FileStationDesktop\server.json`，升级或更换地址无需重新编译。原先使用 `-ServerUrl` 构建的用户需在登录页设置一次。已登录时请先退出账号再切换，旧会话仅在服务器地址完全匹配时尝试恢复。

默认使用系统媒体解码。如需接近发行包的解码配置，准备 [FFmpeg Windows x64 LGPL 共享开发包](third_party/README.md)，然后运行以下命令。

```powershell
pwsh -File build.ps1 -FFmpeg -FFmpegRoot 'C:/sdk/ffmpeg'
```

自编译版默认关闭发行包更新源。可用 `-UpdateRepository Cccc124967/ship-happens` 启用官方更新检查。安装官方更新会替换本地自编译的程序。客户端仅包含验签公钥。

构建完成后，可在仓库根目录生成单文件离线安装器。安装器和 SHA-256 校验文件保存在 `build/installers/client/`。

```powershell
pwsh -File tools/build_installer.ps1
```

## 服务端部署（`server/`）

[`server/`](server/README.md) 为单二进制 Go + SQLite（WAL）自托管后端，内嵌网页端，提供分片续传、私有/公开区（含匿名发布）、取件分享、预览隔离域、音视频缩略图与媒体元信息、跨平台魔数安全嗅探、定时销毁剪切板及管理员治理接口（Schema v13）。

```bash
cd server
cp config.example.toml config.toml
# 修改 config.toml 中的 public_origin / preview_origin
mkdir -p data backup && sudo chown -R 65532:65532 data backup
docker compose up -d --build
```

详细配置、反向代理要求与首个邀请码/管理员签发见 [服务端部署说明](server/README.md) 和 [HTTP API 文档](server/API.md)。

## 自行构建说明

- 这里是普通版的独立源码快照。服务地址在登录页设置，登录框不预填账号。
- 构建使用随仓库提供的 [JMN Public SDK 0.6.3 修订包](third_party/README.md)。登录、退出及文件预览沿用发行版的点到点动画。程序目录和文件名编码转换使用 Windows API。
- 由于这些适配和构建选项差异，自编译的 EXE 与发布包不保证逐字节相同。
