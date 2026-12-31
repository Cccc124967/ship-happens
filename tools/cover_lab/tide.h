#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace covers {

// 青潮. Bend a stack of translucent sheets before evaluating their highlights.
inline std::vector<std::uint8_t> tide(int size) {
    if (size <= 0) return {};
    struct RGB { float r, g, b; };
    constexpr RGB colors[] = {
        {2, 9, 23}, {0, 23, 43}, {0, 46, 70}, {1, 77, 92}, {3, 121, 129},
        {13, 169, 163}, {51, 207, 179}, {113, 236, 198}, {177, 249, 215}, {227, 255, 241}, {255, 255, 252}
    };
    const auto glint = [](float x) {
        const float t = 1.f / (1.f + x*x);
        return t*t;
    };
    const auto saturate = [](float x) { return std::clamp(x, 0.f, 1.f); };
    // Radius-dependent rotation in half-angle coordinates.
    const auto twist = [](float& x, float& y, float a, float b, float width, float amount) {
        const float dx = x-a, dy = y-b;
        const float t = amount*width*width / (width*width + dx*dx + dy*dy);
        const float s = 2.f*t/(1.f+t*t);
        x -= s*(dy+t*dx);
        y += s*(dx-t*dy);
    };

    // Sample the four contours once, densely enough for the fine specular rims.
    struct Fold { float crest, inverse_depth, light, facing; };
    struct Section { Fold mist, swell, spray, surge; float shimmer; };
    constexpr int count = 8192;
    std::vector<Section> sections(count);
    for (int i = 0; i < count; ++i) {
        const float u = 2.f*i/count-1.f;
        sections[i] = {
            {-.36f+.12f*std::sin(7.f*u+2.f), 1.f/(.49f-.25f*std::sin(6.f*u)),
             .43f+.33f*glint(5.f*(u+.18f)), .3f+.38f*std::sin(7.f*u)},
            {-.11f+.12f*std::sin(8.5f*u+2.7f), 1.f/(.42f-.23f*std::sin(6.f*u+2.7f)),
             .69f+.39f*glint(5.f*(u-.17f)), .28f+.28f*std::sin(6.f*u+.65f)},
            {.015f+.13f*std::sin(8.f*u+.5f), 1.f/(.28f+.22f*std::sin(6.f*u+1.6f)),
             .41f+.56f*glint(6.f*(u+.19f)), .27f+.36f*std::sin(7.f*u-1.f)},
            {.29f+.12f*std::sin(7.f*u-.9f), 1.f/(.41f+.21f*std::sin(6.f*u)),
             .32f+.52f*glint(4.f*(u-.28f)), .12f+.39f*std::sin(7.f*u+1.5f)},
            .48f+.42f*std::sin(14.f*u-.5f)+.12f*std::sin(25.f*u)
        };
    }
    std::vector<std::uint8_t> pixels(std::size_t(size)*size*4);
    const float step = 1.f/size;
    std::uint32_t seed = 1619;
    for (int j = 0; j < size; ++j) {
        for (int i = 0; i < size; ++i) {
            float x = (i+.5f)*step-.5f, y = (j+.5f)*step-.5f;
            twist(x, y, -.09f, -.05f, .23f, -.98f);
            twist(x, y, .18f, .21f, .25f, 1.01f);
            twist(x, y, -.055f, .21f, .23f, -.53f);
            const float u = .88f*x-.48f*y;
            const float v = .48f*x+.88f*y;
            const auto& s = sections[std::clamp(int((u+1.f)*(.5f*count)), 0, count-1)];
            float tone = .025f+.38f*glint(3.4f*(u+.42f));
            const auto sheet = [&](const Fold& f) {
                const float t = (v-f.crest)*f.inverse_depth;
                if (t < -.28f) return;
                const float rim = glint(91.f*t);
                if (t < .01f) tone += f.light*(.53f*rim+.32f*glint(13.f*t))*saturate(.5f-50.f*t);
                if (t < -.02f) return;
                const float reflection = glint(3.6f*(t-f.facing));
                const float silk = glint(17.f*(t-f.facing-.083f));
                const float offset = t-.16f-.21f*f.facing-.18f*s.shimmer;
                const float threads = std::abs(offset) > .2f ? 0.f :
                    .28f*glint(116.f*offset)+.16f*glint(196.f*(offset-.021f))
                  + .09f*glint(98.f*(offset+.07f))+.11f*glint(18.f*offset);
                const float band = .03f+.29f*glint(2.3f*t)+.61f*reflection+.19f*silk
                                 + .62f*rim+.34f*glint(46.f*(t-.05f))-.29f*glint(33.f*(t-.09f))
                                 + (.53f+.45f*s.shimmer)*threads-.33f*glint(8.f*(offset-.14f));
                const float mask = .93f*glint(.58f*t)*saturate(.68f+34.f*t);
                tone += (f.light*band-tone)*mask;
            };
            sheet(s.mist);
            sheet(s.swell);
            sheet(s.spray);
            sheet(s.surge);
            const float level = saturate(tone*1.16f)*10.f;
            const int k = (std::min)(int(level), 9);
            seed = 1664525u*seed + 1013904223u;
            const float noise = (float(seed >> 24)-127.5f)*.038f;
            const auto channel = [&](float a, float b) {
                return std::uint8_t(std::clamp(a+(b-a)*(level-k)+noise+.5f, 0.f, 255.f));
            };
            auto* p = pixels.data() + (std::size_t(j)*size+i)*4;
            p[0] = channel(colors[k].r, colors[k+1].r);
            p[1] = channel(colors[k].g, colors[k+1].g);
            p[2] = channel(colors[k].b, colors[k+1].b);
            p[3] = 255;
        }
    }
    return pixels;
}

} // namespace covers
