#pragma once

#include <algorithm>
#include <cmath>

namespace music {
// Separate weights let either pane move to the center from the split view.
// A direct cover/lyrics swap crossfades in place instead of stopping mid-split.
struct Stage {
    static constexpr float top = 94.f, bottom = 116.f;
    static float height(float h) { return h-top-bottom; }
    float cover = 0, lyrics = 0;
    bool operator==(const Stage&) const = default;
    void sample(float x,float y) {
        cover = std::clamp(x*.01f,0.f,1.f);
        lyrics = std::clamp(y*.01f,0.f,1.f);
    }
    bool settled(int mode) const {
        return std::abs(cover-float(mode==0))<.001f && std::abs(lyrics-float(mode==2))<.001f;
    }
    float split() const { return std::max(0.f,1.f-cover-lyrics); }
    // In split mode the departing pane recedes toward its own edge. Only
    // collapse its offset after it has faded, for the next centered swap.
    float spread() const { return std::min(1.f,split()*6.f); }
    float cover_x(float w) const { return -w*(.2485f*(split()+lyrics*spread())+.055f*lyrics); }
    float lyric_x(float w) const { return w*(.2385f*(split()+cover*spread())+.055f*cover); }
    float cover_size(float w,float h) const {
        const float limit = std::max(1.f,(height(h)-120.f)/1.2f);
        return std::lerp(std::min({w*.255f,limit,510.f}),
                         std::min({(w-48.f)/1.8f,limit,640.f}),cover+lyrics*(1.f-spread()));
    }
    static float opacity(float away) {
        const float t = std::clamp(away/.86f,0.f,1.f);
        return 1.f-t*t*(3.f-2.f*t);
    }
    float cover_alpha() const { return opacity(lyrics); }
    float lyric_alpha() const { return opacity(cover); }
};

// Keep the pop-up anchored to the end of the transport. Both islands use
// the same height, even when the narrow layout collapses the volume rail.
struct Dock {
    static constexpr float height = 76.f, gap = 12.f;
    static float cell(float w) {
        return w<700.f ? std::clamp(33.f+(w-465.f)*.1f,33.f,56.f)
                       : std::clamp(74.f+(w-744.f)/15.f,74.f,94.f);
    }
    static float styles(float w) { return cell(w)*3.f+12.f; }
    static float transport(float w) { return std::min(728.f,w-32.f-gap-styles(w)); }
    static float span(float w) { return transport(w)+gap+styles(w); }
    static constexpr float popup_bottom = (Stage::bottom+height)*.5f+10.f;
};
} // namespace music
