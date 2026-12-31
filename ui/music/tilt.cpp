#include "tilt.h"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

namespace album {
namespace {
using Pixels = std::vector<std::uint8_t>;
using saya::jmn::ImageSource;

struct Pose {
    float x = 0, y = 0;
    bool operator==(const Pose&) const = default;
};

float unit(float x) { return std::clamp(x,0.f,1.f); }

// In face coordinates a side is two units, so .11 gives a 5.5% radius.
float distance_to_edge(float u, float v) {
    const float x = std::abs(u)-.89f, y = std::abs(v)-.89f;
    return (x > 0 && y > 0 ? std::sqrt(x*x+y*y) : std::max(x,y))-.11f;
}

struct Projection {
    // Camera at (0,0,eye), looking at the origin. Rotate the normal toward
    // the pointer with no roll. At the corners the total tilt is ~24 degrees.
    static constexpr float eye = 5.8f;
    float nx, ny, nz, strength;
    float spec_x, spec_y;

    explicit Projection(Pose pose)
        : nx(.29f*pose.x), ny(.29f*pose.y), nz(std::sqrt(1.f-nx*nx-ny*ny)),
          strength(unit(std::hypot(pose.x,pose.y))),
          spec_x(.79f*pose.x), spec_y(.79f*pose.y) {}

    // A broad moving reflection and a narrower oblique strip. Both go
    // completely clear at rest, leaving the original photograph unchanged.
    float sheen(float u, float v) const {
        const float dx = u-spec_x, dy = v-spec_y;
        const float spot = std::max(0.f,1.f-.58f*(dx*dx+dy*dy));
        const float axis = dx+.47f*dy;
        const float band = std::max(0.f,1.f-4.5f*axis*axis);
        return strength*(.135f*spot*spot*spot + .044f*band*band);
    }
};

// Rasterize the front face by inverse projection, not by interpolating UVs
// across two triangles. This keeps type and straight edges continuous.
void raster(const Pixels& src, int side, Pixels& out, int extent, Pose pose) {
    const Projection p(pose);
    const float half = extent/(2.f*1.24f);
    const float pixel = 1.f/half;
    const float center = (extent-1)*.5f;
    const float inv_eye = 1.f/(Projection::eye*p.nz);
    const float unrotate = 1.f/(p.nz*(1.f+p.nz));
    const float thickness = .116f/p.nz;
    const float source_half = .5f*side;
    std::fill(out.begin(),out.end(),0);
    for (int row=0; row<extent; ++row) {
        const float y = (row-center)*pixel;
        auto* dst = out.data()+row*extent*4;
        for (int col=0; col<extent; ++col, dst+=4) {
            const float x = (col-center)*pixel;
            const float dot = x*p.nx+y*p.ny;
            const float t = 1.f/(1.f-dot*inv_eye);
            const float u = (x+p.nx*dot*unrotate)*t;
            const float v = (y+p.ny*dot*unrotate)*t;
            if (std::max(std::abs(u),std::abs(v)) > 1.09f) continue;

            const float edge = distance_to_edge(u,v)*half;
            const float face = unit(.5f-edge);
            float alpha = face;
            float side_light = 0.f;
            if (face < 1.f) {
                // Intersect the same ray with the back of the sleeve. The
                // visible sliver has a lit lip and a darker outer edge.
                const float back_u = u+thickness*(p.nx+u/Projection::eye);
                const float back_v = v+thickness*(p.ny+v/Projection::eye);
                const float back = distance_to_edge(back_u,back_v)*half;
                alpha = std::max(face,unit(.5f-back));
                if (alpha <= 0.f) continue;
                side_light = (alpha-face)*(23.f+65.f*unit(-back/std::max(1.f,edge-back)));
            }

            const float sx = std::clamp((u+1.f)*source_half-.5f,0.f,float(side-1));
            const float sy = std::clamp((v+1.f)*source_half-.5f,0.f,float(side-1));
            const int ix = int(sx), iy = int(sy);
            const float fx = sx-ix, fy = sy-iy;
            const auto* a = src.data()+(std::size_t(iy)*side+ix)*4;
            const auto* b = iy+1 < side ? a+side*4 : a;
            const int step = ix+1 < side ? 4 : 0;
            const float lip = unit(1.2f+edge)*(.18f-.062f*v-.023f*u);
            const float light = lip+p.sheen(u,v);
            const float diffuse = face*(1.f-light);
            const float reflected = 255.f*face*light+side_light;
            for (int c=0; c<3; ++c) {
                const float top = a[c]+fx*(a[step+c]-a[c]);
                const float bottom = b[c]+fx*(b[step+c]-b[c]);
                const float tone = top+fy*(bottom-top);
                dst[c] = std::uint8_t(tone*diffuse+reflected+.5f);
            }
            dst[3] = std::uint8_t(alpha*255.f+.5f);
        }
    }
}
} // namespace

struct SurfaceState {
    const int side;
    const std::shared_ptr<const Pixels> source;
    const int extent;
    Pixels buffer;
    ImageSource image;
    std::mutex mutex;
    std::condition_variable_any changed;
    Pose target;
    // Destroy first, requesting stop and joining before any buffers go away.
    std::jthread worker;

    SurfaceState(int size, std::shared_ptr<const Pixels> pixels)
        : side(size), source(std::move(pixels)),
          // 25 units for the face plus 3 units of margin on each side.
          // Cap the moving texture at 899 px regardless of source resolution.
          extent(std::clamp((size+12)/25,4,29)*31), buffer(extent*extent*4) {
        raster(*source,side,buffer,extent,{});
        image = ImageSource::rgba8(extent,extent,buffer);
    }

    void render(std::stop_token stop) {
        Pose shown;
        std::unique_lock lock(mutex);
        while (changed.wait(lock,stop,[&]{ return target != shown; })) {
            const auto next = target;
            lock.unlock();
            raster(*source,side,buffer,extent,next);
            lock.lock();
            if (stop.stop_requested()) break;
            if (target == shown) continue;
            // Never queue pointer events. Publish this frame and pick up
            // the latest pose, even when input outruns the rasterizer.
            shown = next;
            lock.unlock();
            image.replace_rgba8(extent,extent,buffer);
            lock.lock();
        }
    }
};

Surface make_surface(int size, std::shared_ptr<const Pixels> rgba) {
    if (size <= 0 || !rgba || rgba->size() != std::size_t(size)*size*4) return {};
    return {std::make_shared<SurfaceState>(size,std::move(rgba))};
}

ImageSource surface_image(const Surface& surface) {
    return surface.state ? surface.state->image : ImageSource{};
}

void tilt_to(const Surface& surface, float x, float y) {
    if (!surface.state || !std::isfinite(x) || !std::isfinite(y)) return;
    const Pose pose{std::clamp(x,-1.f,1.f),std::clamp(y,-1.f,1.f)};
    auto& s = *surface.state;
    std::lock_guard lock(s.mutex);
    if (pose == s.target) return;
    if (!s.worker.joinable())
        s.worker = std::jthread([&s](std::stop_token stop) { s.render(stop); });
    s.target = pose;
    s.changed.notify_one();
}
} // namespace album
