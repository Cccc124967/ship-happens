#include "home_drop.h"
#if RELAY_PRODUCTION
#include "image_exchange.h"
#endif
#include "organizer_scan.h"

#include <windows.h>
#include <commctrl.h>
#include <ole2.h>
#include <shellapi.h>
#include <wrl/implements.h>
#include <utility>

namespace station::home_drop {
namespace {
namespace fs = std::filesystem;
namespace wrl = Microsoft::WRL;

// Check only local path syntax while hovering. On release re-read the actual
// selection and classify its roots. Descendants belong to the scan worker.
bool local_selection(IDataObject* data, Event* drop = nullptr) {
    FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM medium{};
    if (!data || FAILED(data->GetData(&format, &medium))) return {};
    const std::unique_ptr<STGMEDIUM, decltype(&ReleaseStgMedium)> release(&medium, ReleaseStgMedium);
    if (medium.tymed != TYMED_HGLOBAL || !medium.hGlobal) return {};
    auto files = reinterpret_cast<HDROP>(medium.hGlobal);
    const UINT count = DragQueryFileW(files, 0xffffffff, nullptr, 0);
    for (UINT i = 0; i < count; ++i) {
        const UINT size = DragQueryFileW(files, i, nullptr, 0);
        if (!size || size >= 32768) return {};
        std::wstring name(size + 1, L'\0');
        if (DragQueryFileW(files, i, name.data(), size + 1) != size) return {};
        name.resize(size);
        fs::path path(std::move(name));
        if (!path.is_absolute() || !path.has_filename() || path.root_name().native().size() != 2 ||
            path.native().find(L':', 2) != std::wstring::npos ||
            GetDriveTypeW(path.root_path().c_str()) == DRIVE_REMOTE) return false;
        if (drop) {
            switch (organizer::inspect_source(path)) {
            case organizer::SourceKind::invalid: return false;
            case organizer::SourceKind::link: drop->has_links = true; break;
            case organizer::SourceKind::directory: drop->has_folders = true; break;
            case organizer::SourceKind::file: break;
            }
            drop->paths.push_back(std::move(path));
        }
    }
    return count != 0;
}

class Target final : public wrl::RuntimeClass<wrl::RuntimeClassFlags<wrl::ClassicCom>, IDropTarget> {
    HWND owner;
    std::function<void(Event)> deliver;
    bool hovering = false;
    tag_drop::Target tag;

    bool available() const {
#if RELAY_PRODUCTION
        if (image_exchange::is_own_drag()) return false;
#endif
        // Explorer usually keeps keyboard focus for the entire drag. OLE
        // already hit-tests the visible target underneath the pointer.
        return owner && IsWindowVisible(owner) && !IsIconic(owner) && IsWindowEnabled(owner);
    }
    std::optional<tag_drop::Target> locate(POINTL screen) const {
        if (tag_drop::sidebar.owner != owner) return tag_drop::Target{};
        POINT client{screen.x, screen.y};
        RECT rect{};
        const auto dpi = GetDpiForWindow(owner);
        if (!dpi || !ScreenToClient(owner, &client) || !GetClientRect(owner, &rect)) return {};
        const float unit = 96.f / dpi;
        return tag_drop::sidebar.at(owner, client.x*unit, client.y*unit, rect.right*unit, rect.bottom*unit);
    }
    void notify(Event event) {
        if (hovering == event.hovering && tag == event.tag && event.paths.empty()) return;
        hovering = event.hovering;
        tag = hovering ? event.tag : tag_drop::Target{};
        deliver(std::move(event));
    }
    DWORD hover(POINTL screen) {
        // Keep tracking a valid file selection over a forbidden tag so the
        // user can continue directly to another row or the main upload area.
        try {
            if (const auto where = locate(screen)) {
                notify({true, {}, *where});
                if (hovering && available() && tag.accepts_files()) return DROPEFFECT_COPY;
                return DROPEFFECT_NONE;
            }
        } catch (...) {}
        DragLeave();
        return DROPEFFECT_NONE;
    }
public:
    Target(HWND window, std::function<void(Event)> callback)
        : owner(window), deliver(std::move(callback)) {}

    void disconnect() { owner = nullptr; hovering = false; tag = {}; }

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* data, DWORD, POINTL screen, DWORD* effect) override {
        // Both GetData and the UI callback can pump messages and retire us.
        wrl::ComPtr<Target> alive(this);
        if (!effect) return E_POINTER;
        bool accepted = false;
        try { accepted = available() && (*effect & DROPEFFECT_COPY) && local_selection(data); }
        catch (...) {}
        if (accepted && available()) *effect = hover(screen);
        else { *effect = DROPEFFECT_NONE; DragLeave(); }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL screen, DWORD* effect) override {
        wrl::ComPtr<Target> alive(this);
        if (!effect) return E_POINTER;
        if (hovering && available() && (*effect & DROPEFFECT_COPY)) {
            *effect = hover(screen);
            return S_OK;
        }
        *effect = DROPEFFECT_NONE;
        return DragLeave();
    }
    HRESULT STDMETHODCALLTYPE DragLeave() override {
        wrl::ComPtr<Target> alive(this);
        try { notify({}); } catch (...) {}
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* data, DWORD, POINTL screen, DWORD* effect) override {
        wrl::ComPtr<Target> alive(this);
        if (!effect) return E_POINTER;
        const bool allowed = (*effect & DROPEFFECT_COPY) != 0;
        *effect = DROPEFFECT_NONE;
        if (allowed && hovering && available()) try {
            Event event;
            if (local_selection(data, &event) && hovering && available()) {
                // Recheck after GetData, including any scroll while the mouse
                // was stationary. Refuse invalid rows instead of dropping to root.
                auto where = locate(screen);
                if (!where || !where->accepts_files()) return DragLeave();
                where->released = where->sidebar();
                event.tag = *where;
                notify(std::move(event));
                *effect = DROPEFFECT_COPY;
                return S_OK;
            }
        } catch (...) {}
        return DragLeave();
    }
};
} // namespace

struct Input {
    HWND window = nullptr;
    std::function<void(Event)> deliver;
    wrl::ComPtr<Target> target;
    tag_drop::Hit hit = nullptr;
    bool ole = false;

    void attach() {
        if (!window || target || !ole) return;
        auto candidate = wrl::Make<Target>(window, deliver);
        if (candidate && SUCCEEDED(RegisterDragDrop(window, candidate.Get()))) {
            target = std::move(candidate);
            if (hit) tag_drop::sidebar = {window, hit};
        }
    }
    void revoke() {
        if (!target) return;
        if (tag_drop::sidebar.owner == window) tag_drop::sidebar = {};
        target->disconnect();
        RevokeDragDrop(window);
        target.Reset();
    }
    void detach() {
        if (!window) return;
        RemoveWindowSubclass(window, watch, 1);
        revoke();
        window = nullptr;
    }
    ~Input() {
        detach();
        if (ole) OleUninitialize();
    }
    static LRESULT CALLBACK watch(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) {
        auto* input = reinterpret_cast<Input*>(data);
        if (msg == WM_DESTROY) input->detach();
        else if (input->target && (msg == WM_CANCELMODE || (msg == WM_ENABLE && !wp) ||
                 (msg == WM_SHOWWINDOW && !wp) || (msg == WM_SIZE && wp == SIZE_MINIMIZED)))
            input->target->DragLeave();
        return DefSubclassProc(hwnd, msg, wp, lp);
    }
    static Input* find(HWND hwnd) {
        DWORD_PTR data{};
        return GetWindowSubclass(hwnd, watch, 1, &data) ? reinterpret_cast<Input*>(data) : nullptr;
    }
};

Link listen(void* owner, std::function<void(Event)> deliver, tag_drop::Hit hit) {
    auto hwnd = static_cast<HWND>(owner);
    if (!hwnd || !deliver || GetWindowThreadProcessId(hwnd, nullptr) != GetCurrentThreadId()) return {};
    auto input = std::make_shared<Input>();
    input->ole = SUCCEEDED(OleInitialize(nullptr));
    if (!input->ole) return {};
    if (auto* previous = Input::find(hwnd)) previous->detach();
    if (!SetWindowSubclass(hwnd, Input::watch, 1, reinterpret_cast<DWORD_PTR>(input.get()))) return {};
    input->window = hwnd;
    input->hit = hit;
    input->deliver = std::move(deliver);
    input->attach();
    return input;
}

void suspend_for_player(void* owner, bool suspended) {
    // Only the listener attached to this HWND is affected. A detached video
    // window can keep its own subtitle target alongside the main window.
    if (auto* input = Input::find(static_cast<HWND>(owner))) {
        if (suspended) {
            auto target = input->target;
            if (target) target->DragLeave();
            if (auto* current = Input::find(static_cast<HWND>(owner))) current->revoke();
        } else input->attach();
    }
}

#if defined(RELAY_HOME_DROP_TEST)
IDropTarget* test_target(const Link& input) { return input->target.Get(); }
#endif
} // namespace station::home_drop
