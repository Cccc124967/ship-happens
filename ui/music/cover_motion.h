#pragma once

#include <algorithm>
#include <cmath>

namespace album {

enum Style { suspended, vinyl, depth };

struct Spring {
    float value = 0, velocity = 0;
    bool operator==(const Spring&) const = default;
    void follow(float target, float dt, float stiffness, float damping) {
        // Substeps keep the damped response stable on a slow presentation.
        const int steps = std::max(1,int(std::ceil(dt*180.f)));
        const float h = dt / steps;
        for (int i = 0; i < steps; ++i) {
            velocity += ((target-value)*stiffness - damping*velocity)*h;
            value += velocity*h;
        }
        if (std::abs(value-target) < 0.0003f && std::abs(velocity) < 0.004f) {
            value = target;
            velocity = 0;
        }
    }
    bool resting(float target) const { return value == target && velocity == 0; }
};

// Ease the speed itself before applying smoothstep to the travelled distance.
// Keeping velocity on a reversal lets a second press catch a moving sleeve.
struct Glide {
    float progress = 0, velocity = 0;
    bool operator==(const Glide&) const = default;
    float value() const { return progress*progress*(3.f-2.f*progress); }
    bool active() const { return progress > 0.f && progress < 1.f; }
    void follow(bool on,float dt) {
        constexpr float travel = .66f, tau = .08f;
        const float target = (on ? 1.f : -1.f)/travel;
        const float dv = (target-velocity)*(-std::expm1(-dt/tau));
        progress += target*dt - tau*dv;
        velocity += dv;
        if (progress <= 0.f || progress >= 1.f) {
            progress = std::clamp(progress,0.f,1.f);
            velocity = 0;
        }
    }
};

struct Motion {
    int frame = 0, presented = -1;
    Spring x, y, opening;
    // Animate a fraction of the current edge. Resizing the window should
    // never leave the record catching up with its sleeve.
    static float offset(int style, bool playing) {
        return style == vinyl ? (playing ? .302f : .199f) : 0.f;
    }
    float spread(int style, bool playing, bool reduced) const {
        return reduced ? offset(style,playing) : opening.value;
    }
    float degrees = 0, speed = 0, phase = 0;
    Glide floating, zoom;
    bool operator==(const Motion&) const = default;
    float lift() const { return std::sin(phase)*floating.value(); }
    float breathe() const { return std::cos(phase)*floating.value(); }
    bool gliding(int style) const { return style == suspended || zoom.active(); }
    float scale(int style, bool playing, bool reduced) const {
        const bool blend = !reduced && (zoom.active() ||
                           (style == suspended && (presented == suspended || presented < 0)));
        return std::lerp(.946f,1.f,blend ? zoom.value() : float(playing));
    }

    bool moving(int style, bool playing, bool over, float px, float py) const {
        if (style != presented || !opening.resting(offset(style,playing))) return true;
        if (floating.progress != float(style == suspended && playing) || zoom.active()) return true;
        if (style == depth) return !x.resting(over ? px : 0) || !y.resting(over ? py : 0);
        return playing || speed > 0;
    }
    void step(float dt, int style, bool playing, bool over, float px, float py) {
        dt = std::clamp(dt,0.f,0.064f);
        opening.follow(offset(style,playing),dt,278.f,25.f);
        // Integrate the platter speed, not a looping angle. Pause and resume
        // keep the groove and the label exactly where the motor left them.
        const float drive = style == vinyl && playing ? 72.f : 0.f;
        const float tau = drive > speed ? .18f : .28f;
        const float approach = -std::expm1(-dt/tau);
        degrees = std::fmod(degrees + drive*dt + (speed-drive)*tau*approach,360.f);
        speed += (drive-speed)*approach;
        if (speed < .05f && drive == 0) speed = 0;
        floating.follow(style == suspended && playing,dt);
        // Mode changes fade the oscillation without replaying the size change.
        // Finish a pending play/pause glide even after leaving suspended mode.
        if (presented >= 0 && presented != suspended && !zoom.active())
            zoom.progress = float(playing);
        if (gliding(style)) zoom.follow(playing,dt);
        phase = std::fmod(phase + dt*1.55f,6.2831853f);
        if (style == depth) {
            x.follow(over ? px : 0.f,dt,245.f,22.f);
            y.follow(over ? py : 0.f,dt,245.f,22.f);
        } else x = y = {};
        presented = style;
        ++frame;
    }
};

inline float axis(float coordinate, float extent) {
    return std::clamp(coordinate*2.f/std::max(1.f,extent)-1.f,-1.f,1.f);
}
} // namespace album
