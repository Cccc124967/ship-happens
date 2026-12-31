#pragma once

#include "player.h"

namespace cine {
// The receiver stays in place while the arrow flies out of or into it.
inline ImageSource flight_frame() {
    static const auto frame = station::icons::from_svg(
        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24' fill='none' "
        "stroke='#FBFCFF' stroke-width='1.8' stroke-linecap='round'>"
        "<path d='M11 5H5.5A2.5 2.5 0 0 0 3 7.5V18a2.5 2.5 0 0 0 2.5 2.5H17"
        "a2.5 2.5 0 0 0 2.5-2.5v-5'/></svg>");
    return frame;
}

inline ImageSource flight_arrow(bool returning) {
    static const auto outward = station::icons::from_svg(
        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24' fill='none' "
        "stroke='#C3FB8C' stroke-width='2' stroke-linecap='round' stroke-linejoin='round'>"
        "<path d='M10.5 13.5 21 3M14.5 3H21v6.5'/></svg>");
    static const auto inward = station::icons::from_svg(
        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24' fill='none' "
        "stroke='#C3FB8C' stroke-width='2' stroke-linecap='round' stroke-linejoin='round'>"
        "<path d='M21 3 10.5 13.5M10.5 7v6.5H17'/></svg>");
    return returning ? inward : outward;
}
} // namespace cine
