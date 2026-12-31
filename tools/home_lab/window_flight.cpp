#include "window_flight.h"

#include "window_motion.h"
#if RELAY_PRODUCTION
#include "desktop_tray.h"
#endif
#include <chrono>

namespace lab {
namespace {
using Clock = std::chrono::steady_clock;
using jmn::dsl_runtime::WindowRef;
using saya::WindowRect;
using saya::WindowViewStatus;

struct Bounds {
    float x, y, width, height;
};

enum class Phase { ready, outward, floating, inward, docked };

// Both hosts share one player. Keep weak refs, never an HWND or a session
// pointer, since both native windows can disappear between frames.
struct Flight {
    WindowRef home;
    WindowRef player;
    Bounds dock{};
    WindowRect from{}, floating{};
    Phase phase = Phase::ready;
    Clock::time_point started;
};
thread_local Flight flight;
thread_local WindowRef hidden_cursor;

using station::motion::pixels;
using station::motion::progress;
using station::motion::interpolate;

// Read the main window's current screen origin on every return frame. A
// maximized borderless window can have an invisible non-client inset.
WindowRect dock_rect(saya::Window& main) {
    POINT origin{};
    ClientToScreen(static_cast<HWND>(main.native_window()), &origin);
    const float scale = main.dpi_scale();
    const auto& b = flight.dock;
    return {static_cast<int>(origin.x) + pixels(b.x*scale),
            static_cast<int>(origin.y) + pixels(b.y*scale),
            std::max(1,pixels(b.width*scale)), std::max(1,pixels(b.height*scale))};
}

WindowRect floating_rect(const saya::Display& display) {
    const auto& work = display.work_area;
    const int inset = pixels(28*display.dpi_scale);
    // Preserve the file rail on the left, and the status bar below the film.
    const int available = std::min(work.width - 2*inset, (work.height - 2*inset)*16/9);
    const int width = std::clamp(available,pixels(776*display.dpi_scale),pixels(900*display.dpi_scale));
    const int height = pixels(width*9.f/16.f);
    return {work.x + std::max(0,work.width - width - inset),
            work.y + std::max(0,std::min(inset,work.height-height)), width, height};
}

}

void conceal_cursor(const WindowRef& ref, bool hide) {
    auto* native = station::native_window(ref);
    if (!native) return;
    if (hide) {
        if (native->has_custom_cursor()) return;
        constexpr std::uint8_t clear[4] = {};
        if (native->set_custom_cursor(saya::CursorImage{clear,sizeof(clear),1,1}))
            hidden_cursor = ref;
    } else if (station::native_window(hidden_cursor) == native && native->clear_custom_cursor()) {
        hidden_cursor = {};
    }
}

void finish_flight() {
    // Signing out or removing the file can unmount a fullscreen host without
    // another pointer event. Only undo this player's own cursor override.
    if (hidden_cursor.valid()) conceal_cursor(hidden_cursor, false);
    flight = {};
}

bool begin_fullscreen(const WindowRef& ref, int duration_ms) {
    conceal_cursor(ref, false);
    return station::motion::begin_fullscreen(ref, duration_ms, false);
}

bool advance_fullscreen(const WindowRef& ref) {
    return station::motion::advance_fullscreen(ref);
}

void land_at(const WindowRef& home, float x, float y, float width, float height) {
    if (!(width > 0 && height > 0)) return;
    flight.home = home;
    flight.dock = {x,y,width,height};
}

void prepare_flight(const WindowRef& home, float x, float y, float width, float height) {
    flight = {};
    land_at(home,x,y,width,height);
}

// The detached player must be able to appear above its pinned home window.
void sync_player_pin() {
    if (auto* child = station::native_window(flight.player))
        child->set_always_on_top(station::is_window_pinned(flight.home));
}

void wake_home() {
#if RELAY_PRODUCTION
    station::restore_from_tray();
#endif
    if (auto* main = station::native_window(flight.home)) {
        if (main->status() == WindowViewStatus::Minimized) main->restore();
        // Bring the destination forward without covering the playing film
        // between the return request and the first motion sample.
        auto* child = station::native_window(flight.player);
        if (child && child->native_window() && child->status() != WindowViewStatus::Minimized) {
            child->set_keyboard_focus();
            // Inserting a pinned window behind an ordinary one silently unpins it.
            if (main->always_on_top() == child->always_on_top())
                SetWindowPos(static_cast<HWND>(main->native_window()),static_cast<HWND>(child->native_window()),
                             0,0,0,0,SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        } else {
            main->set_keyboard_focus();
        }
    }
}

std::uint32_t flight_display() { return flight.home.display().id; }

// Bind the initial location directly, avoiding a flash at the desktop center
// before the first timer fires. JMN positions are work-area-relative DIPs.
float flight_x() {
    auto* main = station::native_window(flight.home);
    if (!main) return 0.f;
    const auto d = main->display();
    return (dock_rect(*main).x - d.work_area.x)/d.dpi_scale;
}
float flight_y() {
    auto* main = station::native_window(flight.home);
    if (!main) return 0.f;
    const auto d = main->display();
    return (dock_rect(*main).y - d.work_area.y)/d.dpi_scale;
}
float flight_width() { return std::max(1.f,flight.dock.width); }
float flight_height() { return std::max(1.f,flight.dock.height); }

bool fly_window(const WindowRef& player, bool returning, int duration_ms) {
    auto* main = station::native_window(flight.home);
    auto* child = station::native_window(player);
    if (!main || !child || !child->native_window()) return true;
    const Phase moving = returning ? Phase::inward : Phase::outward;
    const Phase done = returning ? Phase::docked : Phase::floating;
    if (flight.phase == done) return true;
    if (flight.phase != moving) {
        flight.player = player;
        sync_player_pin();
        if (returning) {
            if (main->status() == WindowViewStatus::Minimized) main->restore();
            if (child->status() == WindowViewStatus::Fullscreen) {
                conceal_cursor(player,false);
                child->exit_fullscreen(saya::null_display,child->display().bounds);
            }
            if (child->status() != WindowViewStatus::Normal) child->restore();
            // Return from wherever the user moved or resized this window.
            child->set_keyboard_focus();
        }
        const auto pos = child->current_pos();
        const auto size = child->frame_size();
        flight.from = {pos.x,pos.y,size.width,size.height};
        flight.floating = floating_rect(main->display());
        flight.started = Clock::now();
        flight.phase = moving;
    }

    const auto target = returning ? dock_rect(*main) : flight.floating;
    const auto ms = std::chrono::duration<float,std::milli>(Clock::now()-flight.started).count();
    const float t = duration_ms > 0 && !saya::Window::system_reduced_motion() ? progress(ms/duration_ms) : 1.f;
    // Position and size change atomically. The native WM_MOVE and WM_SIZE
    // callbacks keep JMN's client bounds in sync throughout the flight.
    interpolate(*child,flight.from,target,t);
    if (t < 1.f) return false;
    flight.phase = done;
    if (returning) main->set_keyboard_focus();
    return true;
}
}
