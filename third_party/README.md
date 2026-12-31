# 普通版构建依赖

## JMN Public SDK 0.6.3

随项目提供经授权分发的 [Windows x64 Release 公开预览修订包](jmn-sdk-0.6.3-public-windows-x86_64-release.tar.gz)。本次仅补入点到点动画所需的公开头文件 `include/include/ui_p2p.h` 和对应清单记录。原有 141 个文件保持不变，生成代码 ABI 仍为 26。包内保留试制时的说明和第三方声明。具体使用和再分发条款请向 SDK 提供方确认。

| 校验对象 | SHA-256 |
| --- | --- |
| 仓库中的 `.tar.gz` | `b2f6f4a396d5fb012f6b3d9fdcaec09612de580f77fab005c30509ea0f262eb2` |
| 解压后的修订包 `.tar` | `581641c651e57d769ee702acef7ef2412bf5f24174db8933aecb69041127564f` |

CMake 校验归档、清单和清单中全部 142 个文件，再从构建目录加载 SDK。解包目录按归档摘要区分，已有项目重新运行构建命令即可。标准库和接口文档位于解包后的 `share/jmnc/jmn/`，第三方声明见 `share/jmn/licenses/` 和 `share/jmnc/licenses/`。

## JSON

[nlohmann/json 3.12.0](https://github.com/nlohmann/json/releases/tag/v3.12.0) 使用单头文件 [json.hpp](nlohmann/json.hpp)，附带 [MIT 许可](nlohmann/LICENSE.MIT)。

## LunaSVG

`lunasvg/` 来自 [LunaSVG 3.5.0 的源码包](https://codeload.github.com/sammycage/lunasvg/tar.gz/refs/tags/v3.5.0)，含上游随附的 PlutoVG 1.3.1。归档 SHA-256 为 `1abf1472ee6c4d19797916e8cc3c2e4b628e0d81178ffac60bdb0d457e32c690`。

保留两者的 CMake 工程、配置模板、头文件、源码、README 和许可文件。没有修改上游源码。主工程以静态库方式链接，关闭示例和字体目录扫描。常规构建无需联网。

分发客户端时一并附带 `SVG-NOTICES.txt`，含 LunaSVG、PlutoVG 及其内含的 stb 和 FreeType 代码声明。更新依赖时同步核对许可文件。

## PDFium

[`pdfium/`](pdfium/) 是 [bblanchon/pdfium-binaries 的 chromium/8206 发布包](https://github.com/bblanchon/pdfium-binaries/releases/tag/chromium/8206) 中的 Windows x64 SDK，版本 161.0.8206.0。V8 和 XFA 均未启用。构建时只读取本项目内的文件。

`pdfium-win-x64.tgz` 的 SHA-256 为 `6b24b1d1247e2471ef90042546ec8500bffc3d6948b03c367bc148e87dd45489`。保留原始字节，逐文件摘要见 [pdfium.sha256](pdfium.sha256)，可在本目录运行 `sha256sum -c pdfium.sha256`。

[RelayPDFium.cmake](RelayPDFium.cmake) 提供 `relay_enable_pdfium(target)`。分发时将 `pdfium.dll`、`licenses/pdfium/LICENSE` 和 `licenses/pdfium/` 中的组件许可与可执行文件一起复制。

## FFmpeg（可选）

视频播放默认使用 JMN SDK 的系统解码路径（Windows Media Foundation），`RELAY_ENABLE_FFMPEG` 默认为 `OFF`，无需 `third_party/ffmpeg/` 即可完整构建与发布。

如需开箱播放 HEVC (H.265)、AV1、MKV、FLV、10-bit 或带旋转矩阵的手机录屏，可通过 `-DRELAY_ENABLE_FFMPEG=ON`（或 `build.ps1 -FFmpeg`）启用可选的 FFmpeg 后端，并把 Windows x64 LGPL 共享开发包放到 `third_party/ffmpeg/`（或通过 `-DRELAY_FFMPEG_ROOT=<路径>` 指定）。

当前验证副本来自 [BtbN/FFmpeg-Builds](https://github.com/BtbN/FFmpeg-Builds/releases) 的 `ffmpeg-n9.1-latest-win64-lgpl-shared-9.1.zip`（`n9.1-69-g8cae55430e-20261230`，LGPL v3），归档 SHA-256 为 `4247a44c468805fd816d247a0cdef0f8b90bdc8439824221b9039a97fefffaa3`。

[RelayFFmpeg.cmake](RelayFFmpeg.cmake) 提供 `relay_enable_ffmpeg(target)`。仅链接和分发 `avformat`、`avcodec`、`avutil`、`swscale`、`swresample` 五个动态库以及 `licenses/ffmpeg/LICENSE.txt`，不包含 GPL 组件或命令行可执行文件。切回 `-DRELAY_ENABLE_FFMPEG=OFF` 重建 Release 时，发布脚本会自动清理 `bin/` 中残留的 FFmpeg 运行库与许可目录。
