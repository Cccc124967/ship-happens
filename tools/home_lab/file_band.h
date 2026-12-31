#pragma once
#include <algorithm>
#include <cmath>

namespace lab {
// [first,end) is in complete rows, including the small scroll buffer.
// Covers may be requested only on the narrower range that actually intersects
// the viewport. Crossing label-only space must not reveal the next image.
struct FileBand {
    int first = 0, end = 0;
    int art_first = 0, art_end = 0;

    bool operator==(const FileBand&) const = default;
    bool shows_art(int index, int cols) const {
        return index >= 0 && cols > 0 && index / cols >= art_first && index / cols < art_end;
    }
    int begin_row(int count,int cols) const {
        return std::min(first, (count+cols-1)/cols);
    }
};

inline FileBand file_band(float y, float height, float pitch, bool grid) {
    if (!(height>0 && pitch>0)) return {};
    const float top=std::max(y,0.f), bottom=top+height;
    const int first=int(std::floor(top/pitch));
    const int end=int(std::ceil(bottom/pitch));
    const int buffer=grid ? 1 : 2;
    FileBand band{std::max(0,first-buffer),end+buffer};
    if (grid && pitch>82) {
        // The art spans [row*pitch+7, (row+1)*pitch-75).
        band.art_first=first + (top >= (first+1)*pitch-75);
        band.art_end=end - (bottom <= (end-1)*pitch+7);
    }
    return band;
}
} // namespace lab
