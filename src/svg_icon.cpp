#include "svg_icon.h"

#include <lunasvg.h>

namespace station::icons {

saya::jmn::ImageSource from_svg(const char* svg) {
    return saya::jmn::ImageSource::generated(24, 24, [svg](uint32_t w, uint32_t h) {
        // Each request can run on another worker. Never share LunaSVG's mutable layout.
        std::vector<uint8_t> rgba;
        auto doc = lunasvg::Document::loadFromData(svg);
        if (!doc || !w || !h || w > 4096 || h > 4096) return rgba;
        auto image = doc->renderToBitmap(static_cast<int>(w), static_cast<int>(h));
        if (image.isNull()) return rgba;

        // Both APIs use premultiplied alpha. Read ARGB as a word so channel
        // extraction is independent of byte order. convertToRGBA() unpremultiplies.
        rgba.resize(size_t(w) * h * 4);
        auto* dst = rgba.data();
        for (uint32_t y = 0; y < h; ++y) {
            const auto* row = reinterpret_cast<const uint32_t*>(image.data() + y * image.stride());
            for (uint32_t x = 0; x < w; ++x) {
                const uint32_t pixel = row[x];
                *dst++ = uint8_t(pixel >> 16);
                *dst++ = uint8_t(pixel >> 8);
                *dst++ = uint8_t(pixel);
                *dst++ = uint8_t(pixel >> 24);
            }
        }
        return rgba;
    });
}

} // namespace station::icons
