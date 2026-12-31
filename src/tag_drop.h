#pragma once

#include <optional>
#include <utility>

namespace station::tag_drop {

// y is relative to the visible tag list in client DIPs. An ineligible row
// still has a position for edge scrolling, but must never start an upload.
struct Target {
    float y = -1;
    int id = -1;
    bool released = false;
    bool operator==(const Target&) const = default;
    bool sidebar() const { return y >= 0; }
    bool accepts_files() const { return !sidebar() || id != -1; }
};

// The workspace supplies a captureless resolver for favorites and manual
// tags only. Both native input paths run on the UI thread of the home HWND.
using Hit = int (*)(float);
struct Sidebar {
    void* owner = nullptr;
    Hit hit = nullptr;

    Target at(void* window, float x, float y, float width, float height) const {
        // Match shelf_width, HomeFrame, the 22 DIP gutter and AccountDock.
        if (!hit || owner != window || width < 1080 || height < 654 ||
            x < 36 || x >= 206 || y < 144 || y >= height-80-62) return {};
        const float local = y - 144;
        const int id = hit(local);
        return {local, id == 1 || id < -1 ? id : -1};
    }
};
inline thread_local Sidebar sidebar;

// FileRow/GalleryCard deliver a drag_download action synchronously. A value
// here means sidebar feedback or a tag drop. An empty result keeps the normal
// Shell destination path, including its Save As fallback.
inline thread_local std::optional<Target> pending;
inline std::optional<Target> take() { return std::exchange(pending, std::nullopt); }

} // namespace station::tag_drop
