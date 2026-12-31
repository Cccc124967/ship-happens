#pragma once

#include <algorithm>
#include <array>
#include <cmath>

namespace relaypdf {

struct InkColor { int r, g, b; };
inline constexpr std::array ink_palette{
    InkColor{240,73,73},   InkColor{247,188,24}, InkColor{44,157,247},
    InkColor{28,176,102},  InkColor{10,191,194}, InkColor{54,82,229},
    InkColor{154,80,222},  InkColor{0,0,0},   InkColor{255,255,255}
};
inline constexpr int ink_count=int(ink_palette.size());
constexpr InkColor ink_color(int index) {
    return ink_palette[index>=0 && index<ink_count ? index : 0];
}

struct InkPoint { float x, y; };
// The canvas preview and PDF appearance use the same display-space arrow.
// Preserve the actual tip on short strokes by shrinking the head, not the shaft.
inline std::array<InkPoint,4> arrow_path(float x1,float y1,float x2,float y2,float stroke) {
    const float dx=x2-x1, dy=y2-y1, length=std::hypot(dx,dy);
    const float scale=length>0 ? std::min(.48f,stroke*4.25f/length) : 0.f;
    const float ax=dx*scale, ay=dy*scale;
    return {{{x1,y1},{x2,y2},{x2-ax-ay*.61f,y2-ay+ax*.61f},
                                {x2-ax+ay*.61f,y2-ay-ax*.61f}}};
}
} // namespace relaypdf
