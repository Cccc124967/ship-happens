#pragma once

#include "window_chrome.h"
#include <dsl/runtime/window_ref.h>
#include <algorithm>
#include <cmath>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace station::motion {
inline int pixels(float value) { return static_cast<int>(std::lround(value)); }

// The same cubic-bezier(0.10, 0, 0.24, 1) as the home scene. Solve x for
// elapsed wall time so a missed presentation never slows the flight.
inline float progress(float elapsed) {
    if (elapsed <= 0.f || elapsed >= 1.f) return std::clamp(elapsed,0.f,1.f);
    float lo = 0.f, hi = 1.f;
    for (int i = 0; i < 16; ++i) {
        const float t = (lo + hi)*0.5f;
        const float x = t*(0.30f + t*(0.12f + t*0.58f));
        if (x < elapsed) lo = t;
        else hi = t;
    }
    return hi*hi*(3.f - 2.f*hi);
}

inline bool interpolate(saya::Window& window, saya::WindowRect from, saya::WindowRect to, float t) {
    const auto mix = [t](int a, int b) { return pixels(std::lerp(float(a),float(b),t)); };
    return SetWindowPos(static_cast<HWND>(window.native_window()),nullptr,
                        mix(from.x,to.x),mix(from.y,to.y),
                        mix(from.width,to.width),mix(from.height,to.height),
                        SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

// The embedded video already owns a frame timer. It can drive the same
// transition without scheduling a second clock on that window.
bool begin_fullscreen(const jmn::dsl_runtime::WindowRef& window, int duration_ms, bool automatic);
bool advance_fullscreen(const jmn::dsl_runtime::WindowRef& window);
}
