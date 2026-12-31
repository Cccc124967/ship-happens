#pragma once

#include "cover_motion.h"
#include "tilt.h"
#include <chrono>
#include <stdexcept>
#include <utility>

namespace album {

// The caller owns artwork selection and playback. A single record or cover
// can keep its texture when the playback state or presentation changes.
class Artwork {
    struct Data {
        int side;
        std::shared_ptr<const std::vector<std::uint8_t>> pixels;
        saya::jmn::ImageSource flat;
        Surface perspective;
    };
    std::shared_ptr<Data> data;
public:
    Artwork() = default;
    Artwork(int side, std::vector<std::uint8_t> pixels) {
        if (side < 1 || side > 4096 || pixels.size() != std::size_t(side)*side*4)
            throw std::invalid_argument("Invalid square album art");
        auto src = saya::jmn::ImageSource::rgba8(side,side,pixels);
        data = std::make_shared<Data>(Data{side,
            std::make_shared<const std::vector<std::uint8_t>>(std::move(pixels)),src,{}});
    }
    bool operator==(const Artwork&) const = default;
    saya::jmn::ImageSource flat() const { return data ? data->flat : saya::jmn::ImageSource{}; }
    // Accessed on the UI thread. Only a cover shown in perspective needs
    // the second texture, whose worker sleeps until its target changes.
    const Surface& surface() const {
        static const Surface empty;
        if (!data) return empty;
        if (!data->perspective.state)
            data->perspective = make_surface(data->side,data->pixels);
        return data->perspective;
    }
};

using Clock = std::chrono::steady_clock;

struct LiveMotion : Motion {
    Clock::time_point last{};
    bool operator==(const LiveMotion&) const = default;
    void advance(const Artwork& art, int style, bool playing, bool over, float px, float py) {
        const auto now = Clock::now();
        const float elapsed = std::chrono::duration<float>(now-last).count();
        last = now;
        if (presented == depth && style != depth) tilt_to(art.surface(),0.f,0.f);
        step(elapsed > 0.2f ? 0.016f : elapsed,style,playing,over,px,py);
        if (style == depth) tilt_to(art.surface(),x.value,y.value);
    }
};

} // namespace album
