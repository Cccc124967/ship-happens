#pragma once

#include <algorithm>
#include <cmath>

namespace relay::rail {

struct Sample {
    float fraction = 0;
    float tension = 0; // Signed, asymptotically bounded by +/-1.
    bool operator==(const Sample&) const = default;
};

// Pointer coordinates always reference the fully extended, stationary hit box.
// Overdrag drives local artwork only. The model never receives the overshoot.
inline Sample sample(float x, float travel) {
    if (!(travel > 0) || !std::isfinite(x)) return {};
    const float clipped = std::clamp(x, 0.f, travel);
    const float extra = x - clipped;
    return {clipped / travel, extra / (std::abs(extra) + 25.f)};
}

// A timeline has a fixed mapping from time to screen x, even during a pull.
inline float rail_scale(float travel, bool timeline, bool hot) {
    return timeline || hot ? 1.f : 1.f - std::min(.12f, 15.f / std::max(1.f, travel));
}

inline float stretch(float tension, bool timeline) {
    return timeline ? 0.f : tension * 6.f;
}

// Use the same radius for the invisible end gutters and the thumb itself.
inline constexpr float grab_radius(bool detailed) { return detailed ? 13.f : 16.f; }

// Coordinates are relative to the visible track, including negative x in
// the left gutter. Preserve the contact point for the duration of a drag.
inline float grab_offset(float x, float y, float travel, float fraction, bool detailed) {
    const float delta = x - travel * fraction;
    return std::abs(delta) <= grab_radius(detailed) &&
           std::abs(y - (detailed ? 14.5f : 16.f)) <= (detailed ? 22.f : 12.f) ? delta : 0.f;
}

} // namespace relay::rail
