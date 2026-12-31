#pragma once

#include <filesystem>
#include <memory>
#include <string>

namespace relaypdf {
// A downloaded preview is borrowed by the viewer, including password retries.
// Its original name is display metadata only, never a local filesystem path.
struct Source {
    std::filesystem::path path;
    std::string title;
    std::shared_ptr<void> lifetime;
    bool empty() const { return path.empty(); }
    bool operator==(const Source&) const = default;
};
} // namespace relaypdf
