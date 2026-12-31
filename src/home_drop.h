#pragma once

#include "tag_drop.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <vector>

namespace station::home_drop {

struct Event {
    bool hovering = false;
    // Only a completed drop carries files. Enter/leave never start an upload.
    std::vector<std::filesystem::path> paths;
    tag_drop::Target tag;
    // Only populated for a completed drop. A mixed selection must not send
    // a link through the ordinary file-only fast path.
    bool has_folders = false;
    bool has_links = false;
    bool needs_scan() const { return has_folders || has_links; }
};

struct Input;
using Link = std::shared_ptr<Input>;

// UI thread only. Reset the link when the home view becomes unavailable.
// Destroying the native window also disconnects the receiver.
Link listen(void* owner, std::function<void(Event)> deliver, tag_drop::Hit hit = nullptr);

// A player may own the same HWND during the home/player transition.
void suspend_for_player(void* owner, bool suspended);

} // namespace station::home_drop
