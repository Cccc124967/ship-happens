#pragma once

// A single UI thread owns the main window and its attached viewers.
// Standalone readers use the normal timing without loading a home catalog.
namespace lab {
inline thread_local int motion_mode = 0;
inline bool animated() { return motion_mode != 2; }
inline int duration(int ms) { return !animated() ? 0 : motion_mode == 1 ? ms * 2 / 3 : ms; }
}
