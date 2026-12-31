#pragma once

#include "video_source.h"
#include <include/ui_image_source.h>
#include <climits>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace cine {

namespace detail { struct Backend; }

enum Command { toggle, jump, seek, speed, mute, gain, repeat, mark, step, set_a, set_b, clear_range,
               toggle_subtitle, select_subtitle, subtitle_delay,
               select_audio, select_output, fade, guard_output, reset_audio };

struct Track {
    int id = 0;
    std::string name;
    bool operator==(const Track&) const = default;
};

// Playback time changes much more frequently than track metadata. A State
// copy shares both the immutable rows used by JMN slices and their ID index.
class TrackList {
    struct Snapshot {
        std::vector<Track> rows;
        std::unordered_map<int, int> positions;
    };
    std::shared_ptr<const Snapshot> snapshot_;

public:
    void replace(std::vector<Track> rows) {
        auto next = std::make_shared<Snapshot>();
        next->rows = std::move(rows);
        next->positions.reserve(next->rows.size());
        for (int i = 0; i < int(next->rows.size()); ++i)
            next->positions.emplace(next->rows[i].id, i);
        snapshot_ = std::move(next);
    }
    const std::vector<Track>& rows() const {
        static const std::vector<Track> empty;
        return snapshot_ ? snapshot_->rows : empty;
    }
    bool empty() const { return rows().empty(); }
    std::size_t size() const { return rows().size(); }
    int index(int id) const {
        if (!snapshot_) return -1;
        const auto it = snapshot_->positions.find(id);
        return it == snapshot_->positions.end() ? -1 : it->second;
    }
    const Track* find(int id) const {
        const int i = index(id);
        return i < 0 ? nullptr : &rows()[i];
    }
    bool accepts(double id) const {
        return id >= 0 && id <= INT_MAX && id == int(id) && find(int(id));
    }
    bool operator==(const TrackList& other) const {
        return snapshot_ == other.snapshot_ || rows() == other.rows();
    }
};

struct State {
    bool playing = false;
    bool ready = false;
    bool muted = true;
    bool loop = false;
    bool audio = false;
    TrackList audio_tracks, outputs;
    int audio_track = 0, output_id = 0, fade_ms = 0;
    bool mute_on_loss = true;
    bool audio_busy = false;
    std::string audio_error;
    bool sample = false;
    double position = 0;
    double duration = 0;
    double rate = 1;
    double volume = 0.65;
    double mark_a = -1;
    double mark_b = -1;
    std::string title;
    std::string error;
    int width = 0, height = 0;
    double fps = 0;
    // The playhead can lead the presented image while a seek is being decoded.
    double frame_position = -1;
    bool seeking = false;
    double preview_position = -1;
    std::string subtitle_text, subtitle_error;
    TrackList tracks;
    int active_track = 0;
    bool subtitle_busy = false;
    int delay_ms = 0;
    bool can_delay = false;
    bool operator==(const State&) const = default;
};

// Quick Look owns its decoder independently of the full player's windows.
// The caller includes transport_backend.h and releases it on the UI thread.
std::unique_ptr<detail::Backend> make_preview_backend(station::VideoSource video);

// All full-player views on the UI thread share one transport and presentation clock.
// Moving the picture between hosts only needs image() and read(). Only the
// session owner opens a video and calls shutdown().
State start_video(station::VideoSource video);
#if !RELAY_PRODUCTION
State start_sample();
bool sample_active();
#endif
saya::jmn::ImageSource image();
saya::jmn::ImageSource preview(double seconds);
State read();
State command(int what, double value = 0);
State load_subtitle(const std::filesystem::path& file);
void shutdown();

} // namespace cine
