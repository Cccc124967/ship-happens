#pragma once

#include <algorithm>

namespace cine {
// Distance from the bottom edge to the top of the resting playback bar.
// Its slide and the subtitle clearance must follow the same geometry.
inline float toolbar_extent(int mode, float height) {
    return mode == 0 ? 108.f : mode == 1 ? 86.f : height < 520 ? 126.f : 150.f;
}

inline float subtitle_floor(int mode, float height, int margin, bool hidden) {
    if (hidden) return 0;
    const float toolbar = toolbar_extent(mode,height);
    return std::min(height - 90.f, toolbar + 6.f + 0.005f * height * margin);
}

struct CaptionBand {
    float top = 0, bottom = 0;
    bool operator==(const CaptionBand&) const = default;
};

struct PeekLayout {
    float offset;
    float height;
    bool operator==(const PeekLayout&) const = default;
};

// Window-space caption bounds and track origin. Keep the preview on one
// horizontal rail throughout a drag, even as the cursor passes the text.
inline PeekLayout place_peek(float track_top, bool detailed, CaptionBand cue) {
    constexpr float full = 125.f, gap = 12.f, header = 76.f;
    const float anchor = detailed ? -154.f : -153.f;
    const float top = track_top + anchor;
    if (cue.bottom <= cue.top || top >= cue.bottom + gap || top + full + gap <= cue.top)
        return {anchor, full};

    const float space = cue.top - gap - header;
    if (space >= full) return {cue.top - gap - full - track_top, full};
    // Large multiline captions in a short window can leave room only for
    // a timecode. Leave the text at its chosen baseline in that case too.
    if (space >= 30.f) return {cue.top - gap - 30.f - track_top, 30.f};
    return {0, 0};
}
} // namespace cine
