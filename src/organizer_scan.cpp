#include "organizer_scan.h"
#include "upload_path.h"

#include <algorithm>
#include <chrono>
#include <future>
#include <limits>
#include <stop_token>
#include <thread>
#include <utility>

namespace station::organizer {
namespace {
namespace fs = std::filesystem;

UploadPlan failed(std::string error, std::size_t skipped = 0) {
    UploadPlan plan;
    plan.error = std::move(error);
    plan.skipped = skipped;
    return plan;
}

std::string filename(const fs::path& path) {
    const auto name = path.filename().u8string();
    return {name.begin(), name.end()};
}

// Keep the Win32 long-path prefix out of the preview and transfer checkpoint.
fs::path extended(const fs::path& local) {
    return fs::path(L"\\\\?\\" + local.native());
}
} // namespace

SourceKind inspect_source(const fs::path& path) {
    if (!path.is_absolute() || !path.has_filename() || path.root_name().native().size() != 2 ||
        GetDriveTypeW(path.root_path().c_str()) == DRIVE_REMOTE) return SourceKind::invalid;
    // Explicit items can be beneath a junction. Stop at the first reparse
    // point, before asking Windows about any item on its far side.
    auto prefix = extended(path.root_path().make_preferred());
    DWORD flags = 0;
    for (const auto& part : path.relative_path()) {
        if (!fs_api::checkpoint::regular_name(part.native())) return SourceKind::invalid;
        prefix /= part;
        flags = GetFileAttributesW(prefix.c_str());
        if (flags == INVALID_FILE_ATTRIBUTES || (flags & FILE_ATTRIBUTE_DEVICE)) return SourceKind::invalid;
        if (flags & FILE_ATTRIBUTE_REPARSE_POINT) return SourceKind::link;
    }
    return (flags & FILE_ATTRIBUTE_DIRECTORY) ? SourceKind::directory : SourceKind::file;
}

namespace {
struct Scanner {
    std::stop_token stop;
    int parent_depth;
    std::size_t source = 0;
    UploadPlan plan;
    std::vector<UploadPreview> rows;

    std::string visit(const fs::path& path, const std::string& parent, int depth) {
        if (stop.stop_requested()) return "已取消扫描";
        WIN32_FILE_ATTRIBUTE_DATA data{};
        const auto name = filename(path);
        const auto relative = parent.empty() ? name : parent + "/" + name;
        const auto full = extended(path);
        if (!GetFileAttributesExW(full.c_str(), GetFileExInfoStandard, &data))
            return "无法读取项目 · " + relative;
        if (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            ++plan.skipped;
            return {};
        }
        if (!fs_api::checkpoint::regular_name(path.filename().native()) || !fs_api::valid_folder_name(name))
            return "文件或文件夹名称不符合要求 · " + relative;
        if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            if (data.dwFileAttributes & FILE_ATTRIBUTE_DEVICE) return "不是普通文件 · " + relative;
            // The transfer and restore APIs use ordinary drive-letter paths.
            // Reject an unsupported path before creating remote directories.
            if (path.native().size() >= MAX_PATH && GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
                return "本地文件路径过长，请缩短路径后重试 · " + relative;
            UploadStamp stamp{};
            if (data.nFileSizeHigh || data.nFileSizeLow) {
                // No file contents are read or locked while preparing the preview.
                const auto file = CreateFileW(full.c_str(), FILE_READ_ATTRIBUTES,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                    FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                if (file == INVALID_HANDLE_VALUE) return "无法读取文件信息 · " + relative;
                const std::unique_ptr<void, decltype(&CloseHandle)> close(file, CloseHandle);
                if (!fs_api::read_upload_stamp(file, stamp)) return "无法核对文件信息 · " + relative;
            }
            const auto size = stamp.size;
            if (size > (std::numeric_limits<std::uint64_t>::max)() - plan.bytes)
                return "所选文件总大小超出范围";
            ++plan.files;
            if (!size) ++plan.empty_files;
            plan.bytes += size;
            rows.push_back({relative, false, size, source, path, stamp});
            return {};
        }
        if (parent_depth + depth >= 64) return "目标目录与所选文件夹合计超过 64 层 · " + relative;
        ++plan.folders;
        plan.depth = (std::max)(plan.depth, depth + 1);
        rows.push_back({relative, true, 0, source});
        // Keep empty directories. Close the iterator before descending and
        // preserve deterministic sibling order across filesystems.
        std::vector<fs::path> children;
        std::error_code ec;
        for (fs::directory_iterator it(full, ec), end; !ec && it != end; it.increment(ec)) {
            if (stop.stop_requested()) return "已取消扫描";
            children.push_back(it->path().filename());
        }
        if (ec) return "无法读取文件夹 · " + relative;
        std::sort(children.begin(), children.end());
        for (const auto& child : children) {
            auto error = visit(path / child, relative, depth + 1);
            if (!error.empty()) return error;
        }
        return {};
    }

    UploadPlan run(const std::vector<fs::path>& paths) {
        if (parent_depth < 0 || parent_depth > 64) return failed("目标目录层级无效");
        for (source = 0; source < paths.size(); ++source) {
            if (stop.stop_requested()) return failed("已取消扫描");
            auto path = paths[source];
            path.make_preferred();
            const auto kind = inspect_source(path);
            if (kind == SourceKind::invalid) return failed("无法访问所选项目，请拖入本机文件或文件夹");
            if (kind == SourceKind::link) { ++plan.skipped; continue; }
            auto error = visit(path, {}, 0);
            if (!error.empty()) return failed(std::move(error), plan.skipped);
        }
        if (rows.empty()) return failed(plan.skipped ? "已跳过链接，没有可导入的项目" : "没有可导入的项目",
                                        plan.skipped);
        plan.label = rows.front().path;
        if (paths.size() > 1) plan.label += " 等";
        plan.preview = std::make_shared<const std::vector<UploadPreview>>(std::move(rows));
        return std::move(plan);
    }
};
} // namespace

struct ScanState {
    std::stop_source stop;
    std::shared_future<UploadPlan> future;
    ~ScanState() { stop.request_stop(); }
};

Scan scan_upload(std::vector<std::filesystem::path> paths, int parent_depth) {
    auto state = std::make_shared<ScanState>();
    // A packaged task keeps the result independent of the UI lifetime. No
    // widget references or file contents leave the worker, and releasing
    // the last handle never blocks window teardown on directory I/O.
    std::packaged_task<UploadPlan()> work(
        [paths = std::move(paths), parent_depth, stop = state->stop.get_token()] {
            return Scanner{stop, parent_depth}.run(paths);
        });
    state->future = work.get_future().share();
    try { std::thread(std::move(work)).detach(); }
    catch (const std::system_error&) {
        std::promise<UploadPlan> fallback;
        state->future = fallback.get_future().share();
        fallback.set_value(failed("无法启动文件扫描，请稍后重试"));
    }
    return {std::move(state)};
}

bool Scan::ready() const {
    return state && state->future.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

void Scan::cancel() const {
    if (state) state->stop.request_stop();
}

UploadPlan Scan::result() const {
    if (!state || state->stop.stop_requested()) return failed("已取消扫描");
    try { return state->future.get(); }
    catch (const std::exception&) { return failed("无法扫描所选项目，请检查路径与访问权限"); }
}
} // namespace station::organizer
