#pragma once

#include <include/ui_image_source.h>
#include <cstdint>
#include <memory>
#include <vector>

namespace album {

struct SurfaceState;
struct Surface {
    std::shared_ptr<SurfaceState> state;
    bool operator==(const Surface&) const = default;
};

// An opaque, square, top-down RGBA8 photograph. Keep this handle for the
// lifetime of the cover and bind its stable image at 1.24 times the face size.
Surface make_surface(int size, std::shared_ptr<const std::vector<std::uint8_t>> rgba);
saya::jmn::ImageSource surface_image(const Surface& surface);

// Pointer displacement after the host's spring, (-1,-1) at the upper left.
void tilt_to(const Surface& surface, float x, float y);

} // namespace album
