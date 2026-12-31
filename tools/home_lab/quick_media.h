#pragma once

#include "playback_session.h"
#include "transport_backend.h"
#include <cmath>
#include <exception>
#include <memory>
#include <string>
#include <utility>

namespace lab {

// JMN snapshots copy the display values, but share a single UI-thread
// session. An outgoing snapshot must never pause the current file.
class QuickMedia {
    struct Session {
        std::unique_ptr<cine::detail::Backend> video;
        std::unique_ptr<rehearsal::Playback> music;

        void close() {
            video.reset();
            if (music) {
                music->close_audio();
                music.reset();
            }
        }
        ~Session() { close(); }
    };
    std::shared_ptr<Session> session;
    // A paused seek can present a new frame after the playhead has settled.
    double frame_position = -1;

    void snapshot() {
        if (session && session->video) {
            const auto& v = session->video->state();
            ready = v.ready;
            playing = v.playing;
            muted = v.muted;
            audio = v.audio;
            seconds = v.position;
            duration = v.duration;
            frame_position = v.frame_position;
            error = v.error;
        } else if (session && session->music) {
            const auto& m = *session->music;
            ready = m.ready;
            playing = m.playing;
            muted = m.muted;
            audio = m.local();
            seconds = m.seconds;
            duration = ready ? m.duration : 0;
            error = ready ? std::string{} : m.problem;
        } else if (session) {
            // Another copy already closed this session.
            *this = {};
        }
    }

    void apply(int command, double value = 0) {
        if (!session || !ready) return;
        if (session->video) {
            session->video->apply(command, value);
        } else if (auto& m = session->music) {
            if (command == cine::toggle) m->toggle();
            else if (command == cine::mute) m->mute();
            else if (command == cine::seek) m->seek(float(value));
        }
        snapshot();
    }

public:
    bool ready = false, playing = false, muted = true, audio = false;
    double seconds = 0, duration = 0;
    std::string error;
    bool operator==(const QuickMedia&) const = default;

    void stop() {
        // Close immediately, even if the outgoing view still has snapshots.
        if (session) session->close();
        *this = {};
    }
    void start_video(station::VideoSource source) {
        stop();
        try {
            session = std::make_shared<Session>();
            session->video = cine::make_preview_backend(std::move(source));
            snapshot();
        } catch (const std::exception&) {
            stop();
            error = "无法启动视频预览";
        }
    }
    void start_music(music::Source source) {
        stop();
        try {
#if !RELAY_PRODUCTION
            if (source.empty()) source = music::demo_source();
#endif
            session = std::make_shared<Session>();
            session->music = std::make_unique<rehearsal::Playback>();
            session->music->start_preview(source);
            snapshot();
        } catch (const std::exception&) {
            stop();
            error = "无法启动音乐预览";
        }
    }
    void poll() {
        if (!session) return;
        if (session->video) session->video->poll();
        else if (session->music) session->music->advance();
        snapshot();
    }
    void toggle() { apply(cine::toggle); }
    void mute() { if (audio) apply(cine::mute); }
    void seek(double position) {
        if (std::isfinite(position)) apply(cine::seek, position);
    }
    saya::jmn::ImageSource image() const {
        if (session && session->video) return session->video->image();
        return {};
    }
};

} // namespace lab
