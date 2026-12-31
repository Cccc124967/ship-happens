#include "transport.h"
#include "transport_backend.h"
#include "cue_index.h"

#include <include/playback.h>
#if !RELAY_PRODUCTION
#include "public_platform.h"
#include <windows.h>
#include <shellapi.h>
#endif
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>

namespace cine {
namespace {
namespace media = saya::jmn::multimedia;
namespace fs = std::filesystem;

double seconds(media::Time t) { return t.count() / 1'000'000.0; }

#if !RELAY_PRODUCTION
station::VideoSource sample_source() {
    return {ship_platform::executable_dir() / L"dusk.mp4", "暮色航线", {}};
}

station::VideoSource standalone_source(bool& sample) {
    int count = 0;
    const auto args = CommandLineToArgvW(GetCommandLineW(), &count);
    std::unique_ptr<void, decltype(&LocalFree)> release(args, LocalFree);
    if (args && count == 2 && *args[1] && *args[1] != L'-') {
        sample = false;
        const fs::path file = args[1];
        return {file, ship_platform::wide_to_utf8(file.filename().wstring()), {}};
    }
    sample = true;
    return sample_source();
}
#endif

std::string audio_title(const media::AudioTrack& track) {
    auto language = track.language;
    if (language == "und") language.clear();
    else if (language == "zho" || language == "chi" || language == "zh") language = "中文";
    else if (language == "eng" || language == "en") language = "英语";
    else if (language == "jpn" || language == "ja") language = "日语";
    auto title = track.name.empty() ? "音轨 " + std::to_string(track.id) : track.name;
    return language.empty() || title == language ? title : title + " · " + language;
}

std::string native_error_text(const media::video::Error& error) {
    const auto& msg = error.message;
    if (msg.find("No system HEVC decoder") != std::string::npos)
        return "当前系统缺少 HEVC (H.265) 解码器，请安装 Windows HEVC 视频扩展，或启用 FFmpeg 构建";
    if (msg.find("No system AV1 decoder") != std::string::npos)
        return "当前系统缺少 AV1 解码器，请安装 Windows AV1 视频扩展，或启用 FFmpeg 构建";
    if (msg.find("Unsupported video dimensions") != std::string::npos ||
        msg.find("Unsupported decoded video dimensions") != std::string::npos)
        return "视频分辨率超出系统解码器支持范围";
    if (msg.find("No system video decoder") != std::string::npos ||
        error.code == media::video::Errc::UnsupportedFormat)
        return "当前系统不支持该视频编码或封装格式";
    return "视频解码失败，请检查文件或编码格式";
}

struct JmnBackend final : detail::Backend {
    State state_;
    const station::VideoSource source_;
    // Declaration order keeps the engine alive until its video session closes.
    std::optional<media::Engine> engine;
    std::optional<media::VideoPlayer> player;
    saya::jmn::ImageSource picture;
    media::Operation seeking, changing_rate;
    double frame_time = 1.0 / 24;

    std::optional<media::Operation> changing_track, changing_output;
    int initial_track = 0;
    // Small session-local keys survive hot-plug reordering. Never use a
    // display name or the index in the most recent output list for routing.
    std::vector<media::DeviceId> devices;
    int system_output = 0;
    bool muted_during_poll = false;
    media::Subscription player_events;
    media::audio::Subscription device_events;

    // The hover decoder never owns an audio device. Keep at most one seek in
    // flight and retain only the latest pointer position for the next request.
    std::optional<media::VideoPlayer> thumbnail;
    saya::jmn::ImageSource thumbnail_image;
    media::Operation thumbnail_seek;
    double requested = -1, sent = -1;
    std::chrono::steady_clock::time_point next_seek{};

    struct Timing {
        int delay = 0;
        std::unique_ptr<CueIndex> cues;
    };
    std::unordered_map<int, Timing> timing;
    std::optional<media::Operation> subtitle_request;
    fs::path importing, queued_import;
    std::future<std::unique_ptr<CueIndex>> building;
    int last_track = 0;

    explicit JmnBackend(station::VideoSource video, bool from_home, bool sample = false)
        : source_(std::move(video)) {
        auto& state = state_;
        const auto& file = source_.path;
        state.sample = sample;
        state.title = source_.title.empty() ? "视频" : source_.title;
        std::error_code ec;
        if (file.root_name().native().size() > 2 || !fs::is_regular_file(file, ec)) {
            state.error = "无法打开视频文件";
            return;
        }
        if (state.sample) {
            player.emplace(media::VideoPlayer::silent());
        } else {
            engine.emplace();
            engine->set_master_muted(true);
            player.emplace(engine->make_video());
            player->set_volume(float(state.volume));
            media::Events events;
            events.on_output_lost = [this] { output_lost(); };
            events.on_error = [this](const media::Error& error) {
                if (error.code == media::Errc::NoOutput) state_.audio_error = "没有可用的音频输出设备";
                else if (error.code == media::Errc::OutputUnavailable)
                    state_.audio_error = "当前输出设备不可用，请切换设备";
            };
            player_events = player->subscribe(std::move(events));
            device_events = engine->on_outputs_changed([this](const auto& list) { refresh_outputs(list); });
            refresh_outputs(engine->outputs());
        }
        picture = player->image();
        const auto opening = from_home ? player->play(file) : player->open(file);
        if (!opening.accepted()) {
            state.error = "无法打开视频";
            return;
        }
        state.playing = from_home;
#if !RELAY_PRODUCTION
        if (state.sample) {
            // Only the standalone demo starts on its paused poster.
            if (!from_home) seeking = player->seek(media::Time{4'500'000});
            import_track(file.parent_path() / L"dusk.zh-en.srt");
        }
#endif
    }

    const station::VideoSource& source() const override { return source_; }
    State& state() override { return state_; }
    saya::jmn::ImageSource image() override { return picture; }
    bool is_ended() const override {
        return player && player->snapshot().state == media::video::State::Ended;
    }

    int device_key(const media::DeviceId& device) {
        const auto found = std::find(devices.begin(), devices.end(), device);
        if (found != devices.end()) return int(found - devices.begin()) + 1;
        devices.push_back(device);
        return int(devices.size());
    }

    void output_lost() {
        auto& state = state_;
        if (!state.audio || !state.mute_on_loss) return;
        engine->set_master_muted(true);
        muted_during_poll = true;
        state.muted = true;
        state.audio_error = "输出设备已断开，已静音";
    }

    void refresh_outputs(const media::OutputList& list) {
        auto& state = state_;
        const int previous = state.output_id ? state.output_id : system_output;
        if (list.ready && !list.error) system_output = 0;
        std::vector<Track> outputs{{0, "跟随系统"}};
        outputs.reserve(1 + list.devices.size());
        for (const auto& device : list.devices) {
            const int key = device_key(device.id);
            outputs.push_back({key, device.name.empty() ? "输出设备 " + std::to_string(key) : device.name});
            if (device.is_default) system_output = key;
        }
        state.outputs.replace(std::move(outputs));
        // Paused sessions have no live sink to emit on_output_lost.
        if (previous && list.ready && !list.error && !state.outputs.find(previous))
            output_lost();
    }

    void poll_audio(const media::audio::Snapshot& sound) {
        auto& state = state_;
        // This transport owns exactly one source. Its tracks are immutable.
        if (state.audio_tracks.size() != sound.audio_tracks.size()) {
            std::vector<Track> tracks;
            tracks.reserve(sound.audio_tracks.size());
            for (const auto& track : sound.audio_tracks)
                tracks.push_back({int(track.id), audio_title(track)});
            state.audio_tracks.replace(std::move(tracks));
        }
        state.audio_track = int(sound.active_audio_track);
        if (!initial_track) initial_track = state.audio_track;
        state.output_id = sound.output.selected ? device_key(*sound.output.selected) : 0;
        const auto finish = [&](auto& op, const char* message) {
            if (!op || !op->done()) return;
            op->on_error([this, message](const media::Error&) { state_.audio_error = message; });
            op.reset();
        };
        finish(changing_track, "无法切换音轨");
        finish(changing_output, "无法切换输出设备");
        state.audio_busy = changing_track || changing_output;
    }

    void configure_audio(int what, double value) {
        auto& state = state_;
        if (!state.audio || (state.audio_busy && what != fade && what != guard_output)) return;
        state.audio_error.clear();
        if (what == reset_audio) {
            engine->set_master_muted(true);
            state.muted = state.mute_on_loss = true;
            state.volume = State{}.volume;
            player->set_volume(float(state.volume));
            value = 0;
        }
        if (what == guard_output) state.mute_on_loss = value != 0;
        if (what == fade || what == reset_audio) {
            if ((value == 0 || value == 150 || value == 300) &&
                player->set_fade(std::chrono::milliseconds(int(value))).accepted())
                state.fade_ms = int(value);
            else state.audio_error = "无法设置淡入淡出";
        }
        if (what == select_audio || what == reset_audio) {
            const double id = what == reset_audio ? initial_track : value;
            if (id != state.audio_track) {
                if (!state.audio_tracks.accepts(id))
                    state.audio_error = "找不到这条音轨";
                else changing_track = player->set_audio_track(static_cast<std::uint32_t>(id));
            }
        }
        if ((what == select_output || what == reset_audio) && value != state.output_id) {
            if (value == 0) changing_output = player->use_default_output();
            else if (!state.outputs.accepts(value))
                state.audio_error = "找不到这个输出设备";
            else changing_output = player->set_output(devices[std::size_t(value)-1]);
        }
        state.audio_busy = changing_track || changing_output;
    }

    void import_track(const fs::path& path) override {
        auto& state = state_;
        if (!player || !state.error.empty() || path.empty()) return;
        std::error_code ec;
        auto absolute = fs::absolute(path, ec).lexically_normal();
        if (state.subtitle_busy) {
            // A drop can race the initial sample import. Keep the newest file
            // without starting concurrent replacements or duplicate decoding.
            if (!ec) queued_import = absolute == importing ? fs::path{} : absolute;
            return;
        }
        if (ec || absolute.root_name().native().size() > 2) {
            state.subtitle_error = "请选择本地字幕文件";
            return;
        }
        // JMN atomically replaces a prior import at the same normalized path.
        importing = std::move(absolute);
        subtitle_request = player->load_subtitle(importing);
        state.subtitle_busy = true;
        state.subtitle_error.clear();
    }

    void select_track(double id) {
        auto& state = state_;
        if (state.subtitle_busy) return;
        if (id != 0 && !state.tracks.accepts(id)) {
            state.subtitle_error = "找不到这条字幕轨";
            return;
        }
        state.subtitle_error.clear();
        if (state.active_track == id) return;
        importing.clear();
        subtitle_request = player->set_subtitle(static_cast<std::uint32_t>(id));
        state.subtitle_busy = true;
    }

    void poll_subtitles(const media::video::Snapshot& info) {
        auto& state = state_;
        if (state.tracks.size() != info.subtitle_tracks.size()) {
            std::vector<Track> tracks;
            tracks.reserve(info.subtitle_tracks.size());
            for (const auto& track : info.subtitle_tracks) {
                auto name = track.name.empty() ? track.language : track.name;
#if !RELAY_PRODUCTION
                if (state.sample && track.external && name == "dusk.zh-en.srt") name = "中文 / English";
#endif
                if (name.empty()) name = "字幕轨 " + std::to_string(track.id);
                tracks.push_back({int(track.id), std::move(name)});
            }
            state.tracks.replace(std::move(tracks));
        }
        state.active_track = int(info.active_subtitle);
        if (state.active_track) last_track = state.active_track;

        if (subtitle_request && subtitle_request->done()) {
            // Inspect the finished receipt only. No callback retains the transport.
            subtitle_request->on_error([&](const media::Error& e) {
                if (importing.empty()) state.subtitle_error = "无法切换字幕轨";
                else if (e.code == media::Errc::FileIO) state.subtitle_error = "无法读取字幕文件";
                else state.subtitle_error = "无法载入字幕，请检查格式、编码和文件大小";
            });
            subtitle_request.reset();
            if (state.subtitle_error.empty() && !importing.empty() && state.active_track) {
                // Timing is optional. Native subtitles remain usable while the
                // index is building, or if this file cannot be indexed.
                timing[state.active_track].cues.reset();
                try {
                    building = std::async(std::launch::async, [path = importing] {
                        auto cues = std::make_unique<CueIndex>();
                        if (!cues->open(path)) cues.reset();
                        return cues;
                    });
                } catch (const std::system_error&) {}
            }
        }
        if (building.valid() && building.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            try { timing[state.active_track].cues = building.get(); }
            catch (const std::exception&) { /* Fall back to the native presentation clock. */ }
        }
        state.subtitle_busy = subtitle_request.has_value() || building.valid();
        if (!state.subtitle_busy && !queued_import.empty()) import_track(std::exchange(queued_import, {}));
        const auto t = timing.find(state.active_track);
        state.can_delay = t != timing.end() && t->second.cues != nullptr;
        state.delay_ms = state.can_delay ? t->second.delay : 0;
        if (state.delay_ms && info.state != media::video::State::Ended) {
            state.subtitle_text = t->second.cues->at(seconds(info.position) - state.delay_ms / 1000.0);
        } else {
            state.subtitle_text = info.subtitle_text;
        }
    }

    void poll_preview() {
        if (!thumbnail) return;
        thumbnail->poll();
        if (!thumbnail_seek.done()) return;
        if (const auto frame = thumbnail->presented_frame()) state_.preview_position = seconds(frame->pts);
        const auto now = std::chrono::steady_clock::now();
        if (now < next_seek || std::abs(requested - sent) < 0.0005) return;
        thumbnail_seek = thumbnail->seek(media::Time{std::llround(requested * 1'000'000)});
        sent = requested;
        next_seek = now + std::chrono::milliseconds(60);
    }

    saya::jmn::ImageSource preview_at(double position) override {
        if (!state_.ready || !std::isfinite(position)) return {};
        if (!thumbnail) {
            thumbnail.emplace(media::VideoPlayer::silent());
            if (!thumbnail->open(source_.path).accepted()) return {};
            thumbnail_image = thumbnail->image();
        }
        requested = std::clamp(position, 0.0, state_.duration);
        poll_preview();
        return thumbnail_image;
    }

    void move(double position) {
        auto& state = state_;
        const auto target = std::clamp(position, 0.0, state.duration);
        auto operation = player->seek(media::Time{std::llround(target * 1'000'000)});
        if (!operation.accepted()) return;
        seeking = operation;
        state.seeking = true;
        state.position = target;
    }

    void poll() override {
        auto& state = state_;
        muted_during_poll = false;
        if (!player || !state.error.empty()) return;
        poll_preview();
        player->poll();
        const auto info = player->snapshot();
        if (info.state == media::video::State::Failed) {
            state.ready = state.playing = state.seeking = state.subtitle_busy = false;
            state.error = native_error_text(info.error);
            return;
        }
        poll_subtitles(info);
        if (const auto frame = player->presented_frame()) {
            state.ready = state.ready || seeking.done();
            state.frame_position = seconds(frame->pts);
            state.width = int(frame->width);
            state.height = int(frame->height);
            if (frame->duration.count() > 0) frame_time = seconds(frame->duration);
            // JMN publishes per-frame durations. Keep the first estimate stable for display.
            if (state.fps == 0 && frame->duration.count() > 0)
                state.fps = std::round(100.0 / frame_time) / 100.0;
        }
        state.audio = info.has_audio && player->has_audio_output();
        if (engine) poll_audio(info.audio);
        state.duration = seconds(info.duration.value_or(media::Time{}));
        if (changing_rate.done()) state.rate = info.rate;
        state.seeking = !seeking.done();
        // Coalesced seeks must not send the scrubber back to an older frame.
        if (!state.seeking) state.position = seconds(info.position);
        const bool finished = info.state == media::video::State::Ended && state.playing;
        state.playing = player->wants_playback();
        if (state.mark_b >= 0 && !state.seeking && (state.playing || finished) &&
            (state.position >= state.mark_b || state.position < state.mark_a || finished)) {
            move(state.mark_a);
            if (!state.playing) state.playing = player->play().accepted();
        }
    }

    void clear_marks() { state_.mark_a = state_.mark_b = -1; }

    void edit_range(int what) {
        auto& state = state_;
        if (what == clear_range || (what == mark && state.mark_b >= 0)) {
            clear_marks();
            return;
        }
        if (state.duration <= 0) return;
        if (what == set_a || (what == mark && state.mark_a < 0)) {
            if (state.mark_b >= 0 && state.position >= state.mark_b) return;
            player->set_loop(false);
            state.loop = false;
            state.mark_a = state.position;
            return;
        }
        // Explicit endpoints keep their identity. The B shortcut also accepts
        // a backwards selection and ignores an accidental repeat on one frame.
        if (what == set_b) {
            if (state.mark_a < 0 || state.position <= state.mark_a) return;
        } else if (std::abs(state.position - state.mark_a) < frame_time * 0.5) {
            return;
        }
        state.mark_b = state.position;
        if (state.mark_b < state.mark_a) std::swap(state.mark_a, state.mark_b);
        move(state.mark_a);
    }

    void apply(int what, double value) override {
        auto& state = state_;
        poll();
        if (!state.ready || !std::isfinite(value)) return;
        switch (what) {
        case select_audio:
        case select_output:
        case fade:
        case guard_output:
        case reset_audio:
            configure_audio(what, value);
            break;
        case toggle_subtitle:
            if (state.active_track) select_track(0);
            else if (!state.tracks.empty()) select_track(last_track ? last_track : state.tracks.rows().front().id);
            else if (!state.subtitle_busy) state.subtitle_error = "请先导入字幕文件";
            break;
        case select_subtitle: select_track(value); break;
        case subtitle_delay:
            if (state.can_delay && !state.subtitle_busy) {
                timing.at(state.active_track).delay = int(std::lround(std::clamp(value, -5000.0, 5000.0)));
                poll_subtitles(player->snapshot());
            }
            break;
        case toggle:
            if (!state.playing && state.mark_b >= 0 &&
                (state.position < state.mark_a || state.position >= state.mark_b)) move(state.mark_a);
            if (player->toggle_play_pause().accepted()) state.playing = !state.playing;
            break;
        case jump: move(state.position + value); break;
        case seek: move(value); break;
        case speed:
            value = std::clamp(value, 0.5, 2.0);
            changing_rate = player->set_rate(value);
            if (changing_rate.accepted()) state.rate = value;
            break;
        case mute:
            // A click queued before disconnect must not undo the guard in poll().
            if (state.audio && !muted_during_poll) {
                state.muted = !state.muted;
                engine->set_master_muted(state.muted);
            }
            break;
        case gain:
            state.volume = std::clamp(value, 0.0, 1.0);
            if (engine) player->set_volume(float(state.volume));
            break;
        case repeat:
            clear_marks();
            state.loop = !state.loop;
            player->set_loop(state.loop);
            break;
        case mark:
        case set_a:
        case set_b:
        case clear_range:
            edit_range(what);
            break;
        case step: {
            if (state.playing) player->pause();
            state.playing = false;
            const auto from = state.seeking ? state.position : state.frame_position;
            // Use the displayed frame's timestamp, not the running clock. The
            // small bias covers microsecond rounding at fractional frame rates.
            const auto target = from + std::round(value) * frame_time;
            move(target < frame_time * 0.5 ? 0 : target + 0.00001);
            break;
        }
        }
    }
};

std::unique_ptr<detail::Backend> make_backend(station::VideoSource video, bool from_home, bool sample) {
#if RELAY_ENABLE_FFMPEG
    return detail::make_ffmpeg_backend(std::move(video), from_home, sample);
#else
    return std::make_unique<JmnBackend>(std::move(video), from_home, sample);
#endif
}

thread_local std::unique_ptr<detail::Backend> active;
// Hidden windows can mount before a click, and an outgoing view can deliver
// a final timer after shutdown. Neither should open a file on its own.
#if !RELAY_PRODUCTION && !RELAY_EMBEDDED_PLAYER
thread_local bool embedded = false;
void enter_embedded() { embedded = true; }
#else
constexpr bool embedded = true;
void enter_embedded() {}
#endif
detail::Backend* current() {
#if !RELAY_PRODUCTION && !RELAY_EMBEDDED_PLAYER
    if (!active && !embedded) {
        bool sample = false;
        auto video = standalone_source(sample);
        active = make_backend(std::move(video), false, sample);
    }
#endif
    return active.get();
}
} // namespace

std::unique_ptr<detail::Backend> make_preview_backend(station::VideoSource video) {
#if !RELAY_PRODUCTION
    if (video.empty()) return make_backend(sample_source(), true, true);
#endif
    // Both implementations mute before starting. Never enter or replace
    // the thread-local transport used by the full player.
    return make_backend(std::move(video), true, false);
}

State start_video(station::VideoSource video) {
    enter_embedded();
    if (active && !active->state().sample && active->state().error.empty() && active->source() == video) {
        active->poll();
        return active->state();
    }
    active = make_backend(std::move(video), true, false);
    return active->state();
}

#if !RELAY_PRODUCTION
bool sample_active() { return embedded && active && active->state().sample; }
State start_sample() {
    if (!sample_active() || !active->state().error.empty()) {
        enter_embedded();
        active = make_backend(sample_source(), true, true);
        return active->state();
    }
    active->poll();
    if (!active->state().playing && !active->state().seeking && active->is_ended())
        active->apply(toggle, 0);
    return active->state();
}
#endif

saya::jmn::ImageSource image() {
    if (auto* t = current()) return t->image();
    return {};
}
saya::jmn::ImageSource preview(double seconds) {
    if (auto* t = current()) return t->preview_at(seconds);
    return {};
}
State read() {
    auto* t = current();
    if (!t) return {};
    t->poll();
    return t->state();
}
State command(int what, double value) {
    auto* t = current();
    if (!t) return {};
    t->apply(what, value);
    return t->state();
}
State load_subtitle(const fs::path& file) {
    auto* t = current();
    if (!t) return {};
    t->poll();
    t->import_track(file);
    return t->state();
}
void shutdown() { active.reset(); }
} // namespace cine
