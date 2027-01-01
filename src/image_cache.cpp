#include "image_cache.h"
#include "app_data_dir.h"
#include "fs_api.h"
#include "transfer_checkpoint.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <mutex>
#include <random>
#include <thread>

namespace station::image_cache {
namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Entry = fs_api::FileEntry;
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;
using image_exchange::Ready;
constexpr auto grace = 2min; // Drop targets may open the path after DoDragDrop.
constexpr auto lifetime = 15min;
constexpr std::uint64_t budget = 256ull * 1024 * 1024;
constexpr std::size_t slots = 32;

bool expired(const Entry& file) {
    return file.expires_at && file.expires_at <= std::time(nullptr);
}

fs::path safe_name(const Entry& file) {
    if (!fs_api::valid_folder_name(file.name)) return {};
    auto name = fs::path(std::u8string(file.name.begin(), file.name.end()));
    if (!fs_api::checkpoint::regular_name(name.native()) ||
        name.native().find_first_of(L"\u061c\u200e\u200f\u202a\u202b\u202c\u202d\u202e\u2066\u2067\u2068\u2069") != std::wstring::npos)
        return {};
    const auto type = classify_file(file.name, file.content_type);
    if (type.kind != FileKind::Image || !image_exchange::supported_extension(type.extension)) return {};
    return name;
}

fs::path root() {
    auto parent = fs::temp_directory_path();
    if (!parent.has_filename()) parent = parent.parent_path();
    if (!fs_api::checkpoint::safe_path(parent, true)) return {};
    return parent / (std::wstring(app_data_dir) + L"-images");
}

Handle open_path(const fs::path& path, DWORD access, DWORD share, bool directory = false, bool create = false) {
    auto raw = CreateFileW(path.c_str(), access, share, nullptr, create ? CREATE_NEW : OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | (directory ? FILE_FLAG_BACKUP_SEMANTICS : 0), nullptr);
    if (raw == INVALID_HANDLE_VALUE) return {nullptr, CloseHandle};
    Handle result(raw, CloseHandle);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(raw, &info) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory ||
        (!directory && info.nNumberOfLinks != 1)) result.reset();
    return result;
}

// No registry of paths and no recursive deletion. The folder name binds a
// retained file to its volume, file ID, creation time, write time and length.
std::wstring folder_key(const UploadStamp& s) {
    return L"v1-" + std::to_wstring(s.volume) + L"-" + std::to_wstring(s.index) + L"-" +
           std::to_wstring(s.created) + L"-" + std::to_wstring(s.written) + L"-" + std::to_wstring(s.size);
}

bool erase_owned(const fs::path& path) {
    auto dir = path.parent_path();
    if (!fs_api::checkpoint::safe_path(dir, true)) return false;
    auto parent = open_path(dir, DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, true);
    if (!parent) return false;
    auto file = open_path(path, DELETE | FILE_READ_ATTRIBUTES, 0);
    UploadStamp stamp{};
    if (!file || !fs_api::read_upload_stamp(file.get(), stamp) || folder_key(stamp) != dir.filename()) return false;
    FILE_DISPOSITION_INFO remove{TRUE};
    if (!SetFileInformationByHandle(file.get(), FileDispositionInfo, &remove, sizeof(remove))) return false;
    file.reset();
    SetFileInformationByHandle(parent.get(), FileDispositionInfo, &remove, sizeof(remove));
    return true;
}

// Only abandoned directories need a disk scan. A prior instance might still
// own the clipboard. Do not open it or read another application's filenames.
int sweep(bool manual) {
    if (IsClipboardFormatAvailable(CF_HDROP)) return 0;
    const auto base = root();
    if (base.empty() || !fs_api::checkpoint::safe_path(base, true)) return 0;
    auto pin = open_path(base, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, true);
    if (!pin) return 0;
    const auto before = fs::file_time_type::clock::now() - (manual ? grace : 24h);
    int removed = 0;
    for (const auto& item : fs::directory_iterator(base)) {
        const auto& dir = item.path();
        if (!dir.filename().native().starts_with(L"v1-") || !fs_api::checkpoint::safe_path(dir, true)) continue;
        std::error_code ec;
        if (item.last_write_time(ec) >= before || ec) continue;
        fs::directory_iterator first(dir, ec);
        if (ec || first == fs::directory_iterator{}) continue;
        const auto path = first->path();
        first.increment(ec);
        if (!ec && first == fs::directory_iterator{} && erase_owned(path)) ++removed;
    }
    return removed;
}

struct Disk {
    fs::path path;
    Handle pin{nullptr, CloseHandle};
    bool handed_off = false;
    bool erase() {
        pin.reset();
        return !path.empty() && erase_owned(path);
    }
    ~Disk() {
        if (!handed_off) try { erase(); } catch (...) {}
    }
};

struct Request {
    Entry file;
    std::uint64_t session;
    std::shared_ptr<Disk> disk;
    std::stop_source stop;
    std::atomic<bool> done{false};
    Ready image;
    std::string error;
};

std::string fetch(Request& job) {
    const auto base = root();
    if (base.empty()) return "图片临时目录不可用";
    fs::create_directory(base);
    auto parent = open_path(base, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, true);
    if (!parent) return "无法打开图片临时目录";
    std::random_device rng;
    const auto part = base / (L"pending-" + std::to_wstring(rng()) + L"-" + std::to_wstring(rng()) + L".tmp");
    // Claim before HTTP opens the stream. Deny name replacement even while
    // waiting for response headers or while a cancelled request winds down.
    auto pin = open_path(part, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, false, true);
    UploadStamp initial{};
    if (!pin || !fs_api::read_upload_stamp(pin.get(), initial)) return "无法创建图片临时文件";
    struct Partial {
        const fs::path& path;
        Handle& pin;
        UploadStamp initial;
        bool moved = false;
        ~Partial() {
            if (moved) return;
            pin.reset();
            auto h = open_path(path, DELETE | FILE_READ_ATTRIBUTES, 0);
            UploadStamp s{};
            if (h && fs_api::read_upload_stamp(h.get(), s) && s.volume == initial.volume &&
                s.index == initial.index && s.created == initial.created) {
                FILE_DISPOSITION_INFO remove{TRUE};
                SetFileInformationByHandle(h.get(), FileDispositionInfo, &remove, sizeof(remove));
            }
        }
    } partial{part, pin, initial};
    const auto stop = job.stop.get_token();
    auto error = fs_api::download_image(job.file, job.session, part, stop);
    if (!error.empty() || stop.stop_requested()) return error;
    UploadStamp s{};
    if (!fs_api::read_upload_stamp(pin.get(), s) || s.size != std::uint64_t(job.file.size_bytes))
        return "图片传输不完整";
    auto folder = base / folder_key(s);
    auto path = folder / safe_name(job.file);
    if (path.native().size() >= MAX_PATH) path = folder / ("image." + job.file.type.extension);
    auto disk = std::make_shared<Disk>();
    if (!CreateDirectoryW(folder.c_str(), nullptr)) return "无法创建图片目录";
    auto dir = open_path(folder, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, true);
    pin.reset();
    if (!dir || !MoveFileW(part.c_str(), path.c_str())) {
        dir.reset();
        RemoveDirectoryW(folder.c_str());
        return "无法保存图片临时文件";
    }
    partial.moved = true;
    disk->path = std::move(path);
    disk->pin = open_path(disk->path, GENERIC_READ, FILE_SHARE_READ);
    UploadStamp check{};
    if (!disk->pin || !fs_api::read_upload_stamp(disk->pin.get(), check) || folder_key(check) != folder.filename())
        return "图片临时文件已变化";
    job.disk = std::move(disk);
    return {};
}

struct Cached {
    std::shared_ptr<Disk> disk;
    Entry file;
    std::uint64_t session;
    Clock::time_point used;
    DWORD clipboard = 0;
};

// Only the UI touches active and files. A single worker and a replaceable
// queue slot bound memory even when users rapidly start and abort drags.
class Cache {
    std::mutex mutex;
    std::condition_variable changed;
    std::shared_ptr<Request> pending;
    bool exiting = false, scan = true;
    Clock::time_point next_scan{};
    std::thread worker;

    void run() {
        for (;;) {
            std::shared_ptr<Request> job;
            {
                std::unique_lock lock(mutex);
                changed.wait(lock, [&] { return exiting || pending || scan; });
                if (exiting) return;
                job = std::move(pending);
                if (!job) scan = false;
            }
            if (!job) {
                try { sweep(false); } catch (...) {}
                continue;
            }
            try {
                if (!job->disk && !job->stop.stop_requested()) job->error = fetch(*job);
                if (job->disk && !job->stop.stop_requested()) {
                    job->image = image_exchange::prepare(job->disk->path, job->error);
                    if (!job->image && job->error.empty()) job->error = "无法读取图片";
                }
            } catch (...) { job->error = "无法准备图片，请稍后重试"; }
            job->done.store(true);
        }
    }

public:
    std::vector<Cached> files;
    std::shared_ptr<Request> active;
    std::weak_ptr<Disk> last;

    Cache() : worker([this] { run(); }) {}
    ~Cache() {
        cancel_request();
        {
            std::lock_guard lock(mutex);
            exiting = true;
        }
        changed.notify_one();
        worker.join();
    }
    void cancel_request() {
        if (active) active->stop.request_stop();
        active.reset();
        last.reset();
    }
    void dispatch() {
        {
            std::lock_guard lock(mutex);
            pending = active;
        }
        changed.notify_one();
    }
    void schedule_scan() {
        if (Clock::now() < next_scan) return;
        next_scan = Clock::now() + 15min;
        {
            std::lock_guard lock(mutex);
            scan = true;
        }
        changed.notify_one();
    }
    int trim(bool manual) {
        int count = 0;
        const auto now = Clock::now();
        const auto seq = GetClipboardSequenceNumber();
        std::erase_if(files, [&](Cached& item) {
            if (item.disk.use_count() > 1 || (item.clipboard && item.clipboard == seq)) return false;
            const auto keep = manual || !item.session ? grace : lifetime;
            if (now - item.used < keep) return false;
            if (item.disk->erase()) ++count;
            return true;
        });
        return count;
    }
};

Cache& cache() {
    static Cache state;
    return state;
}
} // namespace

bool supported(const Entry& file) {
    return !file.id.empty() && file.id != "." && file.id != ".." && file.risk.empty() &&
           file.size_bytes > 0 && std::uint64_t(file.size_bytes) <= image_exchange::max_bytes &&
           file.type.kind == FileKind::Image && image_exchange::supported_extension(file.type.extension) &&
           (file.public_owner.empty() || file.type.preview == ServerPreview::Image) &&
           !expired(file) && !safe_name(file).empty();
}

void request(const Entry& file) {
    auto& c = cache();
    c.cancel_request();
    auto job = std::make_shared<Request>();
    c.active = job;
    job->file = file;
    job->session = fs_api::image_session();
    if (!supported(file)) {
        job->error = file.size_bytes>static_cast<long long>(image_exchange::max_bytes) ?
            "图片超过 32 MiB，请先下载原文件" : "此图片不支持复制或拖出，请先下载原文件";
        job->done.store(true);
        return;
    }
    c.trim(false);
    std::uint64_t total = file.size_bytes;
    for (auto& item : c.files) {
        total += item.file.size_bytes;
        // Public access may have been revoked since the previous gesture.
        if (file.public_owner.empty() && item.session == job->session && item.file == file)
            job->disk = item.disk;
    }
    if (!job->disk && (c.files.size() >= slots || total > budget)) {
        c.trim(true);
        total = file.size_bytes;
        for (auto& item : c.files) total += item.file.size_bytes;
        if (c.files.size() >= slots || total > budget) {
            job->error = "短时间内传递的图片过多，请稍后再试";
            job->done.store(true);
            return;
        }
    }
    c.dispatch();
}

Ready poll(std::string& error) {
    error.clear();
    auto& c = cache();
    auto job = c.active;
    if (!job || !job->done.load()) return {};
    if (job->error.empty()) {
        auto listed = fs_api::listed_image(job->file, job->session);
        if (!listed) return {};
        if (!*listed || expired(job->file)) job->error = "文件列表已变化，请刷新后再试";
    }
    c.active.reset();
    if (!job->error.empty()) {
        error = std::move(job->error);
        return {};
    }
    auto now = Clock::now();
    if (!job->disk->handed_off) {
        c.files.push_back({job->disk, std::move(job->file), job->session, now});
        job->disk->handed_off = true;
    } else {
        for (auto& item : c.files) if (item.disk == job->disk) item.used = now;
    }
    c.last = job->disk;
    return std::move(job->image);
}

void copied() {
    auto& c = cache();
    auto disk = c.last.lock();
    for (auto& item : c.files)
        if (item.disk == disk) item.clipboard = GetClipboardSequenceNumber();
}

void cancel() { cache().cancel_request(); }

void reset() {
    auto& c = cache();
    c.cancel_request();
    // Keep just the local lease and byte count for outstanding external
    // reads. prune() or clear() can release it as soon as the grace ends.
    for (auto& item : c.files) {
        item.session = 0;
        const auto size = item.file.size_bytes;
        item.file = {};
        item.file.size_bytes = size;
    }
}

void prune() {
    cache().trim(false);
    cache().schedule_scan();
}

int clear() {
    reset();
    int count = cache().trim(true);
    try { count += sweep(true); } catch (...) {}
    return count;
}

} // namespace station::image_cache
