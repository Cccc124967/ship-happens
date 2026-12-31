#pragma once

#include <include/ui_image_source.h>

namespace station {

struct SvgIcon {
    saya::jmn::ImageSource fixed;
    saya::jmn::ImageSource moving;
    float period_seconds = 0;
    bool operator==(const SvgIcon&) const = default;
};

namespace icons {
// Only called with embedded, immutable 24-unit SVG sources.
saya::jmn::ImageSource from_svg(const char* svg);
}

} // namespace station
