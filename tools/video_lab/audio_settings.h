#pragma once

#include "transport.h"
#include <algorithm>

namespace cine {
inline std::string audio_choice_label(const State& s, bool output) {
    if (!s.audio) return "无音轨";
    const int selected = output ? s.output_id : s.audio_track;
    if (const auto* item = (output ? s.outputs : s.audio_tracks).find(selected)) return item->name;
    if (output) return selected == 0 ? "跟随系统" : "设备已断开";
    return "默认音轨";
}

// Hardware and track ids are sparse. Stagger by display order, and leave
// offscreen entries ready for scrolling even on machines with many outputs.
inline int audio_choice_row(const State& s, bool output, int id) {
    return std::clamp((output ? s.outputs : s.audio_tracks).index(id), 0, 5);
}
} // namespace cine
