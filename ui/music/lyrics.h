#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

namespace lyrics {
struct Word {
    float start = 0, end = 0;
    std::string text;
    bool operator==(const Word&) const = default;
};

struct Line {
    float start = 0;
    std::string text, translation;
    std::vector<Word> words;
    bool operator==(const Line&) const = default;
};

// Immutable time-ordered cues can be shared by the clock, the view and a
// second surface. A seek is a binary search, independent of the last frame.
struct Sheet {
    std::shared_ptr<const std::vector<Line>> lines;
    bool operator==(const Sheet&) const = default;
    int size() const { return lines ? int(lines->size()) : 0; }
    const Line& at(int id) const { return lines->at(id); }
    int current(float time) const {
        if (!size()) return -1;
        auto next = std::upper_bound(lines->begin(),lines->end(),time,
            [](float t, const Line& line) { return t < line.start; });
        return int(next-lines->begin())-1;
    }
};

inline float unit(float t) { return std::clamp(t,0.f,1.f); }
inline float ease(float t) {
    t = unit(t);
    const float s = 1.f-t;
    return 1.f-s*s*s*s*(1.f+4.f*t);
}

// A gentler initial acceleration and a longer coast than the short UI tween.
// Peak speed is at one third of the travel, with zero velocity at both ends.
inline float glide(float t) {
    const float u = unit(t);
    return u*u*(6.f+u*(3.f*u-8.f));
}
inline float smooth(float t) {
    const float u = unit(t);
    return u*u*(3.f-2.f*u);
}

struct Row {
    int id;
    float y, focus, alpha;
    float emphasis = focus;
    bool operator==(const Row&) const = default;
    float depth() const { return std::abs(y); }
    float scale() const { return std::lerp(.94f,1.f,emphasis); }
    float opacity(float review, float hover = 0) const {
        const float past = unit(-y);
        const float secondary = std::lerp(.54f,.405f,unit(depth()-1.f))-.085f*past;
        const float visible = std::lerp(secondary,.82f,review);
        // Finish the fade before either line of a bilingual cue reaches the clip.
        const float edge = 1.f-unit((depth()-2.f)/.32f);
        return alpha*std::max(std::lerp(visible,1.f,std::max(emphasis,focus)),hover*.92f)*edge;
    }
    float blur(float amount, float fontSize) const {
        // Measure softness against the font, so a compact window still has
        // readable neighbors and fullscreen doesn't flatten the depth.
        const float radius = std::lerp(.048f,.072f,unit(depth()-1.f))+.010f*unit(-y);
        return amount*(1.f-focus)*fontSize*radius;
    }
};

// Timestamp groups are indivisible. Keep the visible word and its following
// space separate so a wrap does not leave a leading space on the new line.
struct Token {
    int id;
    Word word;
    bool space;
    bool operator==(const Token&) const = default;

    // Sample both envelopes from the same clock, with a soft lead into the cue.
    float elapsed(float time) const { return time-word.start+.11f; }
    float light(float time,float strength) const {
        const float rise = std::clamp(.14f+.8f*(word.end-word.start),.34f,.64f);
        return std::lerp(1.f,.39f+.61f*smooth(elapsed(time)/rise),strength);
    }
    float lift(float time,float size,float strength) const {
        const float rise = std::clamp(.2f+.6f*(word.end-word.start),.42f,.68f);
        // A fast syllable can crest while the next one is already rising.
        const float up = smooth(elapsed(time)/rise);
        const float release = smooth(std::min(elapsed(time)-rise,time-word.end+.12f)/.62f);
        return -std::min(1.3f,size*.024f)*strength*up*(1.f-release);
    }
};
inline std::vector<Token> tokens(const Line& line) {
    std::vector<Token> result;
    result.reserve(line.words.size());
    for (const auto& word:line.words) {
        auto first = word.text.find_first_not_of(" \t");
        if (!result.empty() && first!=0) result.back().space = true;
        if (first==std::string::npos) continue;
        const auto end = word.text.find_last_not_of(" \t")+1;
        result.push_back({int(result.size()),{word.start,word.end,word.text.substr(first,end-first)},
                          end<word.text.size()});
    }
    return result;
}

// Timing and wrapping are independent. A Korean word can carry several
// timestamps. Keep it together, then let the native Wrap lay out words.
// For continuous CJK text prefer punctuation and balance long phrases.
struct Run {
    int id;
    std::vector<Token> parts;
    bool operator==(const Run&) const = default;
};
inline std::vector<Run> runs(const Line& line, float inkWidth, float size) {
    const auto parts = tokens(line);
    std::vector<Run> result;
    const int limit = std::max(1,int(inkWidth/size));
    auto cells = [](const Token& token) {
        return int(std::count_if(token.word.text.begin(),token.word.text.end(),
                                 [](unsigned char c) { return (c&0xc0)!=0x80; }));
    };
    auto boundary = [](const Token& token) {
        const auto& text = token.word.text;
        return token.space || text.ends_with("，") || text.ends_with("。")
            || text.ends_with("、") || text.ends_with("？") || text.ends_with("！");
    };
    for (int at=0;at<int(parts.size());) {
        int end=at, remaining=0;
        do { remaining+=cells(parts[end++]); }
        while (end<int(parts.size()) && !boundary(parts[end-1]));
        while (at<end) {
            const int rows = std::max(1,(remaining+limit-1)/limit);
            const int goal = (remaining+rows-1)/rows;
            const int first=at;
            int used=0;
            do { used+=cells(parts[at++]); }
            while (at<end && used+cells(parts[at])<=goal);
            result.push_back({first,{parts.begin()+first,parts.begin()+at}});
            remaining-=used;
        }
    }
    return result;
}

// Only the nearby cues are mounted. Use the measured, untransformed height
// (including translation and wrapped rows) in both placement and hit testing.
struct Placement {
    float y, height, visibility;
    bool operator==(const Placement&) const = default;
};
struct Heights {
    struct Metric {
        int id = -1;
        float height = 0;
        bool operator==(const Metric&) const = default;
    };
    std::array<Metric,16> cache{};
    bool operator==(const Heights&) const = default;
    void measure(int id,float h) { cache[unsigned(id)%cache.size()] = {id,h}; }
    float span(int id,float pitch) const {
        const auto& entry=cache[unsigned(id)%cache.size()];
        return entry.id==id ? std::max(pitch,entry.height) : pitch;
    }
    Placement place(const Row& row, float viewport, float pitch) const {
        // Interpolate the center between adjacent cues. Every gap consists
        // of half the previous block plus half the next, even during resize.
        float y=0;
        const int step = row.y>0 ? -1 : 1;
        for (int k=0; k<row.depth(); ++k) {
            const int id = row.id+k*step;
            y -= step*unit(row.depth()-k)*.5f*(span(id,pitch)+span(id+step,pitch));
        }
        const float h = span(row.id,pitch);
        const float clearance = viewport*.5f-std::abs(y);
        const float fade = std::min(h,viewport*.46f);
        return {y,h,smooth((clearance-.14f*fade)/std::max(1.f,.44f*fade))};
    }
};

// All offsets are in rows, never DIPs. Layout can change during a handoff
// without starting a second animation or changing the pointer mapping.
struct Flow {
    using Clock = std::chrono::steady_clock;
    static constexpr float stagger = .055f;
    static constexpr float travel = .640f;
    static constexpr float sharpen = .210f;
    static constexpr float linger = .040f;
    static constexpr float soften = .240f;
    static constexpr float resize = .460f;
    static constexpr float wheel_pitch = 60.f;

    std::vector<Row> visible, origin;
    int frame = 0, current = -2, count = 0;
    float center = 0, direction = 0, age = 0, review = 0;
    bool browsing = false, running = false, jump = false;
    Clock::time_point last{};
    bool operator==(const Flow&) const = default;

    bool changed(int cue, int n, bool reading, float offset) const {
        return cue != current || count != n || reading != browsing
               || (reading && center != offset/wheel_pitch);
    }
    bool needs(int cue, int n, bool reading, float offset) const {
        return running || changed(cue,n,reading,offset);
    }
    void target(int cue, int n, bool reading, float offset, bool instant) {
        const float next = reading ? offset/wheel_pitch : float(std::max(cue,0));
        const float delta = next-center;
        const bool initial = current == -2 || count != n;
        const bool shortMove = !initial && !reading && !browsing && std::abs(delta)<=1.01f;
        direction = delta < 0 ? -1.f : 1.f;
        jump = std::abs(delta)>3.f;
        const bool snap = initial || instant;
        const float drift = jump ? direction*.55f : delta;
        origin.clear();
        for (int id = std::max(0,int(std::floor(next))-4); id <= std::min(n-1,int(std::ceil(next))+4); ++id) {
            const float y = id-next;
            Row row{id,y,float(id==cue),1.f};
            if (!snap) {
                auto old = std::find_if(visible.begin(),visible.end(),[id](Row r){return id==r.id;});
                if (!jump && old!=visible.end()) row = *old;
                else row = {id,y+drift,0.f,0.f};
            }
            origin.push_back(row);
        }
        visible = origin;
        age = 0;
        center = next;
        count = n;
        current = cue;
        browsing = reading;
        staggered = shortMove;
        fromReview = review;
        running = !snap;
        if (snap) review = float(reading);
    }
    // Interruption starts from the last displayed position of each line.
    // The departing line leads, then the incoming one and its neighbors.
    void sample(float dt) {
        if (!running) return;
        age += std::max(0.f,dt);
        const float duration = browsing ? .275f : staggered ? travel : .42f;
        review = std::lerp(fromReview,float(browsing),ease(age/.32f));
        running = age < .32f;
        for (std::size_t i=0;i<visible.size();++i) {
            const Row from=origin[i];
            const float dest=from.id-center;
            const float delay=staggered ? stagger*std::clamp(1.f+dest*direction,0.f,4.f) : 0.f;
            const float t = (age-delay)/duration;
            const float y = std::lerp(from.y,dest,staggered ? glide(t) : ease(t));
            // Focus the incoming line before its own delayed lift. Let the
            // old line retain its brightness as it begins to leave.
            const bool incoming = from.id==current;
            const float optical = incoming ? age/sharpen : (age-linger)/soften;
            const float focus = std::lerp(from.focus,float(incoming),smooth(optical));
            const float weight = std::lerp(from.emphasis,float(incoming),
                                            glide(age/std::min(duration,resize)));
            visible[i] = {from.id,y,focus,std::lerp(from.alpha,1.f,ease(age/.31f)),weight};
            running |= t < 1.f;
        }
    }
    void advance(int cue, int n, bool reading, float offset, bool instant) {
        const auto now = Clock::now();
        const bool change = changed(cue,n,reading,offset);
        if (change || instant) target(cue,n,reading,offset,instant);
        sample(change ? .014f : std::chrono::duration<float>(now-last).count());
        last = now;
        ++frame;
    }
    int hit(float localY, float height, float pitch, const Heights& heights = {}) const {
        float distance = .48f;
        int id = -1;
        for (auto row : visible) {
            const auto box = heights.place(row,height,pitch);
            const float d = std::abs(localY-height*.5f-box.y)/box.height;
            if (d < distance && row.opacity(review)*box.visibility>.11f) { distance=d; id=row.id; }
        }
        return id;
    }
private:
    float fromReview = 0;
    bool staggered = false;
};

inline float font(float w,float h,float dual) {
    return std::clamp(std::min((w-40.f)/12.f,h/std::lerp(11.8f,14.1f,dual)),17.f,65.f);
}
inline float pitch(float w,float h,float dual) {
    return std::max(h/5.65f, font(w,h,dual)*std::lerp(2.15f,2.6f,dual));
}
} // namespace lyrics
