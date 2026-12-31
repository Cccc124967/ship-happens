#pragma once

#include <include/ui_image_source.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace lab {

inline saya::jmn::ImageSource ring(float percent, int level) {
    percent = std::isfinite(percent) ? std::clamp(percent, 0.f, 100.f) : 0.f;
    level = std::clamp(level, 0, 2);

    // Reuse snapshots across layout passes without retaining every drag position.
    struct Snapshot {
        float percent = -1.f;
        int level = 0;
        saya::jmn::ImageSource image;
    };
    static thread_local std::array<Snapshot, 4> cache{};
    static thread_local std::size_t next = 0;
    for (const auto& entry : cache)
        if (entry.percent == percent && entry.level == level) return entry.image;

    // A synchronous 2x raster keeps the 90 DIP preview visible during a drag.
    constexpr int size = 180;
    constexpr float radius = size * .42f;
    constexpr float half_width = size * .06f;
    constexpr std::uint8_t colors[][3] = {
        {0x65, 0xe4, 0x9f}, {0xff, 0xd2, 0x65}, {0xff, 0x72, 0x7e}
    };
    constexpr std::uint8_t track[] = {0x51, 0x59, 0x73};
    const float angle = percent * (6.28318530718f / 100.f);
    const float dx = std::sin(angle), dy = -std::cos(angle);
    std::vector<std::uint8_t> pixels(size * size * 4);
    for (int row = 0; row < size; ++row) {
        const float y = row + .5f - size * .5f;
        for (int col = 0; col < size; ++col) {
            const float x = col + .5f - size * .5f;
            const float distance = std::abs(std::sqrt(x * x + y * y) - radius);
            const float alpha = std::clamp(half_width + .5f - distance, 0.f, 1.f);
            if (alpha == 0.f) continue;

            // Clockwise from north. Outside the sweep, only the round caps contribute.
            const bool before_end = x * dy - y * dx >= 0.f;
            const bool inside = percent <= 50.f ? x >= 0.f && before_end : x >= 0.f || before_end;
            float used = 0.f;
            if (percent > 0.f) {
                if (inside || percent == 100.f) {
                    used = alpha;
                } else {
                    const float sx = x, sy = y + radius;
                    const float ex = x - radius * dx, ey = y - radius * dy;
                    const float cap = std::sqrt((std::min)(sx * sx + sy * sy, ex * ex + ey * ey));
                    used = std::clamp(half_width + .5f - cap, 0.f, alpha);
                }
            }

            auto* p = pixels.data() + (row * size + col) * 4;
            for (int i = 0; i < 3; ++i)
                p[i] = static_cast<std::uint8_t>(colors[level][i] * used + track[i] * (alpha - used) + .5f);
            p[3] = static_cast<std::uint8_t>(255.f * alpha + .5f);
        }
    }
    auto& entry = cache[next];
    next = (next + 1) % cache.size();
    entry = {percent, level, saya::jmn::ImageSource::rgba8(size, size, pixels)};
    return entry.image;
}

} // namespace lab
