#pragma once

#include "player.h"
#include "timeline_layout.h"

namespace cine {
// Video controls and display preferences share the UI event route. Never
// forward a display-only command to the decoder, including the hover decoder.
enum DisplayAction {
    choose_page = 1000, font_size, bottom_margin, text_outline, text_backing,
    ink_color, reset_caption_style, show_preview, toggle_screen
};

struct Captions {
    int size = 23;
    int margin = 6;
    int ink = 0;
    bool outlined = true;
    bool backing = false;
    bool operator==(const Captions&) const = default;
};

inline Captions change_style(Captions c, int action, float value) {
    switch (action) {
    case font_size: c.size = std::clamp(int(std::round(value)), 16, 36); break;
    case bottom_margin: c.margin = std::clamp(int(std::round(value)), 2, 22); break;
    case text_outline: c.outlined = !c.outlined; break;
    case text_backing: c.backing = !c.backing; break;
    case ink_color: c.ink = int(value); break;
    case reset_caption_style: return {};
    }
    return c;
}

inline std::string track_title(const State& s) {
    if (s.subtitle_busy && s.tracks.empty()) return "正在加载…";
    if (const auto* track = s.tracks.find(s.active_track)) return track->name;
    return "关闭字幕";
}
inline std::string offset_label(int ms) {
    char text[28];
    std::snprintf(text, sizeof(text), "%s%.1f s", ms > 0 ? "+" : "", ms / 1000.0);
    return text;
}

// Keep the first line prominent in bilingual cues. Preserve all other lines.
inline std::string primary(const std::string& cue) {
    return cue.substr(0,cue.find('\n'));
}
inline std::string secondary(const std::string& cue) {
    const auto first = cue.find('\n');
    return first == std::string::npos ? std::string{} : cue.substr(first+1);
}
struct Edge { int id; float x, y; };
inline constexpr std::array<Edge, 8> edge_samples{{
    {0,-1,0}, {1,1,0}, {2,0,-1}, {3,0,1},
    {4,-.75f,-.75f}, {5,.75f,-.75f}, {6,-.75f,.75f}, {7,.75f,.75f}
}};

inline float picture_height(const State& s, float width, float height) {
    if (s.width <= 0 || s.height <= 0) return height;
    return std::min(height, width*s.height/s.width);
}
inline float natural_margin(const State& s, float width, float height, int margin) {
    const float picture = picture_height(s,width,height);
    return (height-picture)*0.5f + picture*margin*0.01f;
}
inline CaptionBand caption_band(const State& s, float width, float height, int margin, int mode, float measured) {
    if (s.subtitle_text.empty()) return {height, height};
    const float bottom = height - std::max(natural_margin(s,width,height,margin),
                                           subtitle_floor(mode,height,margin,false));
    return {bottom - measured, bottom};
}
} // namespace cine
