// 文件中转站 · 客户端 API 层（v0：静态 C++ 网络层）
// 约束：本层不触碰任何 UI 对象，内部状态由互斥量保护。
// 网络请求是同步的，由桌面端的后台任务调用。原生文件选择框在窗口线程打开。
#pragma once

#include "file_type.h"
#include "upload_retention.h"
#include "upload_stamp.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace music { struct Source; }
namespace station::login_memory { struct Form; }
namespace http { struct Transfer; }
namespace relaypdf { struct Source; }
namespace station { struct VideoSource; }

namespace fs_api {

// Only the worker touches live state. Queue snapshots may read the immutable
// serialized checkpoint while a transfer is active, without taking a network lock.
struct DownloadResume {
    std::shared_ptr<void> staging;
    bool capacity_limited = false;
    std::atomic<std::shared_ptr<const std::string>> checkpoint;
};
void snapshot_download(DownloadResume& resume, const std::filesystem::path& path);
bool snapshot_new_download(DownloadResume& resume, const std::filesystem::path& path);
struct UploadResume {
    std::shared_ptr<void> state;
    bool capacity_limited = false;
    bool directory_import = false;
    std::optional<station::UploadStamp> import_stamp;
    std::atomic<std::shared_ptr<const std::string>> checkpoint;
};
struct FileEntry;
std::string transfer_checkpoint(const UploadResume& resume);
std::string transfer_checkpoint(const DownloadResume& resume);
bool restore_upload(UploadResume& resume, const std::string& data, const std::filesystem::path& path,
                    const std::string& folder, station::UploadRetention retention);
bool restore_download(DownloadResume& resume, const std::string& data, const std::filesystem::path& path,
                      const FileEntry& file);
// Only after stopping the worker and committing the queue to disk.
void retain_download(DownloadResume& resume);
std::string upload_resumable(const std::filesystem::path& path, const std::string& folder,
                             station::UploadRetention retention, UploadResume& resume, http::Transfer& transfer);
std::string discard_upload(UploadResume& resume);
bool upload_pending(const UploadResume& resume);
// Read after the worker ends. Empty unless this login confirmed the final file.
std::string completed_upload_id(const UploadResume& resume);

// 服务器地址，例如 "http://127.0.0.1:8080"，结尾斜杠会被忽略。
void set_base_url(const std::string& url);  // In-memory override for tests.
// Login page only. Returns an empty string after the new setting is persisted.
std::string save_server_url(const std::string& url);
std::string base_url();

struct PingResult {
    bool online;
    std::string message;
};
PingResult ping();

// 登录。成功返回空串，失败返回中文原因。
std::string login(const std::string& username, const std::string& password,
                  const std::string& expected_server = {});
std::string login(const station::login_memory::Form& form, std::string& warning);
enum class AccountAction { Register, ResetPassword };
std::string submit_account(AccountAction action, const std::string& username,
                           const std::string& code, const std::string& password, std::string* warning = nullptr);
std::string logout();
bool logged_in();
std::string current_user();

struct RestoredSession {
    std::string user;
    std::optional<bool> service_online;  // 没有缓存凭据时尚未探测。
    bool expired=false;
};
RestoredSession restore_session();

inline constexpr char anonymous_publisher[] = "匿名用户";

struct FileEntry {
    std::string id;
    std::string name;
    std::string size_text;
    std::string content_type;
    station::FileType type = station::classify_file(name, content_type);
    std::string folder_id;
    long long size_bytes = 0, created_at = 0, updated_at = 0, expires_at = 0, downloads = 0, shares = 0;
    bool persistent = false, is_public = false;
    // Only confirmed temporary upload choices (1, 7 or 30). Never inferred from timestamps.
    int upload_retention_days = -1;
    // Only GET /public returns an owner. A private file with is_public=true
    // still belongs to the private catalog and uses the owner routes.
    std::string public_owner;
    long long published_at = 0;
    std::string risk;
    // Publication mode is independent of download scope. Only a nonempty
    // public_owner selects GET /public, including anonymous_publisher.
    bool anonymous = false;
    bool operator==(const FileEntry&) const = default;
};

// Unix timestamps in seconds. Empty folder ids mean root, zero read_at means unread.
struct Folder {
    std::string id, name, parent_id;
    long long created_at = 0;
    bool operator==(const Folder&) const = default;
};
// Bind a folder operation at confirmation time. Even a new login to the
// same account must not continue a previous user's write or take its result.
class FolderSession {
public:
    FolderSession();
    bool current() const;
    std::string prepare(const std::string& parent_id, const std::vector<std::string>& paths,
                        std::map<std::string,std::string>& ids, std::vector<Folder>& folders,
                        std::stop_token cancel = {}) const;
private:
    std::uint64_t generation = 0;
};
struct Quota {
    long long quota_bytes = 0, used_bytes = 0, unread_notices = 0;
    bool thumbnails = false;
    bool operator==(const Quota&) const = default;
};
struct Notice {
    long long id = 0, at = 0, read_at = 0;
    std::string message;
    bool operator==(const Notice&) const = default;
};
struct Clip {
    std::string id, content;
    long long created_at = 0, expires_at = 0; // Unix seconds, zero expiry means permanent.
    bool operator==(const Clip&) const = default;
};
struct Share {
    long long id = 0, created_at = 0, expires_at = 0, downloads = 0;
    std::string url, file_id, file_name;
    bool requires_code = false;
    bool operator==(const Share&) const = default;
};

// The legacy console lists a single page. The workspace asks for the entire
// snapshot. All list outputs are replaced only after the last page succeeds.
std::string refresh_files(std::vector<FileEntry>* all = nullptr);
std::string list_public_files(std::vector<FileEntry>& files);
std::string list_folders(std::vector<Folder>& folders);
std::string create_folder(const std::string& name, const std::string& parent_id);
std::string quota(Quota& result);
std::string list_notices(std::vector<Notice>& notices);
std::string read_notice(long long id);
std::string list_clips(std::vector<Clip>& clips);
std::string add_clip(const std::string& content, station::UploadRetention retention);
std::string remove_clip(const std::string& id);
std::string list_shares(std::vector<Share>& shares);
std::string revoke_share(long long id);
std::string set_retention(const FileEntry& file, bool persistent);
std::string set_public(const FileEntry& file, bool publish, bool anonymous = false);
std::string thumbnail(const FileEntry& file, std::vector<unsigned char>& bytes);
std::string preview_image(const FileEntry& file, std::vector<unsigned char>& bytes);
// Original image exchange. Capture at the user's gesture, before dispatching
// a worker. A busy catalog returns nullopt so the UI can poll again.
std::uint64_t image_session() noexcept;
std::optional<bool> listed_image(const FileEntry& file, std::uint64_t session);
std::string download_image(const FileEntry& file, std::uint64_t session,
                           const std::filesystem::path& path, std::stop_token cancel);
std::string preview_pdf(const FileEntry& file, relaypdf::Source& source, std::stop_token cancel = {});
std::string prepare_video(const FileEntry& file, station::VideoSource& source, std::stop_token cancel = {});
// Quick playback needs the audio itself only, without companion lyric lookup.
std::string preview_music(const FileEntry& file, ::music::Source& source, std::stop_token cancel);

std::vector<FileEntry> file_entries();
std::filesystem::path pick_download_path(const FileEntry& file);
std::string download_to(const FileEntry& file, const std::filesystem::path& path, bool* success = nullptr,
                        const http::Transfer* transfer = nullptr, DownloadResume* resume = nullptr);
// Download a private working copy and, if unambiguous, its same-folder LRC.
// An empty error indicates success. The Source owns both temporary files.
std::string prepare_music(const FileEntry& file, ::music::Source& source);
// Download a new local PDF for editing. Neither the remote file nor any
// existing destination is modified. On success local_path is absolute.
std::string prepare_pdf(const FileEntry& file, const std::filesystem::path& destination,
                        std::filesystem::path& local_path);
std::string create_share_link(const FileEntry& file, std::string& link, bool requires_code = false,
                              const std::string& expires_in = {}, std::string* code = nullptr);
std::string delete_file(const FileEntry& file, bool* success = nullptr);

// 当前缓存的列表，每行一条 "名称 · 大小"。
std::vector<std::string> file_rows();

// 最近一次失败原因。
std::string last_error();

// 弹出系统文件选择框，返回所选路径；取消返回空串。
std::string pick_file();

// 分块上传状态机。由同一个任务驱动一次传输：
//   upload_begin(path)
//   while (!upload_done()) { upload_step(); progress = upload_progress(); }
//   upload_status() 给出结果或错误。
bool upload_begin(const std::string& path, const std::string& folder_id = {},
                  station::UploadRetention retention = station::UploadRetention::Month);
bool upload_done();
float upload_progress();
std::string upload_step(const http::Transfer* transfer = nullptr);
std::string upload_status();
bool upload_succeeded();

// 给列表里的某一行创建公开分享，并把链接复制到系统剪贴板。
// 返回要展示给用户的中文结果（成功时是链接本身）。
std::string share_row(const std::string& row);

// 删除列表里的某一行（服务端 DELETE）。返回中文结果。
std::string delete_row(const std::string& row);

// 下载列表里的某一行到用户选择的位置。返回中文结果。
std::string download_row(const std::string& row);

// 写入系统剪贴板（纯文本）。成功返回 true。
bool set_clipboard(const std::string& text);

}  // namespace fs_api
