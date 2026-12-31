#pragma once

#include "transport.h"
#include <filesystem>
#include <memory>

namespace cine::detail {

struct Backend {
    virtual ~Backend() = default;
    virtual const station::VideoSource& source() const = 0;
    virtual State& state() = 0;
    virtual saya::jmn::ImageSource image() = 0;
    virtual saya::jmn::ImageSource preview_at(double position) = 0;
    virtual void poll() = 0;
    virtual void apply(int what, double value) = 0;
    virtual void import_track(const std::filesystem::path& path) = 0;
    virtual bool is_ended() const = 0;
};

#if RELAY_ENABLE_FFMPEG
std::unique_ptr<Backend> make_ffmpeg_backend(station::VideoSource video, bool from_home, bool sample);
#endif

} // namespace cine::detail
