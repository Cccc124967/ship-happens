#pragma once

#include <algorithm>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace orgcat {

inline constexpr int name_limit = 128;

// The editor and the on-disk representation use the same normalized text.
namespace tag_text {
inline constexpr int extensions_limit = 512;

inline std::size_t characters(std::string_view s) {
    // One leading byte per UTF-8 scalar, including supplementary characters.
    return std::count_if(s.begin(), s.end(), [](unsigned char c) { return (c & 0xc0) != 0x80; });
}
inline bool token(std::string_view s) {
    return !s.empty() && std::none_of(s.begin(), s.end(), [](unsigned char c) { return c < 32 || c == 127; });
}
inline bool valid_name(std::string_view s) {
    return token(s) && s.front() != ' ' && s.back() != ' ' &&
           s.find("　") == s.npos && characters(s) <= name_limit;
}
inline bool valid_extension(std::string_view ext) {
    if (!token(ext) || ext.find_first_of(" ,;.\\/|:*?\"<>ABCDEFGHIJKLMNOPQRSTUVWXYZ") != ext.npos)
        return false;
    for (const auto* sep : {"，", "；", "、", "　"})
        if (ext.find(sep) != ext.npos) return false;
    return true;
}
inline bool fits_editor(const std::vector<std::string>& extensions) {
    std::size_t length = 0;
    for (const auto& ext : extensions) {
        length += characters(ext) + (length ? 2 : 0); // The editor joins extensions with ", ".
        if (length > extensions_limit) return false;
    }
    return true;
}
} // namespace tag_text

inline std::string lower(std::string text) {
    for (auto& ch : text) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    return text;
}

struct StoredTag {
    int id;
    std::string name;
    int icon = -1;
    int mask = 0;
    std::vector<std::string> extensions;
    std::set<std::string> files;
    bool operator==(const StoredTag&) const = default;
};
using StoredTags = std::vector<StoredTag>;

// A live editor pins both inputs so a server switch cannot redirect its writes.
struct TagProfile {
    std::string account, server;
    bool load(StoredTags& out, int& next_id) const;
    bool save(StoredTags tags, int next_id) const;
};

// Use the login, never the display name. Missing data starts at -2. On read
// failure both outputs are untouched and saving over that profile is refused.
bool load_tags(const std::string& account, StoredTags& out, int& next_id);
bool save_tags(const std::string& account, const StoredTags& tags, int next_id);

} // namespace orgcat
