#include "playback_session.h"

#include <include/playback.h>
#include "public_platform.h"
#include <fstream>
#include <utility>

namespace rehearsal {
namespace media = saya::jmn::multimedia;
namespace fs = std::filesystem;
namespace {
constexpr auto featured = L"隐形的翅膀-张韶涵";

std::string read(const fs::path& path) {
    std::ifstream f(path,std::ios::binary|std::ios::ate);
    const std::streamoff bytes = f.tellg();
    if (bytes <= 0 || bytes > 2*1024*1024) return {};
    std::string data(std::size_t(bytes),'\0');
    if (!f.seekg(0).read(data.data(),bytes) || data.find('\0')!=std::string::npos) return {};
    return data;
}

fs::path matching_audio(fs::path path) {
    if (_wcsicmp(path.extension().c_str(), L".lrc")) return path;
    for (auto ext : {L".flac", L".wav", L".mp3", L".m4a"}) {
        std::error_code ec;
        if (fs::is_regular_file(path.replace_extension(ext), ec)) return path;
    }
    return {};
}
}

const lyrics::Sheet& song() {
    static const auto dir = ship_platform::executable_dir();
    static const auto sheet = lyrics::parse_lrc(read(dir/"dusk.lrc"),160.f,read(dir/"dusk.translation.lrc"));
    return sheet;
}

fs::path local_example() {
    // Resolve relative to the executable, including the two in-tree Release
    // layouts. Never bundle the user's files or depend on the shell's cwd.
    const auto dir = ship_platform::executable_dir();
    for (auto folder : {dir, dir/"resources", dir/"../../resources", dir/"../../../resources"}) {
        const auto file = (folder/featured).replace_extension(L".flac").lexically_normal();
        std::error_code ec;
        if (fs::is_regular_file(file,ec) && fs::is_regular_file(fs::path(file).replace_extension(L".lrc"),ec))
            return file;
    }
    return {};
}

struct LocalTrack {
    // Destroy the decoder before releasing the preview file on Windows.
    std::shared_ptr<void> lifetime;
    fs::path file;
    int file_id = -1;
    media::Engine engine;
    media::AudioPlayer player = engine.make_audio();
    media::Operation seeking;
    std::string lyrics, warning;
    bool lost = false;
    media::Subscription events;

    LocalTrack() {
        engine.set_master_muted(true);
        media::Events listener;
        listener.on_output_lost = [this] {
            engine.set_master_muted(true);
            lost = true;
            warning = "音频设备已断开，已静音";
        };
        listener.on_error = [this](const media::Error& e) {
            if (e.code == media::Errc::NoOutput || e.code == media::Errc::OutputUnavailable)
                warning = "音频输出不可用，请检查播放设备";
        };
        events = player.subscribe(std::move(listener));
    }
};

std::string Playback::status() const {
    if (!local()) return sheet.size() ? "静音动效预览" : "音乐预览";
    if (!ready) return "正在读取音乐";
    if (!level()) return "静音播放";
    if (playing) return remote ? "中转站  ·  播放中" : "本地音乐  ·  播放中";
    return "按空格有声播放";
}

void Playback::replace_sheet(lyrics::Sheet next) {
    sheet = std::move(next);
    timed = translated = false;
    for (int i=0;i<sheet.size();++i) {
        timed |= !sheet.at(i).words.empty();
        translated |= !sheet.at(i).translation.empty();
    }
    ++generation;
}

void Playback::start(const music::Source& source) {
    if (source.resume) {
        // Source is also held by the JMN route while the full player is open.
        // Consume the handoff once so it cannot pin an old decoder on a later
        // track switch. All routing and polling happens on the UI thread.
        *this = std::exchange(*source.resume,Playback{});
        background = false;
        advance();
        return;
    }
    examples = source.demo;
    if (!source.path.empty()) {
        load(source.path,source);
    } else if (examples) {
        example(0);
        playing = sheet.size()>0;
    }
}

void Playback::start_preview(const music::Source& source) {
    // A preview always opens its own decoder, even for a docked track.
    // LocalTrack also mutes the engine before play(file) can emit sound.
    muted = true;
    if (!source.path.empty()) {
        load_file(source.path, source, true);
        return;
    }
#if !RELAY_PRODUCTION
    if (source.demo) {
        examples = true;
        example(0);
        ready = playing = sheet.size() > 0;
        return;
    }
#endif
    problem = "无法打开音乐文件";
}

bool Playback::to_background(bool allowed) {
    // Only an active audio stream continues. A paused song, silent lyric
    // animation, pending open or failed decoder exits as before.
    if (allowed && local() && ready && playing) {
        if (dragging) hold(false);
        advance();
        if (local() && playing) {
            background = true;
            return true;
        }
    }
    stop();
    return false;
}

bool Playback::matches(int file_id) const {
    return docked() && file_id >= 0 && file_id == track->file_id;
}

bool Playback::matches(const music::Source& source) const {
    if (source.file_id >= 0) return matches(source.file_id);
    if (!docked() || remote || source.lifetime || source.path.empty()) return false;
    const auto file = matching_audio(source.path);
    return !file.empty() && _wcsicmp(file.c_str(),track->file.c_str()) == 0;
}

music::Source Playback::restore() {
    music::Source source;
    if (docked()) {
        source.demo = examples;
        source.file_id = track->file_id;
        source.resume = std::make_shared<Playback>(std::exchange(*this,Playback{}));
    }
    return source;
}

void Playback::dismiss() {
    if (!track && title.empty()) return;
    close_audio();
    *this = Playback{};
}

void Playback::stop() {
    if (track) {
        track->engine.set_master_muted(true);
        track->player.pause();
    }
    playing = dragging = false;
}

void Playback::close_audio() {
    if (!track) return;
    background = false;
    track->engine.set_master_muted(true);
    track->player.close();
    track.reset();
    playing = ready = dragging = false;
}

void Playback::load(const fs::path& path, const music::Source& source) {
    load_file(path, source, false);
}

void Playback::load_file(const fs::path& path, const music::Source& source, bool preview) {
    if (path.empty()) return;
    auto data = preview ? std::string{} : read(fs::path(path).replace_extension(L".lrc"));
    const auto file = matching_audio(path);
    const float end = lyrics::lrc_duration(data);
    auto next = lyrics::parse_lrc(data,end);
    if (!next.size() && file.empty()) {
        problem = "未读到时间标记，请检查 UTF-8 LRC 文件";
        return;
    }
    std::shared_ptr<LocalTrack> audio;
    if (!file.empty()) {
        audio = std::make_shared<LocalTrack>();
        audio->lifetime = source.lifetime;
        audio->file = file;
        audio->file_id = source.file_id;
        audio->player.set_volume(volume);
        const auto opening = preview ? audio->player.play(file) : audio->player.open(file);
        if (!opening.accepted()) {
            problem = "无法打开本地音乐";
            return;
        }
        audio->lyrics = std::move(data);
    }

    close_audio();
    track = std::move(audio);
    remote = bool(source.lifetime);
    title = source.title.empty() ? ship_platform::wide_to_utf8(path.stem().wstring()) : source.title;
    artist.clear();
    vocal = -1;
    if (examples && local() && path.stem()==featured) {
        title = "隐形的翅膀";
        artist = "张韶涵";
        // Only this recording has four timed credits before the first vocal.
        if (next.size()>4 && std::abs(next.at(4).start-26.835f)<.001f) vocal = next.at(4).start;
    }
    demo = dragging = false;
    problem.clear();
    replace_sheet(std::move(next));
    duration = std::max(.001f,end);
    if (local()) {
        playing = preview;
        seconds = 0;
        ++revision;
        poll_audio();
    } else {
        seek(sheet.at(0).start);
    }
}

void Playback::poll_audio() {
    if (!track) return;
    auto& audio = *track;
    audio.player.poll();
    if (std::exchange(audio.lost,false)) muted = true;
    if (!audio.warning.empty()) problem = std::exchange(audio.warning,{});
    const auto info = audio.player.snapshot();
    if (info.state == media::audio::State::Failed) {
        close_audio();
        problem = sheet.size() ? "无法解码音乐，已切回静音预览" : "无法解码音乐，请选择其他文件";
        return;
    }
    if (!ready && info.duration && info.duration->count()>0) {
        duration = float(info.duration->count()/1'000'000.0);
        // A final untimed syllable ends at the real track boundary.
        replace_sheet(lyrics::parse_lrc(audio.lyrics,duration));
        audio.lyrics.clear();
        ready = true;
    }
    if (!ready || dragging) return;
    playing = audio.player.wants_playback();
    // Keep the requested timestamp visible while the decoder catches up.
    if (!audio.seeking.done()) return;
    if (audio.seeking.accepted()) {
        audio.seeking.on_error([this](const media::Error& e) {
            if (e.code != media::Errc::Superseded) problem = "当前音乐无法定位";
        });
        audio.seeking = {};
    }
    seconds = std::clamp(float(info.position.count()/1'000'000.0),0.f,duration);
}

void Playback::advance() {
    const auto now = Clock::now();
    if (track) poll_audio();
    else if (playing && !dragging)
        seconds = std::fmod(seconds+std::chrono::duration<float>(now-last).count(),duration);
    last = now;
    ++tick;
}

void Playback::toggle() {
    advance();
    if (!track) {
        if (sheet.size()) playing = !playing;
        else problem = "请先打开可播放的音乐或歌词";
        return;
    }
    if (!ready) return;
    if (!playing) track->engine.set_master_muted(muted);
    if (dragging) { playing = !playing; return; }
    if (!track->player.toggle_play_pause().accepted()) problem = "暂时无法播放音乐";
    playing = track->player.wants_playback();
}

void Playback::mute() {
    if (!track) return;
    muted = !muted;
    track->engine.set_master_muted(muted || !playing);
}

void Playback::gain(float value) {
    volume = std::clamp(value,0.f,1.f);
    if (track) track->player.set_volume(volume);
}

void Playback::hold(bool down) {
    if (down == dragging) return;
    advance();
    dragging = down;
    if (!track || !ready) return;
    // Preview freely under the pointer. Commit just one decoder seek on release.
    if (down) {
        if (playing) track->player.pause();
    } else {
        seek(seconds);
        if (playing) track->player.play();
    }
}

void Playback::seek(float position) {
    last = Clock::now();
    const auto target = std::clamp(position,0.f,duration);
    if (track && !dragging) {
        if (!ready) return;
        auto op = track->player.seek(media::Time{std::llround(double(target)*1'000'000)});
        if (!op.accepted()) {
            problem = "当前音乐无法定位";
            return;
        }
        track->seeking = std::move(op);
    }
    seconds = target;
    ++revision;
}

void Playback::step(int direction) {
    const int n = sheet.size();
    if (n) seek(sheet.at(cue()<0 ? 0 : (cue()+direction+n)%n).start);
}

void Playback::example(int language) {
    if (!examples) return;
    if (!demo) {
        close_audio();
        replace_sheet(song()); title = "暮色航线"; duration = 160.f;
        artist.clear(); vocal = -1;
        demo = true;
    }
    problem.clear();
    const int index = language*8+2;
    if (sheet.size()>index) seek(sheet.at(index).start);
    else problem = "示例歌词缺失";
}
} // namespace rehearsal

music::Source music::demo_source() {
    return {rehearsal::local_example(), {}, {}, true};
}
