#pragma once

#include <algorithm>

namespace lab {
// One set of normalized tracks for the shared home frame. The window itself
// never changes size when a picture expands into the title and status bars.
struct HomeScreen {
    float width = 0, height = 0;
    float cinema = 0, viewer_progress = 0, photo = 0;
    bool expanded = false, returning = false;
    bool operator==(const HomeScreen&) const = default;
    float expansion() const { return std::max({cinema, viewer_progress, photo}); }
};

struct StripBox {
    float left, top, width;
    bool operator==(const StripBox&) const = default;
};

// Share the lower row with the mini player at small sizes. Even at the
// minimum width each side has at least 144 DIP and the hit targets are disjoint.
inline StripBox retention_box(float w, bool docked, bool offline=false) {
    constexpr float left=146.f;
    if (docked && w<750.f) {
        const float end=w-(w<700.f ? 16.f : 36.f);
        return {left,106.f,std::max(144.f,(end-left-12.f)*.5f)};
    }
    // Below the wordmark when there is room, otherwise below the toolbar.
    // Five 58-DIP choices and a 60-DIP heading. Drop the heading before
    // shrinking the options when the window reaches its minimum width.
    const float width=std::min(356.f,w-left-16.f);
    const float toolbar=w-36.f-80.f-40.f-32.f-290.f-(offline ? 76.f : 0.f);
    const bool beside=!docked && left+width+12.f<=toolbar;
    return {left,beside ? 64.f : w<520.f ? 109.f : 102.f,width};
}

inline StripBox strip_box(float w, bool sidebar) {
    // Keep the title's slots stable even when preview temporarily hides the
    // layout picker. At the minimum window size use the second line instead.
    const bool stacked = w < 750.f;
    const auto retention=retention_box(w,true);
    const float start = stacked ? retention.left+retention.width+12.f : 232.f;
    const float end = stacked ? w - (w < 700.f ? 16.f : 36.f)
        : w - 36.f - (sidebar ? 40.f : 80.f) - 40.f - 32.f - (w < 980.f ? 143.f : 290.f) - 12.f;
    const float width = std::clamp(end-start, 144.f, 308.f);
    return {start + std::max(0.f, (end-start-width)*.5f), stacked ? 99.f : 50.f, width};
}

// HomeTitleBar anchors the name at x=145. Each of the four CJK glyphs
// occupies one em. Leave 8 DIP between the final glyph and the tabs.
inline constexpr float name_width=4.f*29.f, tabs_origin=145.f+8.f;
// Four 44-DIP caption buttons, the 6-DIP resize grip and a 4-DIP gap.
inline constexpr float caption_reserve=4.f*44.f+6.f+4.f;
inline float space_name_scale(float w, bool admin=false) {
    // Share new space between the wordmark and tabs as the window grows.
    const float title=4.f*std::clamp(16.f+(w-465.f)*.15f,16.f,29.f);
    const float room=w-caption_reserve-tabs_origin-(admin ? 87.f : 60.f);
    return std::min(title,std::max(39.f,room))/name_width;
}

inline StripBox space_box(float w, bool docked, bool admin=false) {
    const float left=tabs_origin+name_width*space_name_scale(w,admin);
    const float width=std::clamp(w-caption_reserve-left, admin ? 87.f : 60.f, admin ? 222.f : 150.f);
    // Lift the whole wordmark row above the toolbar or player as necessary.
    // The 80-DIP account dock is the wider of the two possible toolbars.
    const float next=w-36.f-80.f-40.f-32.f-290.f;
    const bool crowded=left+width+8.f>next ||
                       (docked && w>=750.f && left+width+8.f>strip_box(w,false).left);
    return {left, crowded ? 14.f : 23.f, width};
}
} // namespace lab
