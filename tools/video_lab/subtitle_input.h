#pragma once

#include <filesystem>

namespace cine {

// Call these on the player UI thread. Polling also enables native drag and
// drop once the window exists. Offscreen views have no native input.
void pick_subtitle();
bool drop_hovered();
std::filesystem::path poll_subtitle_input();
void shutdown_subtitle_input();

} // namespace cine
