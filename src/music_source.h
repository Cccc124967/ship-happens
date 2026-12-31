#pragma once

#include <filesystem>
#include <memory>
#include <string>

namespace rehearsal { struct Playback; }

namespace music {
// A remote preview owns a temporary audio/lyric pair. UI snapshots and the
// decoder may outlive one another, so cleanup belongs to the last owner.
struct Source {
    std::filesystem::path path;
    std::string title;
    std::shared_ptr<void> lifetime;
    bool demo = false;
    // The home catalog gives a remote file a stable slot for this login.
    // A return from the title bar carries the open decoder instead of a path.
    int file_id = -1;
    std::shared_ptr<rehearsal::Playback> resume;
    bool empty() const { return path.empty() && !demo && !resume; }
    bool operator==(const Source&) const = default;
};
Source demo_source();
} // namespace music
