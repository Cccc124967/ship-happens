#pragma once

#include <functional>
#include <string>

namespace jmn::dsl_runtime { class WindowRef; }

namespace station {
// All calls belong to the main UI thread. Both entry points bind the main
// window. Only hide it once Explorer has accepted a working restore icon.
bool hide_to_tray(const jmn::dsl_runtime::WindowRef& window, bool notify);
void restore_from_tray();

// Frame-driven JMN timers may stall while hidden or minimized. Register on
// enqueue, retaining only a weak reference to the current account's queue.
// Return false when idle. The native timer also stops on return to the UI.
void set_tray_poll(const jmn::dsl_runtime::WindowRef& window, std::function<bool()> poll);
void tray_notify(std::string title, std::string message);
void clear_tray_notifications();
bool take_tray_exit();
void tray_shutdown();
}
