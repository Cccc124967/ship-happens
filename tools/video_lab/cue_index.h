#pragma once

#include <algorithm>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace cine {

// Plain text for shifted external subtitles. The native player owns zero-delay playback.
class CueIndex {
    using View = std::string_view;
    struct Cue {
        double start, end, latest_end;
        std::string text;
    };
    std::vector<Cue> cues_;

    static View trim(View s) {
        const auto first = s.find_first_not_of(" \t\r\n");
        if (first == View::npos) return {};
        return s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
    }

    static View take(View& rest, char delimiter) {
        const auto n = rest.find(delimiter);
        const auto part = rest.substr(0, n);
        rest = n == View::npos ? View{} : rest.substr(n + 1);
        return part;
    }

    static std::string lower(View s) {
        std::string result(s);
        for (auto& c : result) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        return result;
    }

    static double timestamp(View s) {
        auto number = [](View value) {
            if (value.empty() || value.size() > 6) return -1;
            int n = 0;
            const auto end = value.data() + value.size();
            return std::from_chars(value.data(), end, n).ptr == end ? n : -1;
        };
        s = trim(s);
        int hours = 0;
        if (std::count(s.begin(), s.end(), ':') == 2) hours = number(take(s, ':'));
        const int minutes = number(take(s, ':'));
        const auto point = s.find_first_of(".,");
        if (point == View::npos) return -1;
        const int seconds = number(s.substr(0, point));
        s.remove_prefix(point + 1);
        const int fraction = number(s);
        if (hours < 0 || minutes < 0 || minutes >= 60 || seconds < 0 || seconds >= 60 ||
            fraction < 0 || s.size() > 3) return -1;
        const int ms = fraction * (s.size() == 1 ? 100 : s.size() == 2 ? 10 : 1);
        return (hours * 3600000.0 + minutes * 60000 + seconds * 1000 + ms) / 1000;
    }

    static std::string plain(View line, bool ass) {
        std::string result;
        const auto last_tag = line.rfind('>');
        const auto last_brace = line.rfind('}');
        for (std::size_t i = 0; i < line.size(); ++i) {
            if (line[i] == '{' && last_brace != View::npos && i < last_brace &&
                (ass || line[i+1] == '\\')) {
                i = line.find('}', i);
            } else if (!ass && line[i] == '<' && last_tag != View::npos && i < last_tag &&
                       line[i+1] != ' ') {
                const auto end = line.find('>', i);
                if (line.substr(i+1, 2) == "br") result += '\n';
                i = end;
            } else if (ass && line[i] == '\\' && i+1 < line.size() &&
                       View("nNh").find(line[i+1]) != View::npos) {
                result += line[++i] == 'h' ? ' ' : '\n';
            } else if (!ass && line[i] == '&') {
                const auto tail = line.substr(i);
                if (tail.starts_with("&amp;")) { result += '&'; i += 4; }
                else if (tail.starts_with("&lt;")) { result += '<'; i += 3; }
                else if (tail.starts_with("&gt;")) { result += '>'; i += 3; }
                else if (tail.starts_with("&nbsp;")) { result += ' '; i += 5; }
                else result += '&';
            } else result += line[i];
        }
        return result;
    }

    void add(View from, View to, View text) {
        const auto start = timestamp(from), end = timestamp(to);
        text = trim(text);
        if (start >= 0 && start < end && !text.empty())
            cues_.push_back({start, end, 0, std::string(text)});
    }

    void parse_blocks(View file) {
        while (!file.empty()) {
            auto timing = trim(take(file, '\n'));
            if (timing.empty()) continue;
            if (timing.starts_with("WEBVTT") || timing == "STYLE" || timing == "REGION" ||
                timing == "NOTE" || timing.starts_with("NOTE ") || timing.starts_with("NOTE\t")) {
                while (!file.empty() && !trim(take(file, '\n')).empty()) {}
                continue;
            }
            // The first line may be a numeric index or a WebVTT cue identifier.
            if (timing.find("-->") == View::npos) timing = trim(take(file, '\n'));
            const auto arrow = timing.find("-->");
            if (arrow == View::npos) continue;
            auto end = trim(timing.substr(arrow + 3));
            end = end.substr(0, end.find_first_of(" \t"));
            std::string text;
            while (!file.empty()) {
                const auto line = trim(take(file, '\n'));
                if (line.empty()) break;
                if (!text.empty()) text += '\n';
                text += plain(line, false);
            }
            add(timing.substr(0, arrow), end, text);
        }
    }

    void parse_ass(View file) {
        int start = 1, end = 2, text = 9;
        while (!file.empty()) {
            auto line = trim(take(file, '\n'));
            const auto field = lower(trim(take(line, ':')));
            if (field == "format") {
                for (int i = 0; !line.empty(); ++i) {
                    const auto name = lower(trim(take(line, ',')));
                    if (name == "start") start = i;
                    if (name == "end") end = i;
                    if (name == "text") text = i;
                }
            } else if (field == "dialogue") {
                View from, to;
                for (int i = 0; !line.empty() && i < text; ++i) {
                    const auto item = take(line, ',');
                    if (i == start) from = item;
                    if (i == end) to = item;
                }
                add(from, to, plain(line, true)); // Final text field can include commas.
            }
        }
    }

public:
    bool open(const std::filesystem::path& file) {
        cues_.clear();
        const auto ext = file.extension().u8string();
        const auto type = lower(std::string(ext.begin(), ext.end()));
        const bool ass = type == ".ass" || type == ".ssa";
        if (!ass && type != ".srt" && type != ".vtt" && type != ".webvtt") return false;

        std::ifstream in(file, std::ios::binary | std::ios::ate);
        const std::streamoff size = in.tellg();
        if (size <= 0 || size > 8 * 1024 * 1024) return false;
        std::string data(static_cast<std::size_t>(size), '\0');
        if (!in.seekg(0).read(data.data(), size) || in.peek() != std::char_traits<char>::eof() ||
            data.find('\0') != std::string::npos) return false;
        for (std::size_t i = 0; i < data.size(); ++i)
            if (data[i] == '\r') data[i] = data[i+1] == '\n' ? ' ' : '\n';
        View source(data);
        if (source.starts_with("\xEF\xBB\xBF")) source.remove_prefix(3);
        if (ass) parse_ass(source); else parse_blocks(source);

        std::stable_sort(cues_.begin(), cues_.end(), [](const Cue& a, const Cue& b) {
            return a.start < b.start;
        });
        double latest = 0;
        for (auto& c : cues_) c.latest_end = latest = (std::max)(latest, c.end);
        return !cues_.empty();
    }

    std::string at(double seconds) const {
        if (seconds < 0 || !std::isfinite(seconds)) return {};
        // Skip the entire expired prefix without losing earlier long overlapping cues.
        auto it = std::upper_bound(cues_.begin(), cues_.end(), seconds,
            [](double t, const Cue& c) { return t < c.latest_end; });
        std::string result;
        for (; it != cues_.end() && it->start <= seconds; ++it) {
            if (seconds >= it->end) continue;
            if (!result.empty()) result += '\n';
            result += it->text;
        }
        return result;
    }
};

} // namespace cine
