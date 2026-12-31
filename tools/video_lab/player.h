#pragma once

#include "transport.h"
#include "svg_icon.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

namespace cine {
using saya::jmn::ImageSource;
enum Panel { no_panel, speed_menu, console_panel };

enum Control {
    play_icon, pause_icon, back5, ahead5, cone, wave_inner, wave_outer, mute_cross, expand, shrink,
    cycle, previous_frame, next_frame, keyboard, minimize, close_window,
    capsule, islands, ruler, adjustments, check, clear, caption_icon, down_arrow, add_file, left_arrow, minus_sign,
    audio_icon, headphones, guard_icon, picture_icon, rotate_icon, mirror_icon, compare_icon, immerse
};

#define VIDEO_ICON(ink, drawing) station::icons::from_svg( \
    "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24' " \
    "fill='none' stroke='" ink "' stroke-linecap='round' stroke-linejoin='round' stroke-width='1.8'>" \
    drawing "</svg>")
#define VIDEO_STROKE(id, drawing) case id: { \
    static const auto white = VIDEO_ICON("#FFFFFF", drawing); \
    static const auto dark = VIDEO_ICON("#192039", drawing); \
    return inverted ? dark : white; }
#define VIDEO_FILL(id, drawing) case id: { \
    static const auto white = VIDEO_ICON("none","<g fill='#FFFFFF'>" drawing "</g>"); \
    static const auto dark = VIDEO_ICON("none","<g fill='#192039'>" drawing "</g>"); \
    return inverted ? dark : white; }

inline ImageSource glyph(int id, bool inverted = false) {
    switch (id) {
    VIDEO_FILL(play_icon, "<path d='M5.7 4.9Q5.7 1.9 8.4 3.45L21 10.6Q23.2 12 21 13.4L8.4 20.55Q5.7 22.1 5.7 19.1Z'/>")
    VIDEO_FILL(pause_icon, "<rect x='5' y='3.6' width='5.2' height='16.8' rx='1.65'/><rect x='13.8' y='3.6' width='5.2' height='16.8' rx='1.65'/>")
    VIDEO_STROKE(back5, "<path d='M11 2 8 5l3 3M8 5h5a8.3 8.3 0 1 1-8.1 6.5'/><path stroke-width='1.55' d='M14.85 10.3H11.3l-.32 3q4.1-1.5 4.1 1.75 0 2.9-4.3 1.8'/>")
    VIDEO_STROKE(ahead5, "<path d='M13 2l3 3-3 3M16 5h-5a8.3 8.3 0 1 0 8.1 6.5'/><path stroke-width='1.55' d='M12.85 10.3H9.3l-.32 3q4.1-1.5 4.1 1.75 0 2.9-4.3 1.8'/>")
    VIDEO_STROKE(cone, "<path d='M3 9H6L12 4.5v15L6 15H3Q2 15 2 14v-4q0-1 1-1Z'/>")
    VIDEO_STROKE(wave_inner, "<path d='M16 8.5a5 5 0 0 1 0 7'/>")
    VIDEO_STROKE(wave_outer, "<path d='M19 5.5a9.2 9.2 0 0 1 0 13'/>")
    VIDEO_STROKE(mute_cross, "<path d='M16.5 9.5l5 5m-5 0 5-5'/>")
    VIDEO_STROKE(immerse, "<rect x='2.5' y='4.5' width='19' height='15' rx='3'/><path d='M6 8.5h12v7H6z' fill='#fff' stroke='none'/>")
    VIDEO_STROKE(expand, "<path stroke-width='2.2' d='M4 9V5Q4 4 5 4H9M15 4H19Q20 4 20 5V9M20 15V19Q20 20 19 20H15M9 20H5Q4 20 4 19V15'/>")
    VIDEO_STROKE(shrink, "<path stroke-width='2.2' d='M4 9H9V4M15 4V9H20M20 15H15V20M9 20V15H4'/>")
    VIDEO_STROKE(cycle, "<path d='M3 11V9a3 3 0 0 1 3-3h14l-3-3m3 3-3 3m4 4v2a3 3 0 0 1-3 3H4l3 3m-3-3 3-3'/>")
    VIDEO_STROKE(previous_frame, "<path d='M4 5v14M19 5 8 12l11 7z'/>")
    VIDEO_STROKE(next_frame, "<path d='M20 5v14M5 5l11 7-11 7z'/>")
    VIDEO_STROKE(keyboard, "<rect x='1.6' y='5' width='20.8' height='14' rx='3'/><path d='M5.8 9h.01M10 9h.01M14 9h.01M18.2 9h.01M5.8 12.4h.01M10 12.4h.01M14 12.4h.01M18.2 12.4h.01M9 15.7h6'/>")
    VIDEO_STROKE(minimize, "<path d='M5 12h14'/>")
    VIDEO_STROKE(close_window, "<path d='M5 5l14 14M19 5 5 19'/>")
    VIDEO_STROKE(capsule, "<rect x='1.5' y='7' width='21' height='10' rx='5'/><path stroke-width='3.6' d='M7 12h.01'/><path d='M12 12h6'/>")
    VIDEO_STROKE(islands, "<circle cx='12' cy='12' r='4.4'/><path stroke-width='4' d='M2.8 12h.01M21.2 12h.01'/>")
    VIDEO_STROKE(adjustments, "<path d='M3 5.5h9m4.5 0H21M3 12h4m4.5 0H21M3 18.5h11m4.5 0H21'/><circle cx='14.25' cy='5.5' r='2.25'/><circle cx='9.25' cy='12' r='2.25'/><circle cx='16.25' cy='18.5' r='2.25'/>")
    VIDEO_STROKE(check, "<path stroke-width='2.5' d='M4.5 12.5 10 18l10-12'/>")
    VIDEO_STROKE(clear, "<path d='M4 5v5h5M4.3 10a8 8 0 1 1 1 7'/>")
    VIDEO_STROKE(caption_icon, "<rect x='2' y='4.5' width='20' height='15' rx='3'/><path d='M5.5 11h3m3.5 0h6.5m-13 4h6m3.5 0h3.5'/>")
    VIDEO_STROKE(down_arrow, "<path d='m6 9 6 6 6-6'/>")
    VIDEO_STROKE(left_arrow, "<path d='m14.5 5-7 7 7 7'/>")
    VIDEO_STROKE(add_file, "<path d='M5 12h14M12 5v14'/>")
    VIDEO_STROKE(minus_sign, "<path d='M5 12h14'/>")
    VIDEO_STROKE(audio_icon, "<path d='M3 10v4m4.5-8v12M12 3v18m4.5-13v8M21 10v4'/>")
    VIDEO_STROKE(headphones, "<path d='M3 15v-3a9 9 0 0 1 18 0v3'/><rect x='3' y='12' width='5' height='8' rx='2'/><rect x='16' y='12' width='5' height='8' rx='2'/>")
    VIDEO_STROKE(guard_icon, "<path d='M12 2c3 2 5 3 8 3v6c0 5-3 8-8 11-5-3-8-6-8-11V5c3 0 5-1 8-3Zm-4 10 3 3 5-6'/>")
    VIDEO_STROKE(picture_icon, "<rect x='2' y='4' width='20' height='16' rx='4'/><path d='m4 18 5-6 4 4 3-3 5 5'/><circle cx='15.5' cy='8.5' r='1.3'/>")
    VIDEO_STROKE(rotate_icon, "<path d='M3 10a9 9 0 0 1 17-2m0-5v5h-5'/><rect x='5' y='12' width='14' height='9' rx='2'/>")
    VIDEO_STROKE(mirror_icon, "<path d='M12 2v4m0 4v4m0 4v4M8 6l-6 12h6Zm8 0 6 12h-6Z'/>")
    VIDEO_STROKE(compare_icon, "<path d='M12 2v20M9 5H5q-2 0-2 2v10q0 2 2 2h4m6-14h4q2 0 2 2v10q0 2-2 2h-4M15 9h3m-3 3h3m-3 3h3'/>")
    VIDEO_STROKE(ruler, "<path stroke-width='2.25' d='M3 8v8m4.5-10v12M12 9v6m4.5-10v14M21 8v8'/>")
    default: return {};
    }
}
#undef VIDEO_ICON
#undef VIDEO_STROKE
#undef VIDEO_FILL

// A soft vignette behind the top controls, in screen coordinates.
inline ImageSource shade() {
    static const auto source = [] {
        std::array<std::uint8_t, 256*4> pixels{};
        for (int i=0; i<256; ++i) {
            const double a = 0.55 * std::pow(1-i/255., 2.0);
            pixels[4*i] = std::uint8_t(11*a);
            pixels[4*i+1] = std::uint8_t(13*a);
            pixels[4*i+2] = std::uint8_t(27*a);
            pixels[4*i+3] = std::uint8_t(255*a);
        }
        return ImageSource::rgba8(1,256,pixels);
    }();
    return source;
}
inline std::string stamp(double t, bool precise = false) {
    auto ms = static_cast<long long>(std::round(std::max(0.,t)*1000.));
    int seconds = int(ms/1000);
    char out[48];
    if (seconds>=3600) std::snprintf(out,sizeof(out),"%d:%02d:%02d",seconds/3600,(seconds/60)%60,seconds%60);
    else std::snprintf(out,sizeof(out),"%02d:%02d",seconds/60,seconds%60);
    if (precise) std::snprintf(out+std::char_traits<char>::length(out),5,".%03d",int(ms%1000));
    return out;
}
inline std::string metadata(const State& s) {
    if (s.width<=0) return "什么寄吧";
    if (s.fps<=0) return std::to_string(s.width)+" × "+std::to_string(s.height);
    char out[90];
    std::snprintf(out,sizeof(out),"%d × %d    ·    %.4g FPS",s.width,s.height,s.fps);
    return out;
}
inline std::string multiplier(double rate) {
    char out[20];
    std::snprintf(out,sizeof(out),"%.3g×",rate);
    return out;
}
inline float ratio(double pos, double total) {
    return total<=0 ? 0.f : float(std::clamp(pos/total,0.,1.));
}
// A zero gain and an explicit mute are different states. Only crossing a
// visible threshold should retrigger the icon while dragging the volume.
inline int speaker_level(const State& s) {
    if (!s.audio || s.muted) return 0;
    return s.volume <= 0 ? 1 : s.volume < 0.5 ? 2 : 3;
}
inline constexpr auto ticks = [] {
    std::array<int, 121> indices{};
    for (int i=0;i<=120;++i) indices[i] = i;
    return indices;
}();
inline float gesture(int phase) {
    constexpr float frame[] = {0, -0.32f, 1, -0.17f, 0};
    return frame[phase];
}
inline float spin(int id) {
    return id == back5 ? -34.f : id == ahead5 ? 34.f : id == clear ? -42.f : id == rotate_icon ? 46.f :
           id == picture_icon ? -8.f : id == cycle ? 28.f : 0.f;
}
inline float nudge(int id) {
    return id==previous_frame ? -3.f : id==next_frame || id==play_icon ? 3.f : 0.f;
}
} // namespace cine
