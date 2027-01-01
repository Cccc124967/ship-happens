#include "home_drag.h"
#include "drag_cursor.h"
#if RELAY_PRODUCTION
#include "image_cache.h"
#include "fs_api.h"
#endif
#include <future>
#include <shellscalingapi.h>
#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shlguid.h>
#include <exdisp.h>
#include <UIAutomation.h>
#include <wrl/client.h>
#include <climits>
#include <cmath>
#include <cwchar>
#include <memory>
#include <utility>

namespace station::home_drag {
namespace {
namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

struct Surface {
    HWND view{};
    bool desktop = false;
    bool operator==(const Surface&) const = default;
};
struct Drop { POINT point{}; Surface surface; };
thread_local Drop pending;
thread_local unsigned generation = 0;
#if RELAY_HOME_DRAG_TEST
HWND test_hit, test_desktop;
POINT test_point;
#endif

bool named(HWND hwnd, const wchar_t* name) {
    wchar_t type[80]{};
    return GetClassNameW(hwnd,type,80) && !wcscmp(type,name);
}

Surface surface(HWND owner, HWND hit, HWND desktop) {
    if (!hit) return {};
    auto root = GetAncestor(hit,GA_ROOT);
    if (!root || root == owner) return {};
    HWND view = hit;
    while (view && view != root && !named(view,L"SHELLDLL_DefView")) view = GetParent(view);
    if (view && view != root && (named(root,L"CabinetWClass") || named(root,L"ExploreWClass")))
        return {view,false};
    DWORD pid = 0, shell = 0;
    GetWindowThreadProcessId(root,&pid);
    GetWindowThreadProcessId(desktop,&shell);
    if (desktop && shell && pid == shell && (root == desktop || named(root,L"WorkerW")) &&
        (hit == root || (view && view != root))) return {view,true};
    return {};
}

bool over_home(HWND owner, HWND hit) {
    // A borderless window may paint through JMN's separate owned presenter.
    // Other popups, even within the same process, are not the file browser.
    return hit && (hit == owner || IsChild(owner, hit) ||
        (GetWindow(hit, GW_OWNER) == owner && GetPropW(hit, L"JMN.Vulkan.PresenterState")));
}

// Resolve the actual visible tab. Multiple Windows 11 tabs share a top-level
// HWND and the first IShellWindows entry need not own the pane under the mouse.
ComPtr<IFolderView2> folder_view(HWND target) {
    ComPtr<IShellWindows> windows;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows,nullptr,CLSCTX_LOCAL_SERVER,IID_PPV_ARGS(&windows)))) return {};
    long count = 0;
    if (FAILED(windows->get_Count(&count))) return {};
    for (long i=0; i<count; ++i) {
        VARIANT index{};
        index.vt = VT_I4;
        index.lVal = i;
        ComPtr<IDispatch> item;
        ComPtr<IServiceProvider> services;
        ComPtr<IShellBrowser> browser;
        ComPtr<IShellView> view;
        ComPtr<IFolderView2> folder;
        HWND hwnd = nullptr;
        if (SUCCEEDED(windows->Item(index,&item)) && item && SUCCEEDED(item.As(&services)) &&
            SUCCEEDED(services->QueryService(SID_STopLevelBrowser,IID_PPV_ARGS(&browser))) &&
            SUCCEEDED(browser->QueryActiveShellView(&view)) && view &&
            SUCCEEDED(view->GetWindow(&hwnd)) && hwnd == target && IsWindowVisible(hwnd) &&
            SUCCEEDED(view.As(&folder))) return folder;
    }
    return {};
}

fs::path shell_path(PWSTR text) {
    std::unique_ptr<wchar_t,decltype(&CoTaskMemFree)> free(text,CoTaskMemFree);
    return text ? fs::path(text) : fs::path{};
}

fs::path desktop_path(REFKNOWNFOLDERID id) {
    PWSTR text = nullptr;
    if (FAILED(SHGetKnownFolderPath(id,KF_FLAG_DONT_VERIFY,nullptr,&text))) return {};
    return shell_path(text);
}

fs::path folder_path(IFolderView2* view) {
    ComPtr<IPersistFolder2> folder;
    PIDLIST_ABSOLUTE pidl = nullptr;
    if (!view || FAILED(view->GetFolder(IID_PPV_ARGS(&folder))) || FAILED(folder->GetCurFolder(&pidl))) return {};
    PWSTR text = nullptr;
    auto result = SHGetNameFromIDList(pidl,SIGDN_FILESYSPATH,&text);
    CoTaskMemFree(pidl);
    return SUCCEEDED(result) ? shell_path(text) : fs::path{};
}

struct Hit {
    bool background = false;
    std::wstring name;
    int index = -1;
};

int index_hint(IUIAutomationElement* element) {
    ComPtr<IUIAutomationElement4> modern;
    int position = 0;
    if (SUCCEEDED(element->QueryInterface(IID_PPV_ARGS(&modern))) &&
        SUCCEEDED(modern->get_CurrentPositionInSet(&position)) && position>0) return position-1;
    // Win11 DirectUI often omits PositionInSet but exposes a numeric
    // AutomationId. Both are hints only: choose() must verify the actual item.
    BSTR id = nullptr;
    if (FAILED(element->get_CurrentAutomationId(&id)) || !id) return -1;
    std::unique_ptr<OLECHAR,decltype(&SysFreeString)> free(id,SysFreeString);
    wchar_t* end = nullptr;
    const auto number = std::wcstol(id,&end,10);
    return id[0]>=L'0' && id[0]<=L'9' && !*end && number<INT_MAX ? int(number) : -1;
}

// Explorer's DirectUI and the desktop's SysListView32 both expose item
// bounds to UI Automation. Preview probes run off the UI thread.
Hit hit_test(POINT pt, HWND view) {
    ComPtr<IUIAutomation> ui;
    ComPtr<IUIAutomationElement> element;
    ComPtr<IUIAutomationTreeWalker> walker;
    if (FAILED(CoCreateInstance(__uuidof(CUIAutomation),nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&ui))) ||
        FAILED(ui->ElementFromPoint(pt,&element)) || FAILED(ui->get_ControlViewWalker(&walker))) return {};
    DWORD pid = 0;
    GetWindowThreadProcessId(view,&pid);
    for (int i=0; element && i<10; ++i) {
        CONTROLTYPEID type = 0;
        int process = 0;
        if (FAILED(element->get_CurrentProcessId(&process)) || DWORD(process)!=pid ||
            FAILED(element->get_CurrentControlType(&type))) return {};
        if (type == UIA_ListControlTypeId || type == UIA_DataGridControlTypeId) return {true};
        if (type == UIA_HeaderControlTypeId || type == UIA_ScrollBarControlTypeId) return {};
        if (type == UIA_ListItemControlTypeId || type == UIA_DataItemControlTypeId) {
            BSTR raw = nullptr;
            if (FAILED(element->get_CurrentName(&raw)) || !raw) return {};
            std::unique_ptr<OLECHAR,decltype(&SysFreeString)> free(raw,SysFreeString);
            return {false,raw,index_hint(element.Get())};
        }
        ComPtr<IUIAutomationElement> next;
        if (FAILED(walker->GetParentElement(element.Get(),&next))) break;
        element = std::move(next);
    }
    return {};
}

bool directory(const fs::path& path) {
    std::error_code error;
    return path.is_absolute() && path.root_name().native().size() == 2 &&
           GetDriveTypeW(path.root_path().c_str()) != DRIVE_REMOTE && fs::is_directory(path,error);
}

// "Reports.txt" may share the visible name of the folder "Reports" when
// extensions hide. A display name alone cannot disambiguate those items.
bool ambiguous_name(const fs::path& candidate) {
    WIN32_FIND_DATAW entry{};
    auto handle = FindFirstFileW((candidate.native()+L".*").c_str(),&entry);
    if (handle==INVALID_HANDLE_VALUE) return GetLastError()!=ERROR_FILE_NOT_FOUND;
    bool conflict = false;
    do {
        if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) { conflict=true; break; }
    } while (FindNextFileW(handle,&entry));
    conflict = conflict || GetLastError()!=ERROR_NO_MORE_FILES;
    FindClose(handle);
    return conflict;
}

fs::path choose(const fs::path& base, const Hit& hit, IFolderView2* view, const fs::path& shared = {}) {
    if (!directory(base)) return {};
    if (hit.background) return base;
    if (hit.name.empty() || hit.name.back()==L'.' || hit.name.back()==L' ' ||
        hit.name.find_first_of(L"/\\:*?\"<>|") != hit.name.npos) return {};
    // Prefer the actual Shell item (the display name may be localized).
    if (view && hit.index >= 0) {
        ComPtr<IShellItem> item;
        PWSTR name = nullptr;
        if (SUCCEEDED(view->GetItem(hit.index,IID_PPV_ARGS(&item))) && item &&
            SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY,&name)) && shell_path(name).native()==hit.name) {
            PWSTR path = nullptr;
            if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH,&path))) return {};
            const auto child = shell_path(path);
            if (child.parent_path()!=base || !directory(child) || ambiguous_name(base / hit.name)) return {};
            return child;
        }
    }
    // Some providers omit PositionInSet. Never treat an unresolved item as
    // pane whitespace: the user may be pointing directly at a subfolder.
    const auto child = base / hit.name;
    const bool personal = directory(child);
    const bool common = !shared.empty() && directory(shared / hit.name);
    if (personal == common || ambiguous_name(child) ||
        (!shared.empty() && (!directory(shared) || ambiguous_name(shared / hit.name)))) return {};
    return personal ? child : shared / hit.name;
}

fs::path resolve(const Drop& drop) {
    const auto& target=drop.surface;
    if (!target.view || surface(nullptr,WindowFromPoint(drop.point),GetShellWindow())!=target) return {};
    struct Apartment {
        HRESULT result=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);
        ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
    } apartment;
    if (FAILED(apartment.result) && apartment.result!=RPC_E_CHANGED_MODE) return {};
    auto view = target.desktop ? ComPtr<IFolderView2>{} : folder_view(target.view);
    const auto base = target.desktop ? desktop_path(FOLDERID_Desktop) : folder_path(view.Get());
    const auto hit = target.desktop && !named(target.view,L"SHELLDLL_DefView")
        ? Hit{true} : hit_test(drop.point,target.view);
    const auto shared = target.desktop && !hit.background ? desktop_path(FOLDERID_PublicDesktop) : fs::path{};
    const auto result = choose(base,hit,view.Get(),shared);
    if (surface(nullptr,WindowFromPoint(drop.point),GetShellWindow()) != target) return {};
    return result;
}

#if !RELAY_HOME_DRAG_TEST
void CALLBACK feedback_tick(HWND,UINT,UINT_PTR,DWORD);
#endif

#if RELAY_PRODUCTION
// A single UI thread owns both copy and drag. Win32 delivers button-up
// before JMN can dispatch it. Never turn a late HTTP response into a drop.
struct ImageAction {
    HWND clipboard_owner{};
    DWORD clipboard_sequence{};
    bool dragging=false, rejected=false;
    ImageNotice notice;
    void cancel_drag(bool early=false) {
        if (!std::exchange(dragging,false)) return;
        image_cache::cancel();
        notice=early ? ImageNotice{"原图尚未就绪，请重新拖动并按住鼠标",true} : ImageNotice{};
    }
};
thread_local ImageAction images;

bool button_down() {
    return (GetAsyncKeyState(GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON)&0x8000)!=0;
}

bool external_window(HWND hit) {
    DWORD process=0;
    const auto root=GetAncestor(hit,GA_ROOT);
    if (!root || !GetWindowThreadProcessId(root,&process) || process==GetCurrentProcessId()) return false;
    // Keep the whole Explorer frame, including its toolbar, on the existing
    // Shell path. Crossing the title bar must not turn a download into OLE.
    return !named(root,L"CabinetWClass") && !named(root,L"ExploreWClass") &&
           !named(root,L"Shell_TrayWnd") && !named(root,L"Shell_SecondaryTrayWnd") &&
           !named(root,L"WorkerW") && root!=GetShellWindow();
}
#endif

// Native cursors keep the file attached to the exact pointer hotspot even
// outside the application, without creating a window that intercepts drops.
struct Feedback {
#if RELAY_PRODUCTION
    // Win32 may deliver an entire Down/Esc/Up batch before the framework
    // processes Down. Observe Escape in the same order as the pointer events.
    saya::WindowEventSubscription keys;
    void key(const saya::WindowKeyPressedEvent& event) {
        if (event.key==saya::Key::Escape) {
            ++generation;
            stop();
        }
    }
#endif
    HWND owner{};
    HCURSOR cursor{};
    FileKind kind=FileKind::Other;
    int count=1;
    bool directory=false;
    Drop current{};
    UINT dpi=96;
    unsigned revision=0;
    bool allowed=false;
    bool dirty=false;
    ULONGLONG next=0;
    struct Answer {
        unsigned revision;
        bool allowed;
    };
    // Never replace an in-flight future or wait for the Shell in a mouse
    // callback. A release resolves its actual destination independently.
    std::future<Answer> probe;

    UINT_PTR timer() const { return reinterpret_cast<UINT_PTR>(this); }
    void apply() const {
#if !RELAY_HOME_DRAG_TEST
        if (cursor && GetCursor()!=cursor) SetCursor(cursor);
#endif
    }
    void show(bool valid) {
        allowed=valid;
        cursor=valid ? file_cursor(kind,dpi,count,directory) : nullptr;
        if (!cursor) cursor=LoadCursor(nullptr,valid ? IDC_HAND : IDC_NO);
        apply();
    }
    void stop() {
#if RELAY_PRODUCTION
        images.cancel_drag();
        images.rejected=false;
#endif
        if (!owner) return;
#if !RELAY_HOME_DRAG_TEST
        KillTimer(owner,timer());
        if (GetCursor()==cursor) SetCursor(LoadCursor(nullptr,IDC_ARROW));
#endif
        owner=nullptr;
        cursor=nullptr;
        current={};
        ++revision;
        allowed=dirty=false;
    }
    void accept(Answer result) {
        if (owner && current.surface.view && result.revision==revision) show(result.allowed);
    }
    void refresh() {
#if !RELAY_HOME_DRAG_TEST
        if (probe.valid() && probe.wait_for(std::chrono::seconds(0))==std::future_status::ready)
            accept(probe.get());
        const auto now=GetTickCount64();
        if (current.surface.view && dirty && !probe.valid() && now>=next) {
            next=now+45;
            dirty=false;
            try {
                probe=std::async(std::launch::async,[drop=current,rev=revision] {
                    try { return Answer{rev,!resolve(drop).empty()}; }
                    catch (...) { return Answer{rev,false}; }
                });
            } catch (...) { show(false); }
        }
#endif
        apply();
    }
    void move(HWND hwnd,Drop drop,FileKind file,int selection_count,bool has_directory,bool tag_allowed) {
        if (!owner) {
            owner=hwnd;
            kind=file;
            count=selection_count;
            directory=has_directory;
            show(false);
#if !RELAY_HOME_DRAG_TEST
            SetTimer(hwnd,timer(),16,feedback_tick);
#endif
        }
        if (current.surface!=drop.surface) {
            ++revision;
            next=0;
            show(false);
        }
        if (!drop.surface.view) {
            // A label changes metadata in place. Keep the green download
            // badge exclusive to a confirmed Explorer/Desktop destination.
            cursor=LoadCursor(nullptr,tag_allowed ? IDC_HAND : IDC_NO);
#if RELAY_PRODUCTION
            if (images.dragging) cursor=LoadCursor(nullptr,IDC_APPSTARTING);
#endif
        } else {
            const auto monitor=MonitorFromPoint(drop.point,MONITOR_DEFAULTTONEAREST);
            if (!current.surface.view || monitor!=MonitorFromPoint(current.point,MONITOR_DEFAULTTONEAREST)) {
                UINT dx=0,dy=0;
                dpi=SUCCEEDED(GetDpiForMonitor(monitor,MDT_EFFECTIVE_DPI,&dx,&dy)) ? dx : GetDpiForWindow(hwnd);
                if (allowed) show(true);
            }
        }
        current=drop;
        dirty=true;
        refresh();
    }
};
thread_local Feedback feedback;

#if !RELAY_HOME_DRAG_TEST
void CALLBACK feedback_tick(HWND hwnd,UINT,UINT_PTR id,DWORD) {
    if (feedback.owner!=hwnd || feedback.timer()!=id) return;
    if (GetCapture()!=hwnd) feedback.stop();
    else {
        feedback.refresh();
#if RELAY_PRODUCTION
        if (!images.dragging) return;
        POINT pt{};
        if (!button_down() || (GetAsyncKeyState(VK_ESCAPE)&0x8000) ||
            !GetCursorPos(&pt) || !external_window(WindowFromPoint(pt))) {
            images.cancel_drag();
            return;
        }
        std::string error;
        auto ready=image_cache::poll(error);
        if (!ready && error.empty()) return;
        images.dragging=false;
        if (!ready) {
            images.rejected=true;
            images.notice={std::move(error),true};
            feedback.show(false);
            return;
        }
        // Hand off outside the JMN pointer callback. OLE pumps messages
        // and owns capture until the recipient accepts or the user cancels.
        ++generation;
        feedback.stop();
        images.notice={};
        ReleaseCapture();
        if (button_down() && image_exchange::drag(ready)==image_exchange::Outcome::failed)
            images.notice={"拖出图片失败，请尝试右键复制图片",true};
#endif
    }
}
#endif

LRESULT CALLBACK watch(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
    if (feedback.owner==hwnd && msg==WM_SETCURSOR) {
        feedback.apply();
        return TRUE;
    }
    const bool cancel=(msg==WM_KEYDOWN && wp==VK_ESCAPE) || msg==WM_CANCELMODE ||
        msg==WM_KILLFOCUS || msg==WM_MOUSEWHEEL || msg==WM_MOUSEHWHEEL ||
        msg==WM_DPICHANGED || msg==WM_NCDESTROY;
    if (cancel) ++generation;
    // Normal button-up releases Win32 capture before JMN delivers Up. Clear
    // the image now, but leave the pending input sequence intact for Up.
#if RELAY_PRODUCTION
    if (feedback.owner==hwnd && msg==WM_LBUTTONUP) images.cancel_drag(true);
#endif
    if (feedback.owner==hwnd && (cancel || msg==WM_CAPTURECHANGED || msg==WM_LBUTTONUP))
        feedback.stop();
    if (msg==WM_NCDESTROY) RemoveWindowSubclass(hwnd,watch,id);
    return DefSubclassProc(hwnd,msg,wp,lp);
}
} // namespace

#if RELAY_PRODUCTION
void bind_escape(saya::Window& window) {
    if (!feedback.keys.is_valid()) feedback.keys=window.subscribe(&feedback,&Feedback::key);
}

void reset_images() {
    images={};
    image_cache::reset();
}

void copy_image(const jmn::dsl_runtime::WindowRef& ref,const fs_api::FileEntry& source) {
    auto* window=native_window(ref);
    if (!window || !window->native_window() || images.dragging) return;
    images.clipboard_owner=static_cast<HWND>(window->native_window());
    images.clipboard_sequence=GetClipboardSequenceNumber();
    images.notice={"正在准备原图…"};
    image_cache::request(source);
}

ImageNotice image_notice() {
    if (images.clipboard_owner) {
        std::string error;
        auto ready=image_cache::poll(error);
        if (ready || !error.empty()) {
            auto owner=std::exchange(images.clipboard_owner,nullptr);
            if (!ready) images.notice={std::move(error),true};
            else if (!image_exchange::can_copy(ready))
                images.notice={"图片过大或系统缺少解码器，可直接拖出原文件",true};
            else if (!IsWindow(owner) || GetClipboardSequenceNumber()!=images.clipboard_sequence)
                images.notice={"剪贴板已变更，请重新复制图片",true};
            else if (image_exchange::copy(owner,ready)) {
                image_cache::copied();
                images.notice={"图片已复制，可按 Ctrl + V 粘贴"};
            } else images.notice={"无法写入剪贴板，请重试",true};
        }
    }
    return std::exchange(images.notice,{});
}
#endif

bool Gesture::step(void* owner, float scale, Phase phase, float x, float y, FileKind kind, int count, bool directory,
                   const fs_api::FileEntry* source) {
    const auto hwnd = static_cast<HWND>(owner);
    if (phase == Phase::press) {
        feedback.stop();
        pending = {};
        tag_drop::pending.reset();
        pressed = SetWindowSubclass(hwnd,watch,1,0) != FALSE;
        moved = over_tags = false;
        sequence = ++generation;
        start_x = x;
        start_y = y;
        return false;
    }
    if (!pressed) return false;
    tag_drop::pending.reset();
    auto leave_tags = [&] {
        if (!std::exchange(over_tags, false)) return false;
        tag_drop::pending.emplace();
        return true;
    };
    if (phase == Phase::cancel || sequence != generation) {
        pressed = phase == Phase::move; // suppress a later release over the original card
        moved = true;
        released = GetMessageTime();
        feedback.stop();
        return leave_tags();
    }
    const auto dpi = GetDpiForWindow(hwnd);
    if (std::abs(x-start_x)*scale >= GetSystemMetricsForDpi(SM_CXDRAG,dpi) ||
        std::abs(y-start_y)*scale >= GetSystemMetricsForDpi(SM_CYDRAG,dpi)) moved = true;
    if (phase == Phase::release) {
        feedback.stop();
        pressed = false;
        released = GetMessageTime();
    }
    if (!moved) return false;
    // JMN provides client DIPs, including negative coordinates outside the
    // window. Use the actual release, not a later cursor sample.
    POINT pt{std::lround(x*scale),std::lround(y*scale)};
    if (!ClientToScreen(hwnd,&pt)) return leave_tags();
#if RELAY_HOME_DRAG_TEST
    test_point = pt;
    const auto hit = test_hit;
    const auto desktop = test_desktop;
#else
    const auto hit = WindowFromPoint(pt);
    const auto desktop = GetShellWindow();
#endif
    const auto target = surface(hwnd,hit,desktop);
    tag_drop::Target tag;
    RECT rect{};
    // Tags only accept files. A rejected folder release inside the app
    // must not dispatch a download or open a directory picker.
    if (!directory && !target.view && tag_drop::sidebar.owner == hwnd && scale > 0 &&
        over_home(hwnd,hit) && GetClientRect(hwnd,&rect)) {
        tag = tag_drop::sidebar.at(hwnd,x,y,rect.right/scale,rect.bottom/scale);
    }
    if (phase == Phase::move) {
#if RELAY_PRODUCTION
        if (source && count==1 && !directory && !target.view && external_window(hit) &&
            !images.rejected && button_down()) {
            if (!images.dragging) {
                images.clipboard_owner=nullptr;
                images.dragging=true;
                images.notice={"正在准备原图，请按住鼠标…"};
                image_cache::request(*source);
            }
        } else images.cancel_drag();
#endif
        feedback.move(hwnd,{pt,target},kind,count,directory,tag.id != -1);
    }
    if (tag.sidebar()) {
        tag.released = phase == Phase::release;
        over_tags = !tag.released;
        tag_drop::pending = tag;
        return true;
    }
    if (phase == Phase::move || !target.view) return leave_tags();
    over_tags = false;
    pending = {pt,target};
    return true;
}

bool Gesture::click_allowed() const {
    // JMN dispatches activation immediately after the matching pointer-up.
    return !moved || released != GetMessageTime();
}

std::filesystem::path destination() {
    return resolve(std::exchange(pending,{}));
}

#if RELAY_HOME_DRAG_TEST
std::filesystem::path test_choose(const std::filesystem::path& base, const std::filesystem::path& shared,
                                  bool background, const std::wstring& name) {
    return choose(base,Hit{background,name},nullptr,shared);
}
void test_target(HWND hit, HWND desktop) {
    test_hit = hit;
    test_desktop = desktop;
}
POINT test_release() { return test_point; }
HWND test_view() { return pending.surface.view; }
HCURSOR test_cursor() { return feedback.cursor; }
UINT test_dpi() { return feedback.dpi; }
unsigned test_revision() { return feedback.revision; }
void test_answer(unsigned revision,bool valid) { feedback.accept({revision,valid}); }
#endif
} // namespace station::home_drag
