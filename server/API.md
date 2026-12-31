# 文件中转站 HTTP API

本文对应文件中转站 v1.1.0，供前端开发和联调使用。主站接口前缀为 `/api/v1`。域名由 `public_origin` 和 `preview_origin` 决定，示例使用 `https://transit.example.com` 和 `https://view.example.com`。上线时应以实际配置为准。

## 接入约定

- 前端通过主站同源路径请求 API。开发服务器可将 `/api/v1` 代理到后端，并将上游 Host、浏览器 Origin 与配置的主站地址对齐。当前后端没有通用 CORS 和跨域 OPTIONS 支持。
- 登录成功会设置 `transit_session` Cookie，属性为 HttpOnly、Secure（受配置控制）、SameSite=Lax、Path=/，作用于主站 Host。注册成功后需单独登录。
- 脚本客户端可使用 `Authorization: Bearer <token>`。Authorization 优先于 Cookie。令牌只在登录响应中返回。
- Cookie 鉴权的写请求必须携带与 `public_origin` 完全一致的 `Origin`。Bearer 请求和匿名请求若携带 Origin，也必须匹配。默认 HTTPS 端口以外的端口属于 Origin 的一部分。
- JSON 请求体最多 64 KiB，采用 UTF-8，未知字段、多个 JSON 值及无效 JSON 返回 `400 invalid_json`。以下表格中没有请求体的操作可以发送空体。`204` 响应没有 JSON。
- 时间戳采用 Unix 秒，大小与偏移采用字节整数。文件、文件夹和上传 ID 为 32 位小写十六进制字符串，上传成功后文件 ID 等于上传 ID。账号、通知和分享 ID 为整数。
- 游标为不透明字符串，原样传回即可。`next_cursor: null` 表示结束。各列表的分页支持见表格。
- JSON 错误通常为 `{"error":{"code":"unauthenticated","message":"authentication required"}}`。前端应按 HTTP 状态和 `error.code` 判断，`message` 用于显示。框架产生的 `405`、Range 错误、代理错误可能返回纯文本或 HTML，解析前需检查 Content-Type。
- IP 防护在全部请求外层执行，包括数据传输和预览。受信反代须覆盖设置 `X-Real-IP`，Host 须与相应 origin 匹配。客户端通常只设置正常的浏览器请求头。

## 账号和会话

| 方法 | 路径 | 鉴权 | 请求体或查询参数 | 成功响应 |
|---|---|---|---|---|
| POST | `/api/v1/register` | 匿名 | `{"username":"alice","password":"...","invite_code":"..."}` | `201 User` |
| POST | `/api/v1/login` | 匿名 | `{"username":"alice","password":"...","remember_me":false}`（`remember_me` 可选） | `200 Login`，设置 Cookie |
| POST | `/api/v1/logout` | 登录 | 空 | `204`，撤销当前会话并清 Cookie |
| POST | `/api/v1/password` | 登录 | `{"current_password":"...","new_password":"..."}` | `204`，保留当前会话，撤销其他会话 |
| PUT | `/api/v1/preferences` | 登录 | `{"thumbnails":false}` | `200 User`，账号级封面开关，默认开启 |
| POST | `/api/v1/password/reset` | 匿名 | `{"username":"alice","reset_code":"...","new_password":"..."}` | `204`，撤销该账号全部会话 |
| GET | `/api/v1/me` | 登录 | 无 | `200 User` |
| GET | `/api/v1/me/stats` | 登录 | 无 | `200 AccountStats`，从注册开始的账号统计与流量 |
| GET | `/api/v1/sessions` | 登录 | `cursor?`，`limit?` 默认 50，范围 1–100 | `200 {"items":[Session],"next_cursor":string或null}` |
| DELETE | `/api/v1/sessions` | 登录 | 空 | `204`，原子撤销该账号所有其他会话，保留当前会话，不受列表分页影响 |
| DELETE | `/api/v1/sessions/{id}` | 登录 | 会话 ID | `204`，可撤销自己的当前会话 |
| DELETE | `/api/v1/account` | 登录 | `{"password":"...","confirmation":"delete my account"}` | `204`，清 Cookie，删除账号及其文件和分享记录 |
| GET | `/api/v1/notices` | 登录 | `cursor?`，`limit?` 默认 50，范围 1–100 | `200 {"items":[Notice],"next_cursor":string或null}` |
| POST | `/api/v1/notices/read-all` | 登录 | 空 | `204`，原子标记该账号当前所有通知已读，包含未加载的页面 |
| POST | `/api/v1/notices/{id}/read` | 登录 | 空 | `204`，重复标记已读也成功 |

用户名长度为 3–32 个 Unicode 字符，唯一性采用大小写折叠。密码最短长度默认 12 个字符，以服务配置为准。邀请码默认 7 天有效、重置码默认 24 小时有效，两者都只能使用一次，由本机管理命令生成。登录成功的同账号旧令牌若随请求传入，会被替换。

修改密码时旧密码错误返回 `403 invalid_password`，不会撤销会话。`401 unauthenticated` 才表示登录已失效；登录失败的 `401 invalid_credentials` 应作为表单错误显示。批量退出设备和批量已读接口只有全部操作提交成功才返回 `204`，客户端必须处理非成功响应。

`thumbnails` 控制是否显示并生成文件封面：关闭后文件卡片只显示扩展名色块，`GET /api/v1/files/{id}/thumb` 返回 `204`，服务器不再生成新封面（已生成的缓存文件保留，重新开启后可直接使用）。这是账号级设置，同账号所有设备一起生效。

`User` 的字段如下。`/me` 返回当前未读通知数，登录和注册响应的未读数应在需要时通过 `/me` 刷新。

```json
{"id":1,"username":"alice","role":"user","created_at":1790000000,"quota_bytes":32212254720,"used_bytes":1024,"unread_notices":0,"thumbnails":true,"upload_limit_bps":0,"download_limit_bps":0}
```

`role` 为 `"user"` 或 `"admin"`，`created_at` 为注册时间（Unix 秒）。`GET /api/v1/me/stats` 返回从注册开始累计且不随文件删除或日志清理减少的账号统计：

```json
{
  "user_id": 1,
  "created_at": 1790000000,
  "last_login": 1790003600,
  "login_days": 14,
  "quota_bytes": 32212254720,
  "used_bytes": 1024,
  "upload_limit_bps": 0,
  "download_limit_bps": 0,
  "files_count": 3,
  "folders_count": 1,
  "public_count": 1,
  "shares_count": 1,
  "upload_count": 12,
  "upload_bytes": 536870912,
  "download_count": 28,
  "download_bytes": 1073741824,
  "total_traffic_bytes": 1610612736,
  "traffic_7d_bytes": 268435456,
  "traffic_30d_bytes": 805306368,
  "files_by_kind": [{"kind": "image", "count": 2, "bytes": 768}, {"kind": "audio", "count": 1, "bytes": 256}]
}
```

下载次数（`download_count`）在完整下载（`200`）或 `Range: bytes=0-...` 起始段（`206`）时加 1；播放器拖动进度产生的中间 Range 段和在线预览（`/p/{id}`）不重复增加下载次数，仅累加真实发送字节到 `download_bytes`。

`used_bytes` 包含已完成文件和未完成上传的预留配额。`Login` 包含令牌、有效期和账号信息。

新签发会话默认从登录起有效 7 天（`auth.session_ttl = "168h"`），请求不会续期。`remember_me: true` 签发与会话同日到期的持久 Cookie，`false` 签发不含 `Expires` 和 `Max-Age` 的浏览器会话 Cookie。网页默认不勾选并发送 `false`。为兼容已有 API 客户端，省略字段时仍签发持久 Cookie。两种 Cookie 对应的服务端有效期相同，已签发会话按原到期时间处理。

```json
{"token":"<64位令牌>","expires_at":1800000000,"user":{"id":1,"username":"alice","role":"user","created_at":1790000000,"quota_bytes":32212254720,"used_bytes":1024,"unread_notices":0,"thumbnails":true,"upload_limit_bps":0,"download_limit_bps":0}}
```

`Session` 用于管理设备会话。到达一页上限时，最后一页可能还返回游标，继续请求可得到空页。

```json
{"id":"<32位会话ID>","created_at":1790000000,"expires_at":1800000000,"last_seen":1790000060,"current":true}
```

`Notice` 按时间、ID 倒序分页返回；将 `next_cursor` 原样传入下一次请求，直到为 null。全部已读处理的是事务执行时已有的通知，之后新产生的通知仍未读。

```json
{"id":1,"at":1790000000,"message":"配额已调整","read_at":null}
```

## 前端限制参数

`GET /api/v1/limits` 需要登录，返回 `max_file_size`（字节）、`retention_default_seconds`、`retention_max_seconds`、`share_max_expiry_seconds`（秒）及布尔能力标记 `clipboard_retention: true`（表示支持定时剪切板创建、过滤与到期销毁）。这些值供页面校验和展示，实际限制仍由服务端执行。

## 上传和断点续传

| 方法 | 路径 | 鉴权 | 请求 | 成功响应 |
|---|---|---|---|---|
| POST | `/api/v1/uploads` | 登录 | `CreateUpload` JSON | `201 Upload`，附 `Location`、`Upload-Offset: 0`、`Upload-Length` |
| HEAD | `/api/v1/uploads/{id}` | 上传者 | 无请求体 | `200`，附 `Upload-Offset`、`Upload-Length`，无响应体 |
| PATCH | `/api/v1/uploads/{id}` | 上传者 | 原始文件字节，必须带 `Upload-Offset` | `204`，附新 `Upload-Offset`；完成时另附 `X-File-Id` |
| DELETE | `/api/v1/uploads/{id}` | 上传者 | 空 | `204`，放弃上传并释放预留配额 |

创建上传的请求示例为

```json
{"name":"photo.png","size":102400,"retention":"temporary","expires_in":"24h","folder_id":"<32位文件夹ID>"}
```

- `name` 必填，去除首尾空白后为 1–255 字节，控制字符非法。
- `size` 必须大于零，默认最大 8 GiB（8589934592 字节）。创建时检查账号配额和磁盘剩余空间。
- `folder_id` 可省略，省略或传 `root` 时上传到根目录。传文件夹 ID 时必须属于当前账号，上传完成后文件显示在该目录。断点续传沿用创建时选定的目录。
- `retention` 可省略，默认为 `temporary`。`persistent` 表示长期保留，必须省略 `expires_in`。
- 临时文件的 `expires_in` 可省略，默认 720 小时。采用 Go duration，例如 `30m`、`24h`、`720h`。上传接口的此字段使用小时表达天数。上限由配置决定，默认 30 天。过期时间从创建上传时起算。

`Upload` 响应形状为

```json
{"id":"<32位上传ID>","name":"photo.png","size":102400,"received":0,"expires_at":1790086400,"folder_id":"<32位文件夹ID>"}
```

长期保留时省略 `expires_at`，根目录上传省略 `folder_id`。这里采用 JSON 创建会话和偏移续写协议。当前接口没有完整 tus OPTIONS、Upload-Metadata 或 Tus-Resumable 协商，接入 tus SDK 时需适配创建和请求流程。

推荐客户端顺序如下。

1. 保存创建响应中的 ID、声明大小和 Location。
2. 按序发送 PATCH，每次带上已确认的 `Upload-Offset`，请求体为对应分片的原始字节。可用 `Content-Type: application/offset+octet-stream`。
3. 收到 `204` 后读取响应头中的新偏移。完成时记录 `X-File-Id`，随后通过文件详情接口读取元数据。
4. 网络失败或收到 `409 upload_offset_mismatch` 后，先 HEAD 查询服务端偏移，再从该位置继续。进度查询会等待同一上传正在处理的 PATCH 完成，避免截断在途数据。
5. 最后一次 PATCH 响应丢失时，HEAD 可能返回 `404 upload_not_found`，此时查询 `/api/v1/files/{上传ID}` 确认是否已经完成。

同账号未超时的未完成上传按 `transfer.upload_concurrency` 限制数量（默认 2），跨设备、跨会话共享，重启后仍生效。创建上传超限返回 `429 upload_concurrency`，不占用配额；完成、取消或空闲超时会释放名额。暂停但尚未超时的上传仍占用名额，超时上传不能继续写入。

同一上传的 HEAD、PATCH、DELETE 按上传 ID 串行处理。PATCH 会在提交偏移前同步文件内容。恢复时按已提交偏移与磁盘大小协调，丢弃未提交的尾部，再继续写入。客户端应让每个分片大小小于代理请求体限制，且不超过剩余文件大小。超出声明剩余大小的请求体只有前面的剩余字节会被读取，客户端应主动保证精确切片。

空 PATCH 在上传尚未完成时返回 `400 invalid_input`。偏移非负整数格式错误返回 `400 invalid_offset`。已完成或已放弃的上传再查询或删除返回 `404`。未完成上传默认在 24 小时无活动后回收。完成响应无需再调用 finalize 接口。

## 私有文件夹

| 方法 | 路径 | 鉴权 | 请求 | 成功响应 |
|---|---|---|---|---|
| GET | `/api/v1/folders` | 登录 | `parent_id?`、`cursor?`、`limit?` 默认 50，范围 1–100 | `200 {"items":[Folder],"breadcrumbs":[Folder],"next_cursor":string或null}` |
| POST | `/api/v1/folders` | 登录 | `{"parent_id":"root","paths":[["项目资料"],["项目资料","图片"]]}` | `200 {"items":[Folder]}` |

- `parent_id` 省略或传 `root` 时查询或创建根目录下的路径。传文件夹 ID 时以该文件夹为起点。查询只返回直接子文件夹，按名称升序排列。面包屑从根目录下的第一级文件夹到当前目录，根目录的面包屑为空数组。翻页须沿用相同的 `parent_id`。
- `Folder` 包含 `id`、`name`、`created_at`，根目录下的文件夹省略 `parent_id`。
- 每次创建接受 1–100 条相对路径，每个数组元素是一级文件夹名称。名称最长 255 字节，全空白、`.`、`..`、斜杠、反斜杠和控制字符无效。含已有父目录在内最多 64 层。
- 同一父目录下，完全同名的文件夹会复用。响应的 `items` 与请求的 `paths` 一一对应，各项为该路径的末级文件夹。目录创建完成后，逐文件调用上传接口并传入对应的 `folder_id`。同目录内的同名文件独立保存。

## 私有文件

| 方法 | 路径 | 鉴权 | 请求 | 成功响应 |
|---|---|---|---|---|
| GET | `/api/v1/files` | 登录 | `folder_id?`，`kind?`（逗号分隔分类），`sort?`（`date` 或 `type`），`cursor?`，`limit?` 默认 50，范围 1–100 | `200 {"items":[File],"next_cursor":string或null}` |
| GET | `/api/v1/files/{id}` | 文件所有者 | 无 | `200 File` |
| PATCH | `/api/v1/files/{id}` | 文件所有者 | `{"name":"new.png","retention":"persistent"}`，至少一项 | `200 File` |
| DELETE | `/api/v1/files/{id}` | 文件所有者 | 空 | `204`，删除文件记录和分享指针，磁盘内容进入删除队列 |
| GET | `/api/v1/files/{id}/content` | 文件所有者 | 可带 Range、If-Range | `200` 或 `206` 文件字节 |
| GET | `/api/v1/files/{id}/thumb` | 文件所有者 | 无 | `200` JPEG 缩略图；无法生成时 `204`（不返回 404） |
| GET | `/api/v1/files/{id}/media` | 文件所有者 | 无 | `200 MediaInfo`；非媒体或无法解析时 `204`（不返回 404） |
| POST | `/api/v1/files/{id}/preview-url` | 文件所有者 | 空 | `200 PreviewURL` |

`sort=date` 为默认值，按上传日期从新到旧排序。`sort=type` 按服务端检测的内容类型排序，同类型内按上传日期从新到旧排序；同一秒上传的文件按 ID 稳定排序。翻页须沿用相同的 `sort`、`folder_id` 和 `kind`，切换时从无游标的第一页重新请求。

`kind` 是后端结合魔数探测的 `content_type` 与文件名后缀生成的轻量分类，固定为 12 个小写值之一：`other`、`text`、`code`、`image`、`video`、`audio`、`pdf`、`document`、`archive`、`executable`、`model`、`font`（与桌面端分类一致，重命名文件时自动重算；`content_type` 仍严格按魔数检测，不影响预览域 `/p/` 的安全白名单）。查询参数 `kind` 支持单选或多选（如 `kind=image,video`）。

**魔数一致性与伪装文件告警（`risk` 字段）**：上传时服务端额外探测 Windows PE（`MZ` + `0x3C` 偏移 `PE\0\0`）、Windows 快捷方式（`.lnk`）、Linux ELF、macOS Mach-O（含 32/64 位与通用 Fat 二进制，避开 Java `.class` 误报）、`.deb`/`.rpm` 与 `#!` 脚本魔数，并与文件名交叉比对；正常文件省略 `risk`，发现异常时在 `File`、`PublicFile`、`ShareInfo` 中返回以下告警值并**自动禁止服务端缩略图（`/thumb` 返 `204`）、禁止 `ffprobe`（`/media` 返 `204`）及禁止在线预览（`415`）**：

- `spoofed`：真实魔数为可执行程序或快捷方式，但文件名披了非程序后缀（如 `.png` 内装 PE/ELF/Mach-O），同时强制剥夺原分类并归为 `executable`。
- `double_ext`：双扩展名诱饵（如 `合同.pdf.exe`、`照片.jpg.lnk`、`报表.xlsx.bat`）。
- `mismatch`：声称是强魔数格式（如 `.png`/`.jpg`/`.gif`/`.webp`/`.pdf`/`.mp4`/`.webm`/`.zip` 等），但真实文件头不匹配；剥夺假冒标签并按真实魔数归类（ZIP 封装的 `.docx`/`.3mf` 等合法格式不误报）。重命名时服务端同步重算 `kind` 与 `risk`。

`folder_id=root` 只返回根目录中的文件。传文件夹 ID 只返回该目录下的直接文件。省略 `folder_id` 时沿用旧接口行为，返回当前账号的全部文件。

切回 `temporary` 会从修改时刻按默认保留期重新计时。文件详情为

```json
{"id":"<32位文件ID>","name":"photo.png","size":102400,"sha256":"<64位十六进制摘要>","content_type":"image/png","kind":"image","retention":"temporary","expires_at":1790086400,"created_at":1790000000,"updated_at":1790000000,"downloads":2,"public":false,"shares":0,"folder_id":"<32位文件夹ID>"}
```

缩略图只对图片、视频和音频（内嵌封面）生成，由容器内的 ffmpeg 在首次请求时渲染成最长边 320px 的 JPEG 并缓存；PDF 不生成缩略图。生成失败或类型不支持时返回 `204` 空响应，前端回退到扩展名色块。

媒体元信息（`/api/v1/files/{id}/media`）支持音频、视频和光栅图片（不含 SVG），由容器内的 `ffprobe` 在首次请求时提取并持久化缓存于 SQLite，文件删除时自动级联清理。该接口不受账号级 `thumbnails` 封面开关影响；非媒体或无法解析的文件返回 `204` 空响应（不返回 `404`），成功响应带 `Cache-Control: private, max-age=31536000, immutable`。`MediaInfo` 按实际存在的字段省略空项，示例如下：

```json
{
  "kind": "audio",
  "format": "FLAC",
  "duration": 263.412,
  "bitrate": 982,
  "tags": {
    "title": "夜航星",
    "artist": "不才",
    "album": "三体",
    "album_artist": "不才",
    "date": "2020-01-01",
    "year": 2020,
    "track": 1,
    "track_total": 10
  },
  "audio": {
    "codec": "FLAC",
    "sample_rate": 44100,
    "channels": 2,
    "bits_per_sample": 16,
    "bitrate": 982,
    "tracks": 1
  }
}
```

视频和光栅图片还会返回 `video`（`codec`、`width`、`height`、`fps`、`bitrate`、`bit_depth`、`rotation`），其中 `width`/`height` 已按容器显示旋转矩阵（`rotation` 为顺时针角度 `0`/`90`/`180`/`270`）换算为展示尺寸；音频内嵌封面不会计入 `video`。含内嵌字幕轨道的视频会返回 `subtitles` 轨数。

长期文件省略 `expires_at`，根目录文件省略 `folder_id`。`v13` 起新上传的文件在 `File` 中额外返回原始上传保留时长 `upload_retention_seconds`（如 `86400`/`604800`/`2592000`，永久上传为 `0`，重命名与切换保留策略不修改此值；`v13` 之前的历史文件省略该字段）。`downloads` 统计配置日志保留窗口内的私有、公开和取件下载记录，默认窗口为 90 天，Range 请求也会计入。`shares` 是未撤销的分享数量，可能包含已到期但尚有记录的链接。

## 共享剪切板

同账号所有设备共享的小段文本，不占空间配额、不落盘。条目按创建时间倒序返回，同一秒内按写入顺序。

| 方法 | 路径 | 鉴权 | 请求 | 成功响应 |
|---|---|---|---|---|
| GET | `/api/v1/clipboard` | 登录 | `cursor?`，`limit?` 默认 50，范围 1–100 | `200 {"items":[Clip],"next_cursor":string或null}` |
| POST | `/api/v1/clipboard` | 登录 | `{"content":"...","retention?":"temporary"|"persistent","expires_in?":"24h"|"168h"|"720h"}`（1–8192 字节；临时须传三档之一，永久或省略 `retention` 须省略 `expires_in`） | `201 Clip` |
| DELETE | `/api/v1/clipboard/{id}` | 条目所有者 | 空（已到期视作不存在返 `404`） | `204` |

```json
{"id":"<32位十六进制ID>","content":"文本内容","created_at":1790000000,"expires_at":1790086400}
```

永久及历史剪切板记录省略 `expires_at`；`GET /api/v1/clipboard` 先按 `expires_at IS NULL OR expires_at > now` 过滤再分页；后台维护任务在启动与周期巡检时自动销毁到期原文并通过 SSE 通知同账号在线设备。

内容原样保存，首尾空白只用于判空；客户端渲染前必须做 HTML 转义。删除不存在的条目返回 `404 clip_not_found`，内容为空、含 NUL 或超过 8192 字节返回 `400 invalid_input`。

## 公开区

公开区的列表、下载和预览签发都需要登录。

| 方法 | 路径 | 请求 | 成功响应 |
|---|---|---|---|
| GET | `/api/v1/public` | `kind?`（逗号分隔分类），`cursor?`，`limit?` 默认 30，范围 1–100 | `200 {"items":[PublicFile],"next_cursor":string或null}` |
| PUT | `/api/v1/files/{id}/public` | 所有者实名发布，空请求体 | `200 PublicFile`，重复发布保持最初发布时间；若原为匿名则切换为实名 |
| PUT | `/api/v1/files/{id}/public/anonymous` | 所有者匿名发布，空请求体 | `200 PublicFile`，返回 `anonymous: true` 且隐藏 `owner`（置为空串），重复发布保持最初发布时间；私有 `File` 中对应标记 `public_anonymous: true` |
| DELETE | `/api/v1/files/{id}/public` | 所有者撤下（含匿名发布），空请求体 | `204`，中断公开入口的在途传输 |
| GET | `/api/v1/public/{id}/content` | 可带 Range、If-Range | `200` 或 `206` 文件字节 |
| GET | `/api/v1/public/{id}/media` | 无 | `200 MediaInfo`；非媒体或无法解析时 `204`（不返回 404） |
| POST | `/api/v1/public/{id}/preview-url` | 空 | `200 PreviewURL` |

`PublicFile` 的字段为

```json
{"id":"<文件ID>","name":"photo.png","size":102400,"sha256":"<摘要>","content_type":"image/png","kind":"image","owner":"alice","published_at":1790000000,"expires_at":null,"updated_at":1790000000,"downloads":1}
```

公开列表过滤过期文件。`expires_at` 对长期文件为 null。撤下后旧的公开预览链接失效，所有者私有入口和其他有效分享仍按各自权限工作。重复撤下返回 `404 not_found`。公开区媒体元信息（`/api/v1/public/{id}/media`）需登录，与私有 `/media` 共用同一套 `MediaInfo` 结构和 `204` 语义；未发布、已撤下或已过期文件返回 `404` / `410`。

## 取件链接

| 方法 | 路径 | 鉴权 | 请求 | 成功响应 |
|---|---|---|---|---|
| POST | `/api/v1/files/{id}/shares` | 文件所有者 | `{"requires_code":true,"expires_in":"7d"}` | `201 CreatedShare` |
| GET | `/api/v1/shares` | 登录 | 无分页参数 | `200 {"items":[Share]}` |
| DELETE | `/api/v1/shares/{sid}` | 分享所有者 | 空 | `204`，撤销并中断该分享的在途传输 |
| GET | `/api/v1/s/{token}` | 可匿名 | 无 | `200 ShareInfo` |
| POST | `/api/v1/s/{token}/unlock` | 登录 | `{"code":"<取件码>"}` | `200 {"unlocked":true,"share_id":1}` |
| GET | `/api/v1/s/{token}/content` | 登录，带码链接需解锁 | 可带 Range、If-Range | `200` 或 `206` 文件字节 |
| POST | `/api/v1/s/{token}/preview-url` | 登录，带码链接需解锁 | 空 | `200 PreviewURL` |

创建时 `requires_code` 默认 false。`expires_in` 可省略，支持 `7d` 和 `24h`，有效期取请求值、配置上限、文件剩余寿命和 30 天中的较早值。取件码与登录账号绑定，解锁后同一账号的其他会话可以读取。

`Share` 包含以下字段。创建时额外返回 `code`，只在需要取件码时出现，之后无法重新取回明文。

```json
{"id":1,"token":"<32位取件令牌>","url":"https://transit.example.com/s/<token>","file_id":"<文件ID>","file_name":"photo.png","requires_code":true,"created_at":1790000000,"expires_at":1790604800,"downloads":0,"code":"<取件码，仅创建时出现>"}
```

`url` 指向前端页面 `/s/{token}`。页面需由前端实现，并请求 `/api/v1/s/{token}` 获取数据。分享列表返回未撤销的记录，可包含已过期链接，前端可按 `expires_at` 显示状态。当前 `downloads` 按文件汇总取件下载，多条指向同一文件的链接会显示相同统计。

带码且未解锁时，`ShareInfo` 隐藏文件字段。

```json
{"share_id":1,"owner":"alice","expires_at":1790604800,"requires_code":true,"unlocked":false}
```

无取件码或已解锁时，增加 `file_id`、`name`、`size`、`content_type`、`kind`，并将 `unlocked` 设为 true。匿名用户可查看无取件码的链接信息，实际下载和签发预览仍需登录。

## 预览域

主站三个 `preview-url` 接口均返回

```json
{"url":"https://view.example.com/p/<file_id>?e=<unix秒>&u=<user_id>&k=owner&n=<nonce>&s=<signature>","expires_in":300}
```

`expires_in` 的默认值对图片和 PDF 为 300 秒，对视频为 7200 秒。签名 URL 是短期访问凭证，前端应完整使用返回的 URL，适用于图片 src、视频 src 或 PDF 链接。该链接无需 Cookie 或 Bearer，也不会设置 Cookie。复制链接可在到期前使用其中已签名的授权。

| 方法 | 路径 | 请求 | 成功响应 |
|---|---|---|---|
| GET | `/p/{file_id}`，仅 preview_origin | 必填 `e,u,k,n,s`，支持 Range、If-Range | `200` 或 `206` 文件字节 |
| HEAD | `/p/{file_id}`，仅 preview_origin | 同上 | 同 GET 响应头，无响应体 |

签名同时绑定文件 ID、账号 ID、scope、到期时间和 nonce。`k` 为 `owner`、`public` 或 `share:<分享ID>`。重复的签名参数、篡改或过期签名返回 `403 invalid_preview_signature`。

每次请求重新检查签名账号仍存在且有效，并检查相应权限。owner 必须仍拥有文件，public 必须仍已发布，share 必须仍有效且该账号具备取件权限。文件过期、删除、撤销公开或作废分享后，旧 URL 的后续请求会失败。公开撤下仅中断公开范围的在途传输，作废分享中断对应分享范围，删除文件中断该文件各入口的在途传输。

允许 inline 的 MIME 类型为 JPEG、PNG、GIF、WebP、PDF、MP4、WebM。类型由上传内容检测。HTML、SVG 和其他类型签发或读取预览时返回 `415 not_previewable`。成功响应包含 `Content-Disposition: inline`、`X-Content-Type-Options: nosniff`、`Referrer-Policy: no-referrer`、`Cache-Control: no-store`、ETag 和 Range 支持。私有、公开、取件下载与预览共用账号下载并发限制，默认合计最多 3 个在途请求（含 Range 和 HEAD），跨设备共享；超限返回 `429 download_concurrency`，请求结束释放名额。

预览 Host 上的账号、上传等 API 返回 `404`。主站 Host 上的 `/p/` 也返回 `404`。预览 Host 的写请求不提供业务处理。HTTP 健康检查仍遵守下节的本机来源限制。

## 下载与错误处理

三个 `/content` 下载入口使用 `Content-Disposition: attachment`。可用 `Range: bytes=0-1023` 获取 `206`，可用文件 SHA-256 对应的带双引号 ETag 发 `If-Range`。不可满足的 Range 返回 `416`。完整下载通常是 `200`，缓存条件满足时可能是 `304`。前端应处理文件撤销导致的中途连接中断。

| 状态 | 常见 error.code | 客户端处理 |
|---|---|---|
| 400 | `invalid_json`、`invalid_input`、`invalid_offset`、`invalid_limit`、`invalid_cursor` | 修正请求格式或参数 |
| 400 | `invalid_folder` | 检查目录 ID、名称、层级或查询游标 |
| 400 | `invalid_code` | 邀请码、重置码或取件码无效或过期 |
| 400 | `invalid_confirmation` | 删号确认短语必须完全匹配 |
| 400 | `invalid_client_ip` | 受信反代缺少合法 X-Real-IP，需检查部署 |
| 401 | `unauthenticated`、`invalid_credentials` | 重新登录或提示凭据错误 |
| 403 | `quota_exceeded` | 空间配额不足，先删除文件或申请调整 |
| 403 | `invalid_origin`、`untrusted_source`、`forbidden` | 检查同源、代理或本机访问限制 |
| 403 | `account_frozen`、`account_banned`、`invalid_password` | 账号被冻结、被封禁或删号密码错误 |
| 403 | `unlock_required` | 完成取件码解锁 |
| 403 | `invalid_preview_signature`、`preview_forbidden` | 重取预览链接或提示权限已失效 |
| 404 | `not_found`、`file_not_found`、`upload_not_found`、`folder_not_found`、`notice_not_found` | 资源不存在、权限不符或上传已完成 |
| 409 | `username_taken` | 更换用户名 |
| 409 | `upload_offset_mismatch` | HEAD 获取服务端偏移后续传 |
| 410 | `share_expired`、`share_revoked` | 文件或分享已过期、分享已撤销 |
| 413 | `file_too_large` | 声明文件大小超过后端上限；代理 413 还可能表示分片过大 |
| 415 | `not_previewable` | 提供下载操作 |
| 429 | `control_rate_limited`、`ip_cooldown`、`pickup_locked`、`upload_concurrency`、`download_concurrency` | 按 Retry-After 等待或减少并发 |
| 500 | `content_missing`、`internal_error` | 内容缺失或服务错误，记录操作上下文 |
| 503 | `protection_unavailable` | 服务防护状态暂不可用，稍后重试 |
| 507 | `insufficient_storage` | 服务器磁盘空间不足 |

较长 IP 封禁可能返回 `403 ip_banned`，并在 error 内包含 `banned_until`。部分限流响应包含 `warning`。控制接口默认每 10 秒 50 次，失败登录和扫描会单独累计。重试应考虑 Retry-After，避免持续重放错误请求。


## 管理员接口

管理员接口挂在 `/api/v1/admin/*` 下，复用主站登录态（Bearer 或 Cookie + Origin 校验）并受控制面速率防护；未登录返回 `401`，非 `role: "admin"` 账号返回 `403 forbidden`。

- **严格隐私边界**：HTTP 管理员接口只负责**发码、用户治理（信息/登录天数/流量/配额/实时限速/角色/冻结·解冻/封号·解封/踢下线/通知）与 IP 防护/审计**，**绝不开放**跨账户查看/删除文件、撤下他人公开文件、彻底删号、含文件名的传输明细或磁盘 `fsck`/备份操作；这类深层运维仅限宿主机通过 `docker exec -u 0 transit transitctl ...` 执行。
- **首个管理员授权**：在宿主机执行 `transitctl user role <用户名> admin --reason "..."`；之后已登录管理员可在 HTTP 端升降他人角色（不能修改、冻结、封禁或踢下线自己，也不能降级/锁定最后一名活跃管理员，管理员不能通过 `/api/v1/account` 自删）。
- **单管理员登录互斥**：全站任意时刻最多保留 **1 个活跃管理员会话**。任意管理员账号登录成功时，事务内原子撤销先前所有管理员会话（并通过 SSE 提醒旧端刷新）；提权某账号为 `admin` 时会撤销其原有普通会话，要求其重新登录。
- **服务端实时限速**：`upload_limit_bps` / `download_limit_bps` 单位为字节/秒（`0` 表示不限速），按账号共享令牌桶跨并发总量生效，覆盖上传、私有/公开/取件下载与 `/p/` 预览，且管理员修改后对在途连接实时生效。
- **全量审计**：所有管理写操作强制落 `root_audit`（记录 `actor` 如 `admin:alice` 或 `root`、`action`、`target`、`reason`）并同步输出到服务日志。

| 方法 | 路径 | 请求体或查询参数 | 成功响应 |
|---|---|---|---|
| GET | `/api/v1/admin/overview` | 无 | `200 Overview`，用户（正常/冻结/封禁/管理员）、会话、文件数、磁盘、封禁 IP、全站累计与近 7/30 天流量 |
| GET | `/api/v1/admin/traffic` | `days`（`1`/`7`/`15`/`30`）、`tz_offset_minutes`（`-720`–`840`） | `200 TrafficSeries`，按整点截止 `[start, end)` 分桶的上传/下载字节时序（含 `complete` 与历史缺口 `null` 语义） |
| GET | `/api/v1/admin/system` | 无 | `200 SystemMetrics`，1 秒缓存快照：`cpu_percent`、`rss_bytes`、`temperature_c`、`uptime_seconds`、`sampled_at` |
| GET | `/api/v1/admin/config` | 无 | `200 ConfigView`，只读展示 `config.toml` 当前生效限制参数 |
| GET | `/api/v1/admin/users` | `q?`、`status?`（`active`/`frozen`/`banned`）、`role?`（`user`/`admin`）、`inactive?`（如 `90d`）、`sort?`（`id`/`used`/`created`/`last_login`/`traffic`/`login_days`）、`cursor?`、`limit?` | `200 {"items":[AdminUser],"next_cursor":string或null}` |
| GET | `/api/v1/admin/users/{id}` | 无 | `200 AdminUser`，含状态、登录天数、终身及近 7/30 天流量、当前上下行限速、配额与活跃会话数（不含文件名） |
| PATCH | `/api/v1/admin/users/{id}/quota` | `{"quota_bytes":10737418240,"reason":"...","notify":true}`（`notify` 默认 `true`） | `200 AdminUser` |
| PATCH | `/api/v1/admin/users/{id}/rate-limit` | `{"upload_limit_bps":5242880,"download_limit_bps":10485760,"reason":"...","notify":true}`（至少一项，`0` 为不限速） | `200 AdminUser`，实时生效于在途连接 |
| PATCH | `/api/v1/admin/users/{id}/role` | `{"role":"admin","reason":"..."}` | `200 AdminUser` |
| POST | `/api/v1/admin/users/{id}/freeze` | `{"reason":"..."}` | `200 AdminUser`，临时冻结、撤销会话并掐断在途传输 |
| POST | `/api/v1/admin/users/{id}/unfreeze` | `{"reason":"..."}`（可空） | `200 AdminUser`，解除冻结 |
| POST | `/api/v1/admin/users/{id}/ban` | `{"reason":"..."}` | `200 AdminUser`，封禁账号、撤销会话并掐断在途传输 |
| POST | `/api/v1/admin/users/{id}/unban` | `{"reason":"..."}`（可空） | `200 AdminUser`，解除封禁 |
| POST | `/api/v1/admin/users/{id}/reset-code` | `{"reason":"..."}`（可空） | `201 {"id":"...","code":"...","expires_at":...}` |
| POST | `/api/v1/admin/users/{id}/revoke-sessions` | `{"reason":"..."}`（可空） | `200 {"revoked":2}` |
| POST | `/api/v1/admin/users/{id}/notice` | `{"message":"..."}`（1–2000 字节） | `201 {"id":1}`，通过 SSE 提醒目标用户 |
| POST | `/api/v1/admin/notices/broadcast` | `{"message":"..."}`（1–2000 字节） | `201 {"recipients":10}`，向全部活跃用户发送通知 |
| GET | `/api/v1/admin/invites` | `status?`（`all`/`active`/`used`/`expired`）、`limit?` | `200 {"items":[InviteView]}`，兼容旧端，不暴露邀请码明文或哈希 |
| POST | `/api/v1/admin/invites` | `{"expires_in":"7d","reason":"..."}`（均可选） | `201 {"id":"...","code":"...","expires_at":...}` |
| DELETE | `/api/v1/admin/invites/{id}` | `{"reason":"..."}`（可空） | `204`，事务内软作废 `active` 邀请码（记录 `revoked_at`），已用/已废/已到期返 `409` |
| GET | `/api/v1/admin/codes` | `kind?`（`all`/`invite`/`reset`）、`status?`（`all`/`active`/`used`/`expired`/`revoked`）、`cursor?`、`limit?`；或重复 `key={kind}:{id}`（≤100） | `200 {"items":[CodeView],"next_cursor":string或null}`，统一发码历史与按键批量刷新 |
| DELETE | `/api/v1/admin/reset-codes/{id}` | `{"reason":"..."}`（可空） | `204`，事务内软作废 `active` 密码重置码，已用/已废/已到期返 `409` |
| GET | `/api/v1/admin/ips` | `banned_only?`（`true`/`false`） | `200 {"items":[IPView]}` |
| POST | `/api/v1/admin/ips/ban` | `{"ip":"203.0.113.7","days":7,"reason":"..."}` | `200 IPView` |
| POST | `/api/v1/admin/ips/unban` | `{"ip":"203.0.113.7","reason":"..."}` | `200 IPView` |
| GET | `/api/v1/admin/audit` | `actor?`、`action?`、`cursor?`、`limit?` | `200 {"items":[AuditEntry],"next_cursor":string或null}` |

## 实时事件（SSE）

| 方法 | 路径 | 鉴权 | 成功响应 |
|---|---|---|---|
| GET | `/api/v1/events` | 登录 | `200 text/event-stream` |

连接成功后先发一条 `event: resync`，之后同账号任一设备的文件、文件夹、公开区、分享、剪切板或封面开关发生变更时发 `event: change`（`data` 为空对象）；每 25 秒发送 `: ping` 心跳。客户端收到任何事件后重新拉取当前页面数据即可，事件本身不带业务数据。同一账号最多 4 条并发流，超出返回 `429 stream_concurrency`。反代必须关闭响应缓冲（后端已发送 `X-Accel-Buffering: no`，NPM 默认配置可直接工作）。

## 健康检查

`GET /healthz` 成功返回 `200` 空体，仅允许后端进程所见的 loopback 来源。Docker 部署使用容器内的 `transit healthcheck`。宿主机访问映射出的 `127.0.0.1:8080/healthz` 可能在容器内表现为网桥来源并返回 `403`。

## 前端最小示例

以下示例在与后端主站相同的 origin 下执行。

```js
const loginResponse = await fetch('/api/v1/login', {
  method: 'POST',
  headers: { 'Content-Type': 'application/json' },
  body: JSON.stringify({ username, password }),
});
if (!loginResponse.ok) throw new Error(`登录失败 ${loginResponse.status}`);

const listResponse = await fetch('/api/v1/files?folder_id=root&limit=50');
if (!listResponse.ok) throw new Error(`列表读取失败 ${listResponse.status}`);
const page = await listResponse.json();

const previewResponse = await fetch(`/api/v1/files/${fileId}/preview-url`, {
  method: 'POST',
});
if (!previewResponse.ok) throw new Error(`预览失败 ${previewResponse.status}`);
const preview = await previewResponse.json();
imageElement.src = preview.url;
```

上传时可用 `file.slice(offset, end)` 作为 PATCH 的 body。使用 XMLHttpRequest 或支持进度事件的客户端显示当前请求的发送进度，服务端 HEAD 返回已提交偏移。文件发送完成后仍需等待 PATCH 的成功响应。

## 联调与部署

主站提供账号、目录及文件接口，预览域提供带签名的预览链接。浏览器页面地址、`public_origin`、反代 Host 和 HTTPS 端口需匹配。NPM 网络、站点和访问检查见 [README.md](README.md)。

网页使用 8 MiB 分片上传，应用默认单文件上限为 8 GiB。脚本客户端须让分片小于代理单请求体限制。普通上传、下载和预览入口都受账号并发限制，预览读取计入下载并发，下载历史记录私有、公开和取件下载。8 GiB 完整传输仍待验收。
