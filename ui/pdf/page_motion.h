#pragma once
#include <algorithm>
#include <chrono>
#include <cmath>

namespace relaypdf {
using Clock = std::chrono::steady_clock;

// One standard wheel notch is 120. Fractional events on a precision wheel
// must neither race through the document nor leak into the next gesture.
struct Wheel {
    float x, y;
    double delta;
    bool control;
    bool precise;
    Clock::time_point time;
};
struct WheelSteps {
    double remainder = 0;
    bool precise = false;
    Clock::time_point last{};
    bool operator==(const WheelSteps&) const = default;
    int pages(const Wheel& e) {
        if (e.control || precise!=e.precise || e.time-last>std::chrono::milliseconds(260) || remainder*e.delta<0)
            remainder=0;
        last=e.time;
        precise=e.precise;
        if (e.control) return 0;
        remainder+=e.delta;
        const double threshold=e.precise ? 480. : 120.;
        const int steps=int(std::clamp(std::trunc(remainder/threshold),-10000.,10000.));
        remainder=std::fmod(remainder,threshold);
        return -steps;
    }
};
inline float ease_out(float t) {
    const float left=1.f-std::clamp(t,0.f,1.f);
    return 1.f-left*left*left;
}
struct Pose {
    float zoom=1, vx=0, vy=0;
    bool operator==(const Pose&) const = default;
};
struct Viewport : Pose {
    float ratio=1, cw=1, ch=1;
    float base_width() const { return std::min(cw,ch*ratio); }
    float base_height() const { return base_width()/ratio; }
    float width() const { return base_width()*zoom; }
    float height() const { return base_height()*zoom; }
    float left() const { return (cw-width())*.5f+vx; }
    float top() const { return (ch-height())*.5f+vy; }
    bool operator==(const Viewport&) const = default;
    // Zooming out at a page edge can expose a margin. Let the next drag
    // close it without snapping the paper back on the first pixel of motion.
    void pan(float dx,float dy) {
        const float mx=base_width()*(zoom-1)*.5f, my=base_height()*(zoom-1)*.5f;
        vx=std::clamp(vx+dx,std::min(-mx,vx),std::max(mx,vx));
        vy=std::clamp(vy+dy,std::min(-my,vy),std::max(my,vy));
    }
    Pose anchored(float target,float x,float y) const {
        const float ax=std::clamp(x,left(),left()+width())-cw*.5f;
        const float ay=std::clamp(y,top(),top()+height())-ch*.5f;
        const float next=target<1.00001f ? 1.f : std::min(target,5.f);
        if(next==1.f)return {};
        if(next==zoom)return *this;
        return {next,ax+(vx-ax)*next/zoom,ay+(vy-ay)*next/zoom};
    }
};

struct Zoom {
    Pose from, to;
    Clock::time_point start{};
    int ms=0;
    bool operator==(const Zoom&) const = default;
    void begin(Viewport& v,float level,float x,float y,Clock::time_point now,int duration) {
        from=v;
        to=v.anchored(level,x,y);
        start=now;
        ms=from==to?0:duration;
        if(!ms)static_cast<Pose&>(v)=to;
    }
    void sample(Viewport& v,Clock::time_point now) {
        if(!ms)return;
        const float t=std::chrono::duration<float,std::milli>(now-start).count()/ms;
        const float p=ease_out(t);
        // The same factor for scale and both offsets pins the chosen
        // point to the cursor throughout the tween, not just at the end.
        v.zoom=std::lerp(from.zoom,to.zoom,p);
        v.vx=std::lerp(from.vx,to.vx,p);
        v.vy=std::lerp(from.vy,to.vy,p);
        if(t>=1)ms=0;
    }
};

struct PageTurn {
    Clock::time_point start{};
    int ms=0;
    float distance=0, progress=1;
    bool operator==(const PageTurn&) const = default;
    void begin(float height,int direction,Clock::time_point now,int duration) {
        start=now;
        ms=duration;
        distance=direction*std::min(48.f,height*.085f);
        progress=ms ? 0.f : 1.f;
    }
    void sample(Clock::time_point now) {
        if(!ms)return;
        const float t=std::chrono::duration<float,std::milli>(now-start).count()/ms;
        progress=ease_out(t);
        if(t>=1)ms=0;
    }
};
} // namespace relaypdf
