# 什么寄吧 · ship-happens

Windows x64 文件中转站客户端。支持拖入上传、拖出下载、文件夹传输、断点续传、共享剪切板和音视频、PDF 预览。

**[下载 Windows 普通版](https://github.com/Cccc124967/ship-happens/releases/latest)** · **[下载本仓库源码](https://github.com/Cccc124967/ship-happens/archive/refs/heads/main.zip)**

手动安装请下载 `Relay-Client-win-x64.zip`，完整解压后运行 `FileStationDesktop.exe`。`Relay-Client-win-x64.json` 由更新器用于验签。首次上传源码晚于 `v1.0.1` 的发布，那个标签自动生成的 Source code 压缩包为空。请使用 `main` 分支获取源码。

## 构建普通版

需要 Windows x64、Visual Studio 2026 的 C++ 桌面开发组件、Windows SDK、Vulkan SDK、CMake 3.28 以上（需支持 Visual Studio 18 2026 生成器）、Python 3.9 以上和 PowerShell 7.2 以上。建议在较短的目录中检出仓库。

在仓库根目录运行下列命令。将地址替换为自己的兼容文件服务，默认值为 `http://127.0.0.1:8080`。服务端需要另行部署。

```powershell
pwsh -File build.ps1 -ServerUrl 'https://files.example.org'
```

生成的客户端及运行依赖在 `bin/`。自编译版首次登录时自行填写账号。若已保存的会话来自其他服务地址，客户端会跳过会话恢复。

默认使用系统媒体解码。如需接近发行包的解码配置，准备 [FFmpeg Windows x64 LGPL 共享开发包](third_party/README.md)，然后运行以下命令。

```powershell
pwsh -File build.ps1 -ServerUrl 'https://files.example.org' -FFmpeg -FFmpegRoot 'C:/sdk/ffmpeg'
```

自编译版默认关闭发行包更新源，避免覆盖自定义服务配置。可用 `-UpdateRepository Cccc124967/ship-happens` 启用官方更新检查。安装官方更新会替换本地自编译的程序。客户端仅包含验签公钥。

## 与 v1.0.1 发行版的差异

- 这里是普通版的独立源码快照。服务地址可在构建时指定，登录框不预填账号。
- 构建只使用随仓库提供的 [JMN Public SDK 0.6.3](third_party/README.md)。该版公开接口不含 P2P 锚点头文件。登录转场使用位置变换，文件预览在原位缩放淡入。程序目录和文件名编码转换使用 Windows API。
- 由于这些适配和构建选项差异，自编译的 EXE 与发布包不保证逐字节相同。
