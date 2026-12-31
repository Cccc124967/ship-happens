#pragma once

#include <include/ui_image_source.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace album {

// A single immutable pressing. The sleeve, paper label and spindle are separate
// layers, so changing tracks or turning the record never regenerates the pixels.
inline const saya::jmn::ImageSource& vinyl_disc() {
    static const auto disc = [] {
        constexpr int size = 768;
        constexpr int radius = size / 2;
        constexpr int samples = radius * 4;

        // Tabulate a radial cut at quarter-pixel intervals. The shallow changes in
        // pitch and depth break up the regular stripes when the image is reduced.
        struct Cut { float black, sheen, bevel; };
        std::array<Cut, samples + 1> profile{};
        for (int i = 0; i <= samples; ++i) {
            const float r = float(i) / samples;
            const auto line = [r](float center, float width) {
                const float d = (r - center) / width;
                return std::exp(-d * d);
            };
            // Slightly raised label seat, smooth run-out and rolled outer lip.
            Cut cut{9.f, r < .34f ? 0.f : 17.f,
                    45.f * line(.346f, .0028f) + 17.f * line(.355f, .002f)
                  + 29.f * line(.389f, .0019f) + 26.f * line(.961f, .002f)
                  + 42.f * line(.974f, .003f) + 112.f * line(.993f, .004f)};
            if (r > .397f && r < .954f) {
                float gap = 0.f;
                for (const float edge : {.483f, .606f, .711f, .798f, .884f}) {
                    gap += line(edge, .006f);
                    cut.bevel += 17.f * line(edge + .005f, .0023f);
                }
                const float fine = std::sin(805.f*r + 1.9f*std::sin(61.f*r) + .55f*std::sin(177.f*r));
                const float depth = std::sin(314.f*r + 2.1f*std::sin(45.f*r)) + .7f*std::sin(582.f*r);
                const float grain = 4.f*fine + 2.5f*depth + 1.6f*std::sin(127.f*r);
                cut.black = 6.f + (1.f-gap)*(13.f + grain);
                cut.sheen = 7.f + (1.f-gap)*(60.f + 2.8f*grain);
            }
            profile[i] = cut;
        }

        std::vector<std::uint8_t> pixels(size * size * 4);
        for (int row = 0; row < size; ++row) {
            const float y = row + .5f - radius;
            for (int col = 0; col < size; ++col) {
                const float x = col + .5f - radius;
                const float d = std::sqrt(x*x + y*y);
                if (d >= radius + .5f) continue;
                const float t = (std::min)(d * 4.f, float(samples));
                const int i = (std::min)(int(t), samples - 1);
                const Cut& a = profile[i];
                const Cut& b = profile[i+1];
                const float mix = t-i;
                const float black = a.black + (b.black-a.black)*mix;
                const float sheen = a.sheen + (b.sheen-a.sheen)*mix;
                const float bevel = a.bevel + (b.bevel-a.bevel)*mix;

                // Two unequal reflections along the grooves. Dot products keep
                // the light continuous across the angle seam without atan2.
                const float u = (-.8f*x - .6f*y) / d;
                const float v = (.6f*x - .8f*y) / d;
                const auto lobe = [](float p) {
                    const float falloff = 1.f / (1.f + p*p);
                    return falloff * falloff;
                };
                const float key = .79f*lobe(3.2f*v) + .41f*lobe(9.f*(v-.09f*u));
                const float fill = .31f*lobe(4.6f*(u-.37f*v));
                const float light = sheen * ((.81f+.19f*u)*key + fill)
                                  + bevel * (.39f+.15f*u+.49f*key);
                const float alpha = (std::min)(1.f, radius + .5f - d);
                const auto channel = [alpha](float value) {
                    return std::uint8_t(std::clamp(value, 0.f, 255.f) * alpha + .5f);
                };
                auto* p = pixels.data() + (row*size + col)*4;
                p[0] = channel(black + .96f*light);
                p[1] = channel(black + 1.f + light);
                p[2] = channel(black + 5.f + 1.09f*light);
                p[3] = channel(255.f);
            }
        }
        return saya::jmn::ImageSource::rgba8(size, size, pixels);
    }();
    return disc;
}

} // namespace album
