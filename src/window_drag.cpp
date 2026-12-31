#include "window_chrome.h"
#include <include/ui_application.h>
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <cstdlib>

namespace station {
namespace {
// At a seam, scaling around a grip near one end can send the majority of
// the window straight back to the previous monitor. Find the smallest
// shift toward the destination that keeps the new DPI. Only run on a switch.
void keep_on_monitor(RECT& rect, HMONITOR target) {
    const auto other = MonitorFromRect(&rect, MONITOR_DEFAULTTONEAREST);
    if (other == target) return;
    MONITORINFO to{sizeof(to)}, from{sizeof(from)};
    if (!GetMonitorInfoW(target, &to) || !GetMonitorInfoW(other, &from)) return;
    const auto& a = to.rcMonitor;
    const auto& b = from.rcMonitor;
    const bool horizontal = a.right <= b.left || b.right <= a.left;
    const LONG delta = horizontal
        ? (a.right <= b.left ? a.right - rect.right : a.left - rect.left)
        : (a.bottom <= b.top ? a.bottom - rect.bottom : a.top - rect.top);
    auto shifted = [=](LONG by) {
        RECT r = rect;
        OffsetRect(&r, horizontal ? by : 0, horizontal ? 0 : by);
        return r;
    };
    auto candidate = shifted(delta);
    if (MonitorFromRect(&candidate, MONITOR_DEFAULTTONEAREST) != target) return;
    LONG lo = 0, hi = delta;
    while (std::abs(hi-lo) > 1) {
        const LONG mid = lo + (hi-lo) / 2;
        candidate = shifted(mid);
        if (MonitorFromRect(&candidate, MONITOR_DEFAULTTONEAREST) == target) hi = mid;
        else lo = mid;
    }
    rect = shifted(hi);
}

// saya_window 0.6.1 reuses the mouse-down rectangle for every borderless
// move, including the final release. After a DPI change that would undo
// the size Windows just suggested. Intercept only that synchronous move.
struct DragDpi {
    saya::Window& window;
    HWND hwnd;
    POINT grip{}, offset{}, cursor{};
    UINT initial_dpi = 0;
    bool moving = false, crossed = false;

    explicit DragDpi(saya::Window& native)
        : window(native), hwnd(static_cast<HWND>(native.native_window())) {
        if (!SetWindowSubclass(hwnd, watch, 1, reinterpret_cast<DWORD_PTR>(this))) hwnd = nullptr;
    }
    DragDpi(const DragDpi&) = delete;
    DragDpi& operator=(const DragDpi&) = delete;
    ~DragDpi() {
        if (hwnd) RemoveWindowSubclass(hwnd, watch, 1);
    }

    static LRESULT CALLBACK watch(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data) {
        auto& d = *reinterpret_cast<DragDpi*>(data);
        if (msg == WM_NCDESTROY) {
            RemoveWindowSubclass(hwnd, watch, id);
            d.hwnd = nullptr;
        } else if (msg == WM_LBUTTONDOWN) {
            d.crossed = false;
            d.grip = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            d.initial_dpi = GetDpiForWindow(hwnd);
        } else if (msg == WM_CAPTURECHANGED || msg == WM_CANCELMODE) {
            d.initial_dpi = 0;
        } else if ((msg == WM_MOUSEMOVE || msg == WM_LBUTTONUP) && d.initial_dpi &&
                   d.window.is_dragging() && !d.window.is_resizing() &&
                   d.window.status() == saya::WindowViewStatus::Normal) {
            // Use the captured message point, even outside the client area.
            d.cursor = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            d.moving = ClientToScreen(hwnd, &d.cursor) != FALSE;
            const auto result = DefSubclassProc(hwnd, msg, wp, lp);
            d.moving = false;
            return result;
        } else if (msg == WM_WINDOWPOSCHANGING && d.moving && d.crossed && lp) {
            auto& pos = *reinterpret_cast<WINDOWPOS*>(lp);
            if (!(pos.flags & SWP_NOMOVE)) {
                pos.x = d.cursor.x - d.offset.x;
                pos.y = d.cursor.y - d.offset.y;
                pos.flags |= SWP_NOSIZE;
            }
        } else if (msg == WM_DPICHANGED && d.moving && lp) {
            // Allow saya_window to apply the new size. Keep the same logical
            // point of the title bar under the pointer on the crossing frame.
            auto suggested = *reinterpret_cast<const RECT*>(lp);
            const auto x = d.cursor.x - MulDiv(d.grip.x, HIWORD(wp), d.initial_dpi);
            const auto y = d.cursor.y - MulDiv(d.grip.y, HIWORD(wp), d.initial_dpi);
            OffsetRect(&suggested, x - suggested.left, y - suggested.top);
            keep_on_monitor(suggested, MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST));
            d.offset = {d.cursor.x - suggested.left, d.cursor.y - suggested.top};
            d.crossed = true;
            d.moving = false;
            return DefSubclassProc(hwnd, msg, wp, reinterpret_cast<LPARAM>(&suggested));
        }
        return DefSubclassProc(hwnd, msg, wp, lp);
    }
};
}

void install_drag_dpi(saya::jmn::WindowSession& session) {
    auto& native = session.native();
    if (native.native_window() && native.is_enabled_move() &&
        !session.nodes().get<DragDpi>(session.root())) {
        session.nodes().attach<DragDpi>(session.root(), native);
    }
}
} // namespace station
