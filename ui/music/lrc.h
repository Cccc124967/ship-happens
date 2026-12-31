#pragma once

#include "lyrics.h"
#include <charconv>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>

namespace lyrics {
namespace lrc {
using View = std::string_view;

// Validate once before splitting by ASCII tags, so a renderer can safely
// consume every token as a complete UTF-8 string.
inline bool valid_utf8(View s) {
    while (!s.empty()) {
        const auto lead = static_cast<unsigned char>(s.front());
        s.remove_prefix(1);
        if (!lead) return false;
        if (lead < 0x80) continue;
        if (lead < 0xc2 || lead > 0xf4) return false;
        const unsigned tails = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        if (s.size() < tails) return false;
        unsigned point = lead & (0x3f >> tails);
        for (unsigned i = 0; i < tails; ++i) {
            const auto part = static_cast<unsigned char>(s[i]);
            if ((part & 0xc0) != 0x80) return false;
            point = (point << 6) | (part & 0x3f);
        }
        if ((tails == 2 && point < 0x800) || (tails == 3 && point < 0x10000) ||
            (point >= 0xd800 && point <= 0xdfff) || point > 0x10ffff) return false;
        s.remove_prefix(tails);
    }
    return true;
}

inline View trim(View s) {
    constexpr View padding = " \t\r";
    const auto first = s.find_first_not_of(padding);
    if (first == View::npos) return {};
    return s.substr(first, s.find_last_not_of(padding) - first + 1);
}

// Parse minutes, seconds and optional tenths, hundredths or milliseconds.
inline std::optional<float> timestamp(View tag) {
    const auto colon = tag.find(':');
    if (colon == View::npos) return {};
    auto number = [](View text, unsigned& out) {
        if (text.empty()) return false;
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, out);
        return parsed.ec == std::errc{} && parsed.ptr == end;
    };
    unsigned minutes{}, seconds{}, ms{};
    if (!number(tag.substr(0, colon), minutes)) return {};
    tag.remove_prefix(colon + 1);
    const auto dot = tag.find('.');
    if (!number(tag.substr(0, dot), seconds) || seconds >= 60) return {};
    if (dot != View::npos) {
        const auto digits = tag.substr(dot + 1);
        if (digits.size() > 3 || !number(digits, ms)) return {};
        ms *= digits.size() == 1 ? 100 : digits.size() == 2 ? 10 : 1;
    }
    return float(minutes * 60.0 + seconds + ms * .001);
}

struct Cue { float start; View body; };

inline std::vector<Cue> cues(View source, float duration) {
    if (!valid_utf8(source)) return {};
    if (source.starts_with("\xef\xbb\xbf")) source.remove_prefix(3);
    std::vector<Cue> result;
    // A short input can otherwise expand to many copies of a long chorus.
    // Reject over-budget files as a whole instead of truncating lyrics.
    std::size_t remaining = 4 * 1024 * 1024;
    while (!source.empty()) {
        const auto newline = source.find('\n');
        auto row = trim(source.substr(0, newline));
        source.remove_prefix(newline == View::npos ? source.size() : newline + 1);
        if (row.size() > 16384) return {};
        const auto first = result.size();
        unsigned tags = 0;
        // Repeated line tags are common in plain LRC choruses.
        while (row.starts_with('[')) {
            const auto close = row.find(']');
            if (close == View::npos) break;
            const auto time = timestamp(row.substr(1, close - 1));
            if (!time) break;
            if (++tags > 32) return {};
            if (*time < duration && (result.size() == first || result.back().start != *time))
                result.push_back({*time, {}});
            row = trim(row.substr(close + 1));
        }
        if (row.empty()) result.resize(first);
        const auto bytes = (result.size() - first) * row.size();
        if (result.size() > 16384 || bytes > remaining) return {};
        remaining -= bytes;
        for (auto i = first; i < result.size(); ++i) result[i].body = row;
    }
    std::stable_sort(result.begin(), result.end(), [](Cue a, Cue b) { return a.start < b.start; });
    return result;
}

// Only timing markers split the UTF-8 text. A marked syllable can include
// several code points, punctuation and the space before the next word.
inline Line decode(Cue cue, float limit) {
    Line line;
    line.start = cue.start;
    View body = cue.body;
    bool valid = true, timed = false;
    float start = cue.start;
    auto append = [&](View text, float end) {
        if (text.empty()) return;
        line.text += text;
        // Some exporters timestamp both sides of a separator at the same
        // instant. Keep the space for wrapping without inventing a new beat.
        if (valid && end == start && !line.words.empty() && trim(text).empty()) {
            line.words.back().text += text;
            return;
        }
        if (end <= start || end > limit) valid = false;
        if (timed && valid) line.words.push_back({start, end, std::string(text)});
    };
    std::size_t scan = 0;
    while (true) {
        const auto open = body.find_first_of("<[", scan);
        if (open == View::npos) break;
        const auto close = body.find(body[open] == '<' ? '>' : ']', open + 1);
        if (close == View::npos) break;
        const auto tag = body.substr(open + 1, close - open - 1);
        if (tag.empty() || tag.front() < '0' || tag.front() > '9' || tag.find(':') == View::npos) {
            scan = close + 1;
            continue;
        }
        const auto next = timestamp(tag);
        if (!next || *next < start || *next > limit) valid = false;
        timed = true;
        append(body.substr(0, open), next.value_or(limit));
        start = next.value_or(-1.f);
        body.remove_prefix(close + 1);
        scan = 0;
    }
    // The last marker may explicitly end the previous token, leaving no
    // trailing text. Otherwise the next cue (or track end) closes the token.
    append(body, limit);
    if (!valid) line.words.clear();
    return line;
}
} // namespace lrc

// A silent preview lacks a media duration. Respect the last explicit end
// tag, otherwise allow time to display the final untimed word or plain cue.
inline float lrc_duration(std::string_view source) {
    constexpr float unknown = std::numeric_limits<float>::infinity();
    const auto cues = lrc::cues(source, unknown);
    if (cues.empty()) return 0.f;
    const float last = cues.back().start;
    float end = last;
    for (auto it = cues.rbegin(); it != cues.rend() && it->start == last; ++it) {
        const auto line = lrc::decode(*it, unknown);
        if (line.words.empty()) continue;
        const auto& word = line.words.back();
        end = std::max(end, std::isfinite(word.end) ? word.end : std::max(last + 4.f, word.start + 1.5f));
    }
    return end > last ? end : last + 4.f;
}

inline Sheet parse_lrc(std::string_view source, float duration, std::string_view translations = {}) {
    if (!std::isfinite(duration) || duration <= 0.f) return {};
    const auto cues = lrc::cues(source, duration);
    const auto captions = lrc::cues(translations, duration);
    auto caption = captions.begin();
    std::vector<Line> lines;
    lines.reserve(cues.size());
    for (std::size_t i = 0; i < cues.size();) {
        auto next = i + 1;
        while (next < cues.size() && cues[next].start == cues[i].start) ++next;
        const float end = next < cues.size() ? cues[next].start : duration;
        // A bilingual export can put both tracks at the same timestamp.
        // Prefer a timed original, preserving file order on equal timing.
        auto line = lrc::decode(cues[i++], end);
        while (i < next) {
            auto other = lrc::decode(cues[i++], end);
            if (line.text.empty() || (line.words.empty() && !other.words.empty()))
                std::swap(line, other);
            if (line.translation.empty() && line.text != other.text)
                line.translation = std::move(other.text);
        }
        if (line.text.empty()) continue;
        while (caption != captions.end() && caption->start < line.start) ++caption;
        if (caption != captions.end() && caption->start == line.start)
            line.translation = lrc::decode(*caption, end).text;
        lines.push_back(std::move(line));
    }
    return {std::make_shared<const std::vector<Line>>(std::move(lines))};
}
} // namespace lyrics
