#pragma once

#include <filesystem>

namespace rehearsal {
// Poll on the UI thread while the music surface owns the window, including
// while paused. Release its picker and drop target on return to the files.
void pick_lyrics();
std::filesystem::path poll_lyrics();
bool drag_hovered();
bool picker_open();
void close_input();
} // namespace rehearsal
