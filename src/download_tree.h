#pragma once

#include "station_jobs.h"
#include <mutex>
#include <set>

namespace station {

// Parent 0 denotes the Shell drop target. All other indices are 1-based
// into folders, with parents appearing before children. No relative paths
// received from the service are ever interpreted as local paths.
struct DownloadTree {
    struct Folder { std::size_t parent; std::string name; };
    struct Leaf { std::size_t parent; fs_api::FileEntry file; };
    std::vector<Folder> folders;
    std::vector<Leaf> files;
};

// Shared between the window's ordinary downloads and destination preparation
// workers. Never hold this lock while doing filesystem or network I/O.
struct DownloadPaths {
    using Path=std::filesystem::path;
    struct Less {
        bool operator()(const Path& a,const Path& b) const;
    };
    bool claim(const Path& path) {
        std::lock_guard lock(mutex);
        return taken.insert(path).second;
    }
    void release(const Path& path) {
        std::lock_guard lock(mutex);
        taken.erase(path);
    }
private:
    std::mutex mutex;
    std::set<Path,Less> taken;
};

struct DirectoryIdentity {
    std::uint32_t volume;
    std::uint64_t index,created;
    bool operator==(const DirectoryIdentity&) const = default;
};
std::optional<DirectoryIdentity> directory_identity(const std::filesystem::path& path);

struct PreparedTree {
    struct Target {
        std::filesystem::path path;
        std::string label;
        std::shared_ptr<fs_api::DownloadResume> snapshot;
    };
    std::vector<Target> files;
    std::vector<std::pair<std::filesystem::path,DirectoryIdentity>> created;
    std::shared_ptr<DownloadPaths> reservations;
    // Until the queue accepts the whole batch, cancel/failure may release
    // only these reservations and the empty directories made by this attempt.
    ~PreparedTree();
};

struct TreeDownload {
    DownloadTree tree;
    DirectoryIdentity root{};
    std::shared_ptr<PreparedTree> prepared;
};
Job prepare_download_tree(std::shared_ptr<TreeDownload> request,std::filesystem::path root,
                          std::shared_ptr<DownloadPaths> paths);
} // namespace station
