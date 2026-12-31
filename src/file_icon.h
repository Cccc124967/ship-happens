#pragma once

#include "file_type.h"
#include "svg_icon.h"
#include <array>
#include <vector>

namespace station::file_icons {

// Pivots and offsets use the original 24-unit viewBox at any display DPI.
struct Pose {
    float x, y, angle, sx, sy;
    bool operator==(const Pose&) const = default;
};

struct Part {
    int index;
    saya::jmn::ImageSource source;
    float px, py;
    std::array<Pose, 5> frames;
    bool operator==(const Part&) const = default;
};

} // namespace station::file_icons
