#pragma once

#include "captions.h"
#include "picture.h"

namespace cine {
enum Page { playback_page, caption_page, audio_page, picture_page };
inline constexpr std::array<const char*,4> page_titles{"播放", "字幕", "音频", "画面"};
inline constexpr std::array<int,4> page_icons{play_icon, caption_icon, audio_icon, picture_icon};

enum PictureAction {
    set_fit = 1100, turn_right, flip_x, set_zoom, set_brightness, set_contrast,
    set_saturation, focus_control, compare_original, reset_picture
};

struct ConsolePrefs {
    Captions captions;
    Picture picture;
    int page = playback_page;
    int direction = 1;
    int focused = 0;
    bool operator==(const ConsolePrefs&) const = default;
};

// Temporary presentation state must not survive Esc, a mode change or
// a pointer cancellation, even if the original slider is already unmounted.
inline ConsolePrefs release_controls(ConsolePrefs p) {
    p.focused = 0;
    p.picture.comparing = false;
    return p;
}

// HomeLab has one live movie. Only durable display choices travel with it.
// Pointer capture, open menus, keyboard focus and temporary comparison do not.
struct Presentation {
    ConsolePrefs prefs;
    int mode = 0;
};
inline thread_local Presentation presentation;
inline void remember(const ConsolePrefs& prefs, int mode) {
    presentation = {release_controls(prefs), mode};
}
inline void clear_presentation() { presentation = {}; }

inline Captions fit_captions(Captions c, float width, float height) {
    c.size = std::min(c.size, std::clamp(int(std::min(height / 16, width / 23)),14,23));
    return c;
}

inline ConsolePrefs adjust(ConsolePrefs p, int action, float value) {
    auto& frame = p.picture;
    const int v = int(std::round(value));
    switch (action) {
    case choose_page:
        p.direction = v > p.page ? 1 : -1;
        p.page = std::clamp(v,0,3);
        return release_controls(p);
    case set_fit: frame.fit = std::clamp(v,0,2); break;
    case turn_right: frame.rotation += 90; break;
    case flip_x: frame.mirror = !frame.mirror; break;
    case set_zoom: frame.zoom = std::clamp(v,50,200); break;
    case set_brightness: frame.bright = std::clamp(v,-50,50); break;
    case set_contrast: frame.contrast = std::clamp(v,-50,50); break;
    case set_saturation: frame.saturation = std::clamp(v,-100,100); break;
    case focus_control: p.focused = v; break;
    case compare_original:
        frame.comparing = v != 0;
        p.focused = frame.comparing ? compare_original : 0;
        break;
    case reset_picture: frame = {}; p.focused = 0; break;
    default: p.captions = change_style(p.captions,action,value); break;
    }
    return p;
}
inline std::string setting_label(int value, bool percent) {
    if (percent) return std::to_string(value) + "%";
    return (value > 0 ? "+" : "") + std::to_string(value);
}
} // namespace cine
