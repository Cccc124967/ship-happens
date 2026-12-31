#pragma once
#include "lrc.h"
#include "music_source.h"
#include "stage.h"

#include <filesystem>

namespace rehearsal {
struct LocalTrack;
const lyrics::Sheet& song();
std::filesystem::path local_example();
inline const std::array<std::string,4> languages{"中文","英语","日语","韩语"};
struct Playback {
    using Clock = std::chrono::steady_clock;
    lyrics::Sheet sheet;
    std::string title, problem;
    bool examples = false, remote = false;
    float duration = 160.f;
    bool demo = false, timed = false, translated = false;
    int generation = 0;
    Clock::time_point last = Clock::now();
    float seconds = 0.f;
    int tick = 0, revision = 0;
    bool playing = false, dragging = false;
    bool operator==(const Playback&) const = default;
    int cue() const { return sheet.current(seconds); }
    int chapter() const { return std::min(3,int(seconds/40)); }
    // A JMN state copy shares the session. Only the UI thread drives it.
    std::shared_ptr<LocalTrack> track;
    float volume = .65f;
    bool muted = false, ready = false;
    std::string artist;
    float vocal = -1.f;
    // The full player unmounts while the title bar owns playback.
    int mode = 0, presentation = 1;
    bool dual = true, karaoke = true, soft = true;
    bool local() const { return bool(track); }
    int level() const { return muted || volume == 0 ? 0 : volume < .33f ? 1 : volume < .67f ? 2 : 3; }
    std::string status() const;
    void replace_sheet(lyrics::Sheet next);
    void start(const music::Source& source);
    void start_preview(const music::Source& source);
    bool to_background(bool allowed);
    bool docked() const { return background && local() && ready; }
    bool matches(int file_id) const;
    bool matches(const music::Source& source) const;
    music::Source restore();
    void dismiss();
    void advance();
    void poll_audio();
    void toggle();
    void mute();
    void gain(float value);
    void hold(bool down);
    void seek(float position);
    void step(int direction);
    void example(int language);
    void load(const std::filesystem::path& path, const music::Source& source = {});
    void stop();
    void close_audio();
private:
    void load_file(const std::filesystem::path& path, const music::Source& source, bool preview);
    bool background = false;
};

inline float meter(float time,int i) {
    return 5.f+15.f*std::abs(std::sin(time*4.8f+i*4.4f)*std::cos(time*1.2f+i*1.3f));
}
} // namespace rehearsal
