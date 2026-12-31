#pragma once

#include "transport.h"
#include <algorithm>

namespace cine {
struct Picture {
    int fit = 0; // Contain, cover, or one source pixel per display pixel.
    int rotation = 0;
    int zoom = 100;
    int bright = 0, contrast = 0, saturation = 0;
    bool mirror = false, comparing = false;
    bool operator==(const Picture&) const = default;
};

// The source image already uses Contain in the viewport. Derive a multiplier
// relative to that base, with the axes exchanged for quarter turns.
inline float picture_scale(const Picture& p, const State& s, float width, float height, float pixels_per_dip) {
    if (s.width <= 0 || s.height <= 0 || width <= 0 || height <= 0) return 1.f;
    const float base = std::min(width / s.width, height / s.height);
    const bool sideways = p.rotation % 180 != 0;
    const float x = width / (sideways ? s.height : s.width);
    const float y = height / (sideways ? s.width : s.height);
    const float fit = p.fit == 2 ? 1.f / (pixels_per_dip > 0 ? pixels_per_dip : 1.f)
                    : p.fit == 1 ? std::max(x,y) : std::min(x,y);
    return (fit / base) * (p.zoom * .01f);
}
} // namespace cine
