#pragma once
#include <algorithm>
#include <cmath>

namespace lab {
// The sidebar inserts separators before root (fourth entry) and links
// (third from last). The narrow window's menu has no separators.
struct NavigationBand {
    int first, end;
    float top, extent, row, gap, separator;
    bool operator==(const NavigationBand&) const = default;
};

inline NavigationBand navigation_band(int count, float y, float viewport, bool dense, bool popup) {
    const float row = dense ? 36.f : 42.f;
    const float gap = popup ? 2.f : 3.f;
    const float separator = popup ? 0.f : dense ? 22.f : 32.f;
    const float pitch = row + gap;
    const float extra = popup ? 0.f : separator + gap;
    const auto top = [=](int i) {
        return i * pitch + (i > 3 ? extra : 0.f) + (i > count - 3 ? extra : 0.f);
    };
    const float extent = count ? top(count) - gap : 0.f;
    // First layout precedes the first metrics callback. Also clamp stale
    // positions when a refresh replaces a long folder list with a short one.
    if (!(viewport > 0)) viewport = 12 * pitch;
    y = std::clamp(y, 0.f, std::max(0.f, extent - viewport));
    // Bound the slice conservatively, with two spare rows on either side.
    const int first = std::max(0, int(std::floor((y - 2 * extra) / pitch)) - 2);
    const int end = std::min(count, int(std::ceil((y + viewport) / pitch)) + 2);
    return {first, end, top(first), extent, row, gap, separator};
}
} // namespace lab
