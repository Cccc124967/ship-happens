#pragma once

#include "image_exchange.h"

namespace fs_api { struct FileEntry; }

namespace station::image_cache {

bool supported(const fs_api::FileEntry& file);

// UI thread. There is one outstanding gesture. A new one replaces it.
void request(const fs_api::FileEntry& file);
image_exchange::Ready poll(std::string& error);
void copied(); // Immediately after a successful clipboard handoff.
void cancel();
void reset();  // End the current workspace's reuse window.
void prune();
int clear();   // Keep active clipboard paths and recent external drops.

} // namespace station::image_cache
