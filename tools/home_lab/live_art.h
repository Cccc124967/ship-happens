#pragma once

#include "catalog.h"

namespace lab {
struct ArtResult {
    ImageSource image;
    bool done = false;
    bool operator==(const ArtResult&) const = default;
};

#if RELAY_PRODUCTION
void begin_art();
void end_art();
int clear_preview_cache();
bool can_reveal(int id);
std::string art_key(int id, bool focus, bool allowed);
// The initial frame never requests a file. A thumbnail can bridge an
// outstanding full image, but is not the final result in that case.
ArtResult opening_art(int id, bool focus, const std::string& key);
ArtResult poll_art(int id, bool focus, const std::string& key);
#else
inline void begin_art() {}
inline void end_art() {}
inline int clear_preview_cache() { return 0; }
inline bool can_reveal(int id) { return id != movie_id && file(id).illustration >= 0; }
inline std::string art_key(int, bool, bool) { return {}; }
inline ArtResult opening_art(int, bool, const std::string&) { return {{}, true}; }
inline ArtResult poll_art(int, bool, const std::string&) { return {{}, true}; }
#endif
} // namespace lab
