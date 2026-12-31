#pragma once

#include "upload_stamp.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace station::organizer {

struct UploadPreview {
    std::string path; // Relative UTF-8, with '/' separators, including the selected folder.
    bool directory;
    std::uint64_t size;
    std::size_t source = 0; // Zero-based selection index. Separate roots may have identical names.
    std::filesystem::path local; // Absolute file path for the transfer queue. Empty for directories.
    UploadStamp stamp{}; // Only nonempty files enter the directory transfer queue.
};

struct UploadPlan {
    std::size_t files = 0, folders = 0, skipped = 0, empty_files = 0;
    std::uint64_t bytes = 0;
    int depth = 0; // Deepest relative folder level. Files alone add no levels.
    std::string label, error;
    // Parents precede children. On failure there is no partial result to import.
    std::shared_ptr<const std::vector<UploadPreview>> preview;
};

struct ScanState;
struct Scan {
    std::shared_ptr<ScanState> state;
    bool active() const { return bool(state); }
    bool ready() const;
    void cancel() const;
    UploadPlan result() const;
};

// Inspect one explicit selection, never enumerate descendants on the UI thread.
enum class SourceKind { invalid, file, directory, link };
SourceKind inspect_source(const std::filesystem::path& path);

// Metadata only. Copies share the scan. Dropping the last handle cancels it.
Scan scan_upload(std::vector<std::filesystem::path> paths, int parent_depth = 0);

} // namespace station::organizer
