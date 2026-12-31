#pragma once
#include <dsl/runtime/list_row_metrics.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <utility>

namespace relay {
using Heights = ::jmn::dsl_runtime::ListRowMetrics;

// The optional header scrolls with the content. A measured pitch includes the
// gap below the row. The last gap is excluded from the scrollable extent.
struct ListBand {
    int first = 0, end = 0;
    float top = 0, extent = 0;
    bool operator==(const ListBand&) const = default;
    std::uint64_t key() const { return (std::uint64_t(first) << 32) | std::uint32_t(end); }
};

inline ListBand list_band(int count, float row, float gap, float header, const Heights& heights,
                          float y, float viewport, int overscan = 2) {
    if (count <= 0 || !(row > 0)) return {0,0,0,header};
    const float lead = header > 0 ? header + gap : 0.f;
    const float pitch = row + gap;
    const bool measured = heights.specified() && heights.size() == count;
    const float extent = lead + (measured ? heights.offset(count) : count*pitch) - gap;
    if (!(viewport > 0)) return {0,0,0,extent};
    y = std::clamp(y, 0.f, std::max(0.f,extent-viewport));
    const float start = std::max(y-lead,0.f);
    const float visible = std::max(0.f,y+viewport-lead-start);
    const int extra = std::max(0,overscan);
    int first, end;
    if (measured) {
        const auto range = heights.range(start, visible, extra);
        first = range.first;
        end = range.second;
    } else {
        first = std::max(0,int(std::floor(start/pitch))-extra);
        end = std::min(count,int(std::ceil((start+visible)/pitch))+extra);
    }
    return {first,end,(header>0 ? gap : 0.f) + (measured ? heights.offset(first) : first*pitch),extent};
}

// Keep this state outside individual rows. Width changes invalidate wrapping,
// while height corrections above the viewport keep the first visible row still.
struct MeasuredRows {
    float estimate = 0, gap = 0;
    Heights heights;
    float y = 0, width = 0, viewport = 0;
    MeasuredRows() = default;
    MeasuredRows(float row, float spacing) : estimate(row), gap(spacing) {}
    bool operator==(const MeasuredRows&) const = default;

    void observe(float top, float h) {
        if (h>0) { y = std::max(0.f,top); viewport = h; }
    }
    int anchor() const { return heights.range(y,viewport,0).first; }
    void reset(int count) {
        heights=Heights(count,estimate+gap);
        y=0;
    }
    void measure(int count,int index,float w,float h) {
        if (index<0 || index>=count || !(w>0 && h>0)) return;
        if (heights.size()!=count) reset(count);
        const int pin=anchor();
        const float local=y-heights.offset(pin);
        if (w!=width) {
            width=w;
            // A buffer row can report the new width before a multi-screen
            // anchor does. Keep room for the current offset until it reflows.
            const float old_pitch=heights.height(pin);
            heights=Heights(count,estimate+gap);
            if (local>=estimate+gap) heights=heights.with_height(pin,old_pitch);
        }
        if (heights.height(index)!=h+gap) heights=heights.with_height(index,h+gap);
        y=std::max(0.f,heights.offset(pin)+std::min(local,heights.height(pin)-1.f));
    }

    // Event rows own copies. Resolve their stable ID only inside the live
    // slice so a late resize after deletion cannot size the wrong row.
    template<class Items, class Key>
    void measure_row(const Items& items, const Key& id, int first, int end, float w, float h) {
        const int count=int(items.size());
        for (int i=std::max(0,first);i<std::min(end,count);++i) {
            if (items[i].id==id) { measure(count,i,w,h); break; }
        }
    }

    // Only called on a data replacement. Keep measured pitches by identity
    // and fall through to the next surviving row if the anchor was deleted.
    template<class Items>
    void replace(const Items& before, const Items& after) {
        const int n=int(after.size());
        if (!n || before.empty() || heights.size()!=int(before.size())) { reset(n); return; }
        if (before==after) return;
        const int pin=anchor();
        const float local=y-heights.offset(pin);
        std::unordered_map<decltype(before.front().id),int> index;
        for (int i=0;i<int(before.size());++i) index.emplace(before[i].id,i);
        Heights next(n,estimate+gap);
        int target=std::min(pin,n-1), successor=int(before.size());
        for(int i=0;i<n;++i) {
            const auto it=index.find(after[i].id);
            if (it==index.end()) continue;
            const int old=it->second;
            if (old>=pin && old<successor) { target=i; successor=old; }
            const float pitch=heights.height(old);
            if (pitch!=estimate+gap && before[old]==after[i]) next=next.with_height(i,pitch);
        }
        heights=std::move(next);
        y=heights.offset(target)+(successor==pin ? std::clamp(local,0.f,heights.height(target)-1.f) : 0.f);
    }
};
} // namespace relay
