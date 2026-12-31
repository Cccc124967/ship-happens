#include "desktop_tray.h"
#include "window_chrome.h"
#include <kit/saya_window/saya_window.h>
#include <lunasvg.h>
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <shellapi.h>

#include <cstring>
#include <deque>
#include <utility>

namespace station {
namespace {
constexpr UINT callback_message = WM_APP + 0x52a;
const UINT taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");

// A small, static version of RelayParcel. Keep the diagonal arrow legible
// even at 16 px and let Explorer resample the same artwork at higher DPI.
HICON parcel_icon() {
    constexpr int size = 48;
    const auto svg = lunasvg::Document::loadFromData(R"svg(
        <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24">
          <rect x="7" y="2" width="15" height="18" rx="2.5" fill="#444fe7" transform="rotate(13 14 11)"/>
          <rect x="5" y="3" width="15" height="18" rx="2.5" fill="#9ea8ff"/>
          <g transform="rotate(-11 10 13)">
            <rect x="2" y="4" width="16" height="18" rx="2.5" fill="#c3fb8c"/>
            <path d="M6 17L14 9M7 9H14V16" fill="none" stroke="#0e1328" stroke-width="2.3"
                  stroke-linecap="round" stroke-linejoin="round"/>
          </g>
        </svg>)svg");
    if (!svg) return nullptr;
    const auto image = svg->renderToBitmap(size, size);
    if (image.isNull()) return nullptr;
    BITMAPINFO bmi{};
    bmi.bmiHeader = {sizeof(BITMAPINFOHEADER), size, -size, 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP color = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!color) return nullptr;
    // LunaSVG and a top-down Windows DIB both store premultiplied BGRA.
    for (int y = 0; y < size; ++y)
        std::memcpy(static_cast<BYTE*>(bits) + y*size*4, image.data() + y*image.stride(), size*4);
    const BYTE empty_mask[size*size/8]{};
    HBITMAP mask = CreateBitmap(size, size, 1, 1, empty_mask);
    ICONINFO info{TRUE, 0, 0, mask, color};
    HICON icon = mask ? CreateIconIndirect(&info) : nullptr;
    if (mask) DeleteObject(mask);
    DeleteObject(color);
    return icon;
}

template<size_t N>
void copy_text(wchar_t (&out)[N], const std::string& text) {
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (!length) return;
    std::wstring wide(length, 0);
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wide.data(), length);
    if (length > N) {
        size_t n = N - 2;
        if (IS_HIGH_SURROGATE(wide[n-1])) --n;
        wide.resize(n);
        wide += L'…';
    }
    wcscpy_s(out, wide.c_str());
}

struct Notice { std::string title, message; };
struct Tray {
    NOTIFYICONDATAW icon{};
    bool installed = false, version4 = false, menu = false, exiting = false;
    std::function<bool()> poll;
    std::deque<Notice> pending;
    size_t overflow = 0;
    bool remind = false, showing = false, reminder_visible = false;
};
thread_local Tray tray;
const UINT_PTR poll_id = reinterpret_cast<UINT_PTR>(&poll_id);
const UINT_PTR notice_id = reinterpret_cast<UINT_PTR>(&notice_id);

bool ensure_icon() {
    auto& icon = tray.icon;
    if (!icon.hWnd) return false;
    if (!icon.hIcon) icon.hIcon = parcel_icon();
    if (!icon.hIcon) return false;
    if (tray.installed && Shell_NotifyIconW(NIM_MODIFY, &icon)) return true;
    tray.installed = Shell_NotifyIconW(NIM_ADD, &icon) != FALSE;
    if (!tray.installed) return false;
    icon.uVersion = NOTIFYICON_VERSION_4;
    tray.version4 = Shell_NotifyIconW(NIM_SETVERSION, &icon) != FALSE;
    return true;
}

void remove_icon() {
    if (std::exchange(tray.installed, false)) Shell_NotifyIconW(NIM_DELETE, &tray.icon);
}

void show_home() {
    const HWND owner = tray.icon.hWnd;
    if (!owner) return;
    // SW_SHOW preserves maximization, restore bounds and the current monitor.
    if (IsIconic(owner)) ShowWindow(owner, SW_RESTORE);
    else if (!IsWindowVisible(owner)) ShowWindow(owner, SW_SHOW);
    const auto popup = GetLastActivePopup(owner);
    SetForegroundWindow(IsWindowEnabled(owner) || !popup ? owner : popup);
}

void show_next() {
    auto& icon = tray.icon;
    if (!icon.hWnd || tray.showing) return;
    KillTimer(icon.hWnd, notice_id);
    if (!tray.remind && tray.pending.empty() && !tray.overflow) {
        if (IsWindowVisible(icon.hWnd)) remove_icon();
        return;
    }
    if (!ensure_icon()) {
        // Explorer might have vanished while Relay was hidden.
        if (!IsWindowVisible(icon.hWnd)) show_home();
        clear_tray_notifications();
        return;
    }
    auto info = icon;
    info.uFlags = NIF_INFO;
    info.dwInfoFlags = NIIF_USER | NIIF_LARGE_ICON | NIIF_NOSOUND | NIIF_RESPECT_QUIET_TIME;
    info.hBalloonIcon = icon.hIcon;
    tray.reminder_visible = std::exchange(tray.remind, false);
    if (tray.reminder_visible) {
        wcscpy_s(info.szInfoTitle, L"什么寄吧 · 已最小化到托盘");
        wcscpy_s(info.szInfo, L"传输会在后台继续。点击托盘图标可返回主窗口。");
    } else if (!tray.pending.empty()) {
        auto& notice = tray.pending.front();
        copy_text(info.szInfoTitle, notice.title);
        copy_text(info.szInfo, notice.message);
        tray.pending.pop_front();
    } else {
        wcscpy_s(info.szInfoTitle, L"什么寄吧 · 传输完成");
        copy_text(info.szInfo, "另有 " + std::to_string(std::exchange(tray.overflow, 0)) + " 个文件传输完成");
    }
    // Windows can suppress a balloon without a terminal callback. Do not let
    // an unavailable notification center block subsequent completions forever.
    tray.showing = Shell_NotifyIconW(NIM_MODIFY, &info) != FALSE;
    SetTimer(icon.hWnd, notice_id, tray.showing ? 20000 : 300, nullptr);
}

void dismiss() {
    if (tray.showing) {
        tray.showing = false;
        auto info = tray.icon;
        info.uFlags = NIF_INFO; // empty text withdraws the displayed balloon
        Shell_NotifyIconW(NIM_MODIFY, &info);
    }
    tray.reminder_visible = false;
}

void popup_menu(POINT position) {
    if (tray.menu || tray.exiting) return;
    const HWND owner = tray.icon.hWnd;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    tray.menu = true;
    AppendMenuW(menu, MF_STRING, 1, L"显示主窗口");
    SetMenuDefaultItem(menu, 1, FALSE);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, IsWindowEnabled(owner) ? MF_STRING : MF_GRAYED, 2, L"退出什么寄吧");
    SetForegroundWindow(owner);
    const auto command = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                           position.x, position.y, owner, nullptr);
    DestroyMenu(menu);
    if (tray.icon.hWnd != owner) return; // nested native event loop
    tray.menu = false;
    PostMessageW(owner, WM_NULL, 0, 0);
    if (command == 1 || command == 2) show_home();
    else if (tray.installed) Shell_NotifyIconW(NIM_SETFOCUS, &tray.icon);
    // Keep Relay's unsaved-document confirmation and shutdown path.
    if (command == 2) tray.exiting = PostMessageW(owner, WM_CLOSE, 0, 0) != FALSE;
}

bool background(HWND owner) { return !IsWindowVisible(owner) || IsIconic(owner); }

bool update_poll(bool active) {
    if (active && tray.poll) return SetTimer(tray.icon.hWnd, poll_id, 125, nullptr) != 0;
    KillTimer(tray.icon.hWnd, poll_id);
    return true;
}

LRESULT CALLBACK watch(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    try {
        if (msg == callback_message) {
            const auto event = LOWORD(lp);
            if (event == NIN_BALLOONUSERCLICK || event == NIN_BALLOONHIDE || event == NIN_BALLOONTIMEOUT) {
                if (tray.showing) {
                    tray.showing = tray.reminder_visible = false;
                    SetTimer(hwnd, notice_id, 250, nullptr);
                }
                if (event == NIN_BALLOONUSERCLICK) show_home();
            } else if (tray.version4 ? event == NIN_SELECT || event == NIN_KEYSELECT : event == WM_LBUTTONUP) {
                show_home();
            } else if (event == (tray.version4 ? WM_CONTEXTMENU : WM_RBUTTONUP)) {
                POINT point{GET_X_LPARAM(wp), GET_Y_LPARAM(wp)};
                if (!tray.version4 || (point.x == -1 && point.y == -1)) GetCursorPos(&point);
                popup_menu(point);
            }
            return 0;
        }
        if (msg == WM_TIMER && wp == notice_id) {
            tray.showing = tray.reminder_visible = false;
            show_next();
            return 0;
        }
        if (msg == WM_TIMER && wp == poll_id) {
            KillTimer(hwnd, poll_id);
            if (background(hwnd) && tray.poll) {
                auto poll = std::exchange(tray.poll, {});
                if (poll() && tray.icon.hWnd == hwnd && !tray.poll) {
                    tray.poll = std::move(poll);
                    update_poll(background(hwnd));
                }
            }
            return 0;
        }
        if (msg == WM_NCDESTROY) tray_shutdown();
        else if (msg == WM_SHOWWINDOW) {
            update_poll(!wp || IsIconic(hwnd));
            if (wp) {
                tray.remind = false;
                if (tray.reminder_visible) dismiss();
                if (!tray.showing) SetTimer(hwnd, notice_id, 250, nullptr);
            }
        } else if (msg == WM_SIZE) update_poll(wp == SIZE_MINIMIZED || !IsWindowVisible(hwnd));
        else if (taskbar_created && msg == taskbar_created && tray.installed) {
            if (!ensure_icon() && !IsWindowVisible(hwnd)) show_home();
        }
    } catch (...) {
        // No exception may cross a native window procedure.
        if (!IsWindowVisible(hwnd)) show_home();
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

saya::Window* bind_main(const jmn::dsl_runtime::WindowRef& ref) {
    auto* window = native_window(ref);
    auto hwnd = window ? static_cast<HWND>(window->native_window()) : nullptr;
    if (!hwnd) return nullptr;
    if (tray.icon.hWnd == hwnd) return window;
    if (tray.icon.hWnd || !SetWindowSubclass(hwnd, watch, 1, 0)) return nullptr;
    auto& icon = tray.icon;
    icon.cbSize = sizeof(icon);
    icon.hWnd = hwnd;
    icon.uID = 1;
    icon.uFlags = NIF_MESSAGE | NIF_TIP | NIF_ICON | NIF_SHOWTIP;
    icon.uCallbackMessage = callback_message;
    wcscpy_s(icon.szTip, L"什么寄吧 · 文件中转站");
    return window;
}
} // namespace

bool hide_to_tray(const jmn::dsl_runtime::WindowRef& ref, bool notify) {
    auto* window = bind_main(ref);
    if (!window || !taskbar_created || !ensure_icon()) return false;
    // Arm before hiding even if this display transition skips WM_SHOWWINDOW.
    if (!update_poll(true) || !window->hide_window()) {
        update_poll(background(tray.icon.hWnd));
        show_next();
        return false;
    }
    if (notify) {
        tray.remind = true;
        show_next();
    }
    return !IsWindowVisible(tray.icon.hWnd);
}

void restore_from_tray() {
    if (tray.icon.hWnd && !IsWindowVisible(tray.icon.hWnd)) ShowWindow(tray.icon.hWnd, SW_SHOWNA);
}

void set_tray_poll(const jmn::dsl_runtime::WindowRef& ref, std::function<bool()> poll) {
    if (!bind_main(ref)) return;
    tray.poll = std::move(poll);
    update_poll(background(tray.icon.hWnd));
}

void tray_notify(std::string title, std::string message) {
    if (!tray.icon.hWnd || message.empty()) return;
    // Bound the backlog for large drops while keeping every completion counted.
    if (tray.pending.size() < 10) tray.pending.push_back({std::move(title), std::move(message)});
    else ++tray.overflow;
    show_next();
}

void clear_tray_notifications() {
    if (!tray.icon.hWnd) return;
    tray.remind = false;
    tray.pending.clear();
    tray.overflow = 0;
    KillTimer(tray.icon.hWnd, notice_id);
    dismiss();
    if (IsWindowVisible(tray.icon.hWnd)) remove_icon();
}

bool take_tray_exit() { return std::exchange(tray.exiting, false); }

void tray_shutdown() {
    const HWND hwnd = tray.icon.hWnd;
    if (!hwnd) return;
    RemoveWindowSubclass(hwnd, watch, 1);
    KillTimer(hwnd, poll_id);
    KillTimer(hwnd, notice_id);
    remove_icon();
    if (tray.icon.hIcon) DestroyIcon(tray.icon.hIcon);
    tray = {};
}
} // namespace station
