#include "window_pin.h"
#include <include/ui_application.h>
#include <windows.h>
#include <commctrl.h>

namespace station {
namespace {
// JMN 0.6.1 can present a borderless window via a separate, transparent
// owned popup. saya_window changes the owner's Z order with SWP_NOOWNERZORDER,
// so even a topmost owner can leave all its visible pixels behind another app.
HWND presenter_for(HWND owner) {
    struct Search { HWND owner, output; } search{owner, nullptr};
    EnumThreadWindows(GetCurrentThreadId(), [](HWND candidate, LPARAM data) -> BOOL {
        auto& result = *reinterpret_cast<Search*>(data);
        if (GetWindow(candidate, GW_OWNER) != result.owner ||
            !GetPropW(candidate, L"JMN.Vulkan.PresenterState")) return TRUE;
        result.output = candidate;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&search));
    return search.output;
}

bool topmost(HWND window) {
    return (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
}

void sync_presenter(HWND owner) {
    // The presenter is replaced when crossing monitors. Never cache its HWND.
    const HWND output = presenter_for(owner);
    if (!output) return;
    const UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
    const bool pinned = topmost(owner);
    if (topmost(output) != pinned)
        SetWindowPos(output, pinned ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, flags);

    // Keep the pair together without covering a detached player above it.
    const HWND previous = GetWindow(owner, GW_HWNDPREV);
    if (previous == output) return;
    const HWND after = previous && topmost(previous) == pinned ? previous : HWND_TOP;
    SetWindowPos(output, after, 0, 0, 0, 0, flags);
}

LRESULT CALLBACK follow_owner(HWND hwnd, UINT message, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
    if (message == WM_NCDESTROY) RemoveWindowSubclass(hwnd, follow_owner, id);
    const bool reordered = message == WM_WINDOWPOSCHANGED && lp &&
        !(reinterpret_cast<const WINDOWPOS*>(lp)->flags & SWP_NOZORDER);
    const auto result = DefSubclassProc(hwnd, message, wp, lp);
    if (reordered && IsWindow(hwnd)) sync_presenter(hwnd);
    return result;
}
}

void install_window_pin(saya::jmn::WindowSession& session) {
    const auto owner = static_cast<HWND>(session.native().native_window());
    DWORD_PTR data{};
    if (owner && !GetWindowSubclass(owner, follow_owner, 1, &data) &&
        SetWindowSubclass(owner, follow_owner, 1, 0)) sync_presenter(owner);
}
}
