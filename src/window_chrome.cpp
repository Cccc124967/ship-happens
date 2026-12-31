#include "window_chrome.h"
#include "jmn_application.jmn.h"
#include <dsl/runtime/application.h>
#include <include/ui_animation.h>
#include <include/ui_input.h>
namespace jmn::dsl_runtime { void prepare_public_console(); }
#include "window_motion.h"
#include "window_pin.h"
#if RELAY_EMBEDDED_PLAYER
#include "window_flight.h"
#endif
#include <chrono>

namespace station {
bool system_uses_light_apps() {
    DWORD light = 0, size = sizeof light;
    return RegGetValueW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size) == ERROR_SUCCESS && light != 0;
}

namespace rt = ::jmn::dsl_runtime;
namespace {
thread_local const rt::ApplicationWindows* host = nullptr;
thread_local int viewer_duration = 500;
using Status = saya::WindowViewStatus;
using Rect = saya::WindowRect;
using Clock = std::chrono::steady_clock;

// Each session owns its restore points. A detached video and its parent can
// move independently, and closing either window discards its state and timer.
struct WindowMotion {
    Rect from{}, to{}, normal{}, before_full{};
    Status target = Status::Normal, before_full_status = Status::Normal;
    saya::DisplayId display{};
    Clock::time_point started{};
    int duration = 0;
    bool fullscreen = false, automatic = false;
};

WindowMotion* motion_for(const rt::WindowRef& ref, bool create = false) {
    auto* session = host ? host->find_session(ref) : nullptr;
    if (!session) return nullptr;
    auto& nodes = session->nodes();
    auto* state = nodes.get<WindowMotion>(session->root());
    return state || !create ? state : nodes.attach<WindowMotion>(session->root());
}

Rect frame(const saya::Window& native) {
    const auto pos = native.current_pos();
    const auto size = native.frame_size();
    return {pos.x, pos.y, size.width, size.height};
}

// WINDOWPLACEMENT uses workspace coordinates, except for tool windows.
// A tween changes the normal frame on every WM_MOVE/WM_SIZE. Save the real
// restore location for system restore and dragging down from the title bar.
Rect normal_frame(saya::Window& native, Rect save = {}) {
    const auto hwnd = static_cast<HWND>(native.native_window());
    WINDOWPLACEMENT placement{sizeof(placement)};
    if (!GetWindowPlacement(hwnd, &placement)) return {};
    const auto d = native.display();
    const bool tool = (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0;
    const int dx = tool ? 0 : d.work_area.x - d.bounds.x;
    const int dy = tool ? 0 : d.work_area.y - d.bounds.y;
    auto& r = placement.rcNormalPosition;
    const Rect current{int(r.left) + dx, int(r.top) + dy, int(r.right - r.left), int(r.bottom - r.top)};
    if (save.width > 0 && save.height > 0 &&
        (save.x != current.x || save.y != current.y || save.width != current.width || save.height != current.height)) {
        r = {save.x - dx, save.y - dy, save.x + save.width - dx, save.y + save.height - dy};
        SetWindowPlacement(hwnd, &placement);
    }
    return current;
}

void CALLBACK on_motion(HWND hwnd, UINT, UINT_PTR id, DWORD);
const auto timer_id = reinterpret_cast<UINT_PTR>(&on_motion);

bool advance(saya::Window& native, WindowMotion& m) {
    if (native.status() == Status::Minimized || native.is_resizing()) {
        m.duration = 0;
        return false;
    }
    const float elapsed = std::chrono::duration<float,std::milli>(Clock::now() - m.started).count();
    const float p = m.duration > 0 ? motion::progress(elapsed / m.duration) : 1.f;
    if (p < 1.f && motion::interpolate(native, m.from, m.to, p)) return true;
    m.duration = 0;
    // Expand before becoming topmost, avoiding a fullscreen flash at launch.
    if (m.target == Status::Fullscreen) {
        if (native.status() == Status::Fullscreen) motion::interpolate(native, m.from, m.to, 1.f);
        else if (!native.fullscreen(m.display)) native.restore(saya::null_display, m.before_full);
    } else {
        const bool exiting = native.status() == Status::Fullscreen;
        if (exiting && !native.exit_fullscreen(saya::null_display, m.to)) return false;
        if (m.target == Status::Maximized) {
            if (!exiting && native.status() == Status::Maximized) motion::interpolate(native, m.from, m.to, 1.f);
            if (native.maximize()) normal_frame(native, m.normal);
        } else if (!exiting || native.status() != Status::Normal) {
            native.restore(saya::null_display, m.to);
        }
    }
    return false;
}

void CALLBACK on_motion(HWND hwnd, UINT, UINT_PTR id, DWORD) {
    if (host) {
        for (const auto& ref : host->list_windows()) {
            auto* native = native_window(ref);
            if (!native || native->native_window() != hwnd) continue;
            auto* m = motion_for(ref);
            if (m && m->automatic && m->duration && advance(*native, *m)) return;
            break;
        }
    }
    KillTimer(hwnd, id);
}

bool start(saya::Window& native, WindowMotion& m, int duration, bool automatic) {
    auto hwnd = static_cast<HWND>(native.native_window());
    if (m.automatic && m.duration) KillTimer(hwnd, timer_id);
    m.automatic = automatic;
    m.started = Clock::now();
    m.duration = saya::Window::system_reduced_motion() ? 0 : std::max(0, duration);
    if (m.duration && (!automatic || SetTimer(hwnd, timer_id, 12, on_motion))) return true;
    m.duration = 0;
    return advance(native, m);
}

// WindowSession follows Windows' animation setting. While the user has
// explicitly turned motion off, keep that override on this window alone.
struct MotionOverride {
    saya::jmn::UIAnimationContext& clock;
    saya::WindowEventSubscription subscription;
    MotionOverride(saya::jmn::UIAnimationContext& owner, saya::Window& native)
        : clock(owner), subscription(native.subscribe(this, &MotionOverride::on_change)) {}
    void on_change(const saya::WindowReducedMotionChangedEvent&) {
        clock.set_reduced_motion(true);
    }
};

class DesktopApplication : public JmnApplicationEntry {
public:
    ~DesktopApplication() { host = nullptr; }

    void update(rt::ApplicationWindows& windows) {
        host = &windows;
        JmnApplicationEntry::update(windows);
        const auto open = windows.list_windows();
        for (const auto& ref : open) {
            if (auto* session = windows.find_session(ref)) {
                install_drag_dpi(*session);
                install_window_pin(*session);
            }
        }
        if (main_window_.valid() || open.empty()) return;
        main_window_ = open.front();
        auto* session = windows.find_session(main_window_);
        presses_ = session->native().subscribe(this, &DesktopApplication::on_press);
    }

private:
    // Observe the window event without taking pointer capture from JMN's native drag.
    void on_press(const saya::WindowMousePressedEvent& event) {
        if (event.button != saya::MouseButton::Left || event.click_count != 2) return;
        auto* session = host->find_session(main_window_);
        if (!session || session->native().is_resizing()) return;
        const float scale = session->native().dpi_scale();
        if (!session->input().window_drag_at(session->root(), {event.position.x / scale, event.position.y / scale})) return;
        toggle_window_size(main_window_);
    }

    rt::WindowRef main_window_;
    saya::WindowEventSubscription presses_;
};
}

saya::Window* native_window(const rt::WindowRef& window) {
    auto* session = host ? host->find_session(window) : nullptr;
    return session ? &session->native() : nullptr;
}

void request_frame(const rt::WindowRef& window) {
    if (auto* session = host ? host->find_session(window) : nullptr) session->request_frame();
}

bool is_window_maximized(const rt::WindowRef& window) {
    auto* native = native_window(window);
    return native && native->status() == saya::WindowViewStatus::Maximized;
}

bool is_window_pinned(const rt::WindowRef& window) {
    auto* native = native_window(window);
    return native && native->always_on_top();
}

bool set_window_pinned(const rt::WindowRef& window, bool pinned) {
    auto* native = native_window(window);
    if (!native) return false;
    if (native->always_on_top() == pinned) return pinned;
    native->set_always_on_top(pinned);
#if RELAY_EMBEDDED_PLAYER
    lab::sync_player_pin();
#endif
    return native->always_on_top();
}

void toggle_window_size(const rt::WindowRef& window) {
    auto* native = native_window(window);
    if (!native || !native->native_window() || native->status() == Status::Minimized ||
        native->status() == Status::Fullscreen || native->is_resizing()) return;
    auto* m = motion_for(window, true);
    if (!m || (m->duration && m->fullscreen)) return;
    const bool maximize = (m->duration ? m->target : native->status()) != Status::Maximized;
    m->from = frame(*native);
    if (!m->duration) m->normal = maximize ? m->from : normal_frame(*native);
    if (!maximize && m->normal.width <= 0) {
        native->restore();
        return;
    }
    m->fullscreen = false;
    m->target = maximize ? Status::Maximized : Status::Normal;
    m->to = maximize ? native->display().work_area : m->normal;
    start(*native, *m, viewer_motion_ms(), true);
}

bool motion::begin_fullscreen(const rt::WindowRef& window, int duration_ms, bool automatic) {
    auto* native = native_window(window);
    if (!native || !native->native_window() || native->status() == Status::Minimized ||
        native->is_resizing()) return false;
    auto* m = motion_for(window, true);
    if (!m) return false;
    const auto display = native->display();
    const bool reversing = m->duration && m->fullscreen;
    const auto current = m->duration ? m->target : native->status();
    // Always sample the live frame on reversal. Keep both restore points,
    // including a pending maximize/restore interrupted by the F key.
    m->from = frame(*native);
    if (current != Status::Fullscreen && !reversing) {
        m->before_full = m->duration ? m->to : m->from;
        m->before_full_status = current;
        m->display = display.id;
        // WM_SIZE may unmaximize the window mid-tween. Preserve the OS
        // restore point separately, including for a system-maximized source.
        if (!m->duration && current == Status::Maximized) m->normal = normal_frame(*native);
    } else if (!m->before_full.width || m->display != display.id) {
        native->exit_fullscreen(display.id);
        m->duration = 0;
        return false;
    }
    m->fullscreen = true;
    m->target = current == Status::Fullscreen ? m->before_full_status : Status::Fullscreen;
    m->to = m->target == Status::Fullscreen ? display.bounds : m->before_full;
    return start(*native, *m, duration_ms, automatic);
}

bool motion::advance_fullscreen(const rt::WindowRef& window) {
    auto* m = motion_for(window);
    auto* native = native_window(window);
    return native && m && m->duration && m->fullscreen && (m->automatic || advance(*native, *m));
}

void toggle_fullscreen(const rt::WindowRef& window) {
    motion::begin_fullscreen(window, viewer_motion_ms(), true);
}

void leave_fullscreen(const rt::WindowRef& window) {
    auto* m = motion_for(window);
    if (m && m->duration ? m->target == Status::Fullscreen : window.is_fullscreen()) toggle_fullscreen(window);
}

bool fullscreen_active(const rt::WindowRef& window) {
    const auto* m = motion_for(window);
    return (m && m->duration && m->fullscreen) || window.is_fullscreen();
}

bool window_moving(const rt::WindowRef& window) {
    const auto* m = motion_for(window);
    return m && m->duration;
}

void set_viewer_motion_ms(int duration_ms) {
    viewer_duration = std::max(duration_ms, 0);
}

int viewer_motion_ms() {
    return saya::Window::system_reduced_motion() ? 0 : viewer_duration;
}

void set_motion(const rt::WindowRef& window, bool disabled) {
    auto* session = host ? host->find_session(window) : nullptr;
    if (!session) return;
    auto& nodes = session->nodes();
    const auto root = session->root();
    auto* clock = saya::jmn::UIAnimationContext::for_node(nodes, root);
    if (!clock) return;
    auto* local = nodes.get<MotionOverride>(root);
    if (disabled && !local) {
        nodes.attach<MotionOverride>(root, *clock, session->native());
    } else if (!disabled && local) {
        local->subscription.reset();
        nodes.detach<MotionOverride>(root);
    }
    const bool reduced = disabled || saya::Window::system_reduced_motion();
    if (clock->reduced_motion() == reduced) return;
    clock->set_reduced_motion(reduced);
    session->request_frame();
}
}

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    jmn::dsl_runtime::prepare_public_console();
    return jmn::dsl_runtime::run_application<station::DesktopApplication>();
}
