#pragma once

namespace jmn::dsl_runtime { class WindowRef; }
namespace saya { class Window; }
namespace saya::jmn { class WindowSession; }

namespace station {
bool system_uses_light_apps();
void install_drag_dpi(saya::jmn::WindowSession& session);
// Borrow only for the current UI callback. A WindowRef may outlive its session.
saya::Window* native_window(const jmn::dsl_runtime::WindowRef& window);
void request_frame(const jmn::dsl_runtime::WindowRef& window);
bool is_window_maximized(const jmn::dsl_runtime::WindowRef& window);
bool is_window_pinned(const jmn::dsl_runtime::WindowRef& window);
bool set_window_pinned(const jmn::dsl_runtime::WindowRef& window, bool pinned);
void toggle_window_size(const jmn::dsl_runtime::WindowRef& window);
void toggle_fullscreen(const jmn::dsl_runtime::WindowRef& window);
void leave_fullscreen(const jmn::dsl_runtime::WindowRef& window);
bool fullscreen_active(const jmn::dsl_runtime::WindowRef& window);
bool window_moving(const jmn::dsl_runtime::WindowRef& window);
void set_viewer_motion_ms(int duration_ms);
int viewer_motion_ms();
void set_motion(const jmn::dsl_runtime::WindowRef& window, bool disabled);
}
