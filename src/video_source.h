#pragma once

#include <filesystem>
#include <memory>
#include <string>

namespace station {
// Keep the preview file alive until both the main and hover decoders close.
// The server's display name is independent of the private local path.
struct VideoSource {
    std::filesystem::path path;
    std::string title;
    std::shared_ptr<void> lifetime;
    bool empty() const { return path.empty(); }
    bool operator==(const VideoSource&) const = default;
};
} // namespace station
