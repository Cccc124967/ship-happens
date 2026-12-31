#include "subtitle_input.h"
#include "../lyric_lab/lyric_input.h"
#if defined(RELAY_PRODUCTION)
#include "home_drop.h"
#endif

#include <windows.h>
#include <commctrl.h>
#include <ole2.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <wrl/implements.h>
#include <atomic>
#include <cwchar>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace {
namespace fs = std::filesystem;
namespace wrl = Microsoft::WRL;

// The home application can host both players in the same executable.
// A picker and the matching drop target must always use the same filter.
enum class Media { Music, Subtitles };
struct FileFilter {
    const wchar_t* title;
    COMDLG_FILTERSPEC spec;
    std::span<const wchar_t* const> extensions;
};
constexpr const wchar_t* audio_ext[] = {L".lrc", L".flac", L".wav", L".mp3", L".m4a"};
constexpr const wchar_t* subtitle_ext[] = {L".srt", L".vtt", L".ass", L".ssa"};
constexpr FileFilter audio_filter{L"选择本地音乐或歌词", {L"音乐与歌词", L"*.flac;*.wav;*.mp3;*.m4a;*.lrc"}, audio_ext};
constexpr FileFilter subtitle_filter{L"选择本地字幕", {L"字幕文件", L"*.srt;*.vtt;*.ass;*.ssa"}, subtitle_ext};

const FileFilter& filter(Media type) {
    return type == Media::Music ? audio_filter : subtitle_filter;
}

bool supported(const fs::path& path, Media type) {
    if (!path.is_absolute() || path.root_name().native().size() != 2) return false;
    if (path.native().find(L':', 2) != std::wstring::npos) return false;
    const auto ext = path.extension();
    for (auto suffix : filter(type).extensions)
        if (_wcsicmp(ext.c_str(), suffix) == 0) return true;
    return false;
}

bool local_file(const fs::path& path, Media type) {
    std::error_code ec;
    return supported(path, type) && GetDriveTypeW(path.root_path().c_str()) != DRIVE_REMOTE &&
           fs::is_regular_file(path, ec);
}

fs::path single_file(IDataObject* data) {
    FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
    STGMEDIUM medium{};
    if (!data || FAILED(data->GetData(&format, &medium))) return {};
    // OLE owns the HDROP. DragFinish would free its storage twice.
    const std::unique_ptr<STGMEDIUM, decltype(&ReleaseStgMedium)> release(&medium, ReleaseStgMedium);
    if (medium.tymed != TYMED_HGLOBAL || !medium.hGlobal) return {};
    auto files = reinterpret_cast<HDROP>(medium.hGlobal);
    if (DragQueryFileW(files, 0xffffffff, nullptr, 0) != 1) return {};
    const auto size = DragQueryFileW(files, 0, nullptr, 0);
    if (!size || size >= 32768) return {};
    std::wstring name(size + 1, L'\0');
    if (DragQueryFileW(files, 0, name.data(), size + 1) != size) return {};
    name.resize(size);
    return fs::path(std::move(name));
}

class MediaDrop final : public wrl::RuntimeClass<wrl::RuntimeClassFlags<wrl::ClassicCom>, IDropTarget> {
    const Media type;
public:
    explicit MediaDrop(Media media) : type(media) {}
    bool hovered = false;
    fs::path pending;

    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* data, DWORD, POINTL, DWORD* effect) override {
        wrl::ComPtr<MediaDrop> alive(this); // GetData can pump messages, including shutdown.
        if (!effect) return E_POINTER;
        try { hovered = (*effect & DROPEFFECT_COPY) && supported(single_file(data), type); }
        catch (...) { hovered = false; }
        *effect = hovered ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL, DWORD* effect) override {
        if (!effect) return E_POINTER;
        *effect &= hovered ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragLeave() override {
        hovered = false;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* data, DWORD, POINTL, DWORD* effect) override {
        wrl::ComPtr<MediaDrop> alive(this);
        hovered = false;
        if (!effect) return E_POINTER;
        const bool allowed = (*effect & DROPEFFECT_COPY) != 0;
        *effect = DROPEFFECT_NONE;
        if (allowed) try {
            auto path = single_file(data);
            if (local_file(path, type)) {
                pending = std::move(path);
                *effect = DROPEFFECT_COPY;
            }
        } catch (...) {}
        return S_OK;
    }
};

// The common item dialog runs its own message loop. Keep all COM calls,
// including cancellation on player shutdown, on this separate STA.
fs::path choose(HWND owner, Media type, const std::stop_token& stop) {
    wrl::ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&dialog)))) return {};
    FILEOPENDIALOGOPTIONS options{};
    if (FAILED(dialog->GetOptions(&options)) ||
        FAILED(dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST |
                                  FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR | FOS_DONTADDTORECENT)) ||
        FAILED(dialog->SetFileTypes(1, &filter(type).spec))) return {};
    dialog->SetTitle(filter(type).title);
    if (stop.stop_requested()) return {};

    static thread_local IFileDialog* visible;
    static thread_local const std::stop_token* request;
    const auto timer = SetTimer(nullptr, 0, 100, [](HWND, UINT, UINT_PTR, DWORD) {
        if (visible && request->stop_requested()) visible->Close(HRESULT_FROM_WIN32(ERROR_CANCELLED));
    });
    if (!timer) return {};
    visible = dialog.Get();
    request = &stop;
    const auto result = dialog->Show(owner);
    visible = nullptr;
    request = nullptr;
    KillTimer(nullptr, timer);
    if (FAILED(result) || stop.stop_requested()) return {};
    wrl::ComPtr<IShellItem> item;
    PWSTR name = nullptr;
    if (FAILED(dialog->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &name))) return {};
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> release(name, CoTaskMemFree);
    fs::path path(name);
    return local_file(path, type) ? path : fs::path{};
}

struct Input {
    HWND window{};
    bool ole = false;
    wrl::ComPtr<MediaDrop> drop;
    std::jthread picker;
    std::atomic_bool finished = false;
    fs::path selected;

    void detach() {
        picker.request_stop();
        if (!window) return;
        RemoveWindowSubclass(window, watch, 1);
        if (drop) {
            RevokeDragDrop(window);
            drop.Reset();
        }
#if defined(RELAY_PRODUCTION)
        station::home_drop::suspend_for_player(window, false);
#endif
        window = nullptr;
    }
    static LRESULT CALLBACK watch(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) {
        // JMN calls on_closed after the native handle has already gone.
        if (msg == WM_DESTROY) reinterpret_cast<Input*>(data)->detach();
        return DefSubclassProc(hwnd, msg, wp, lp);
    }
    void attach(HWND hwnd, Media type) {
        if (!SetWindowSubclass(hwnd, watch, 1, reinterpret_cast<DWORD_PTR>(this))) return;
        window = hwnd;
        if (!ole) ole = SUCCEEDED(OleInitialize(nullptr));
        if (ole) {
            auto target = wrl::Make<MediaDrop>(type);
#if defined(RELAY_PRODUCTION)
            // The player may register before JMN has unmounted the home input.
            station::home_drop::suspend_for_player(hwnd, true);
#endif
            if (target && SUCCEEDED(RegisterDragDrop(hwnd, target.Get()))) drop = std::move(target);
        }
    }
    ~Input() {
        detach();
        if (picker.joinable()) {
            // Show(owner) can synchronously notify the owner while closing.
            // Service sent messages only, without reentering the JMN frame loop.
            HANDLE worker = picker.native_handle();
            while (MsgWaitForMultipleObjects(1, &worker, FALSE, INFINITE, QS_SENDMESSAGE) == WAIT_OBJECT_0 + 1) {
                MSG msg;
                PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
            }
            picker.join();
        }
        if (ole) OleUninitialize();
    }
};

thread_local std::unique_ptr<Input> music_input, subtitle_input;

#if defined(RELAY_EMBEDDED_PLAYER)
constexpr bool embedded_input = true;
#else
constexpr bool embedded_input = false;
#endif

HWND host_window(Media type) {
    struct Search {
        Media type;
        HWND window{};
    } search{type};
    EnumThreadWindows(GetCurrentThreadId(), [](HWND hwnd, LPARAM out) -> BOOL {
        if (!IsWindowVisible(hwnd)) return TRUE;
        auto& candidate = *reinterpret_cast<Search*>(out);
        const bool owned = GetWindow(hwnd, GW_OWNER) != nullptr;
        if (owned && (!embedded_input || candidate.type == Media::Music)) return TRUE;
        wchar_t buffer[64]{};
        GetWindowTextW(hwnd, buffer, 64);
        const std::wstring_view title(buffer);
        const bool home = title == L"什么寄吧 · 文件中转站" ||
                          title == L"什么寄吧 · 主页设计预览";
        if (candidate.type == Media::Music) {
            if (!home && title != L"什么寄吧 · 歌词实验室") return TRUE;
            candidate.window = hwnd;
            return FALSE;
        }
        if (title == L"什么寄吧 · 视频播放器") {
            candidate.window = hwnd;
            return FALSE;
        }
        // The home window can be first in z-order. Keep it as a fallback
        // and continue looking for the detached, potentially owned player.
        if (embedded_input && !owned && home)
            candidate.window = hwnd;
        return TRUE;
    }, reinterpret_cast<LPARAM>(&search));
    return search.window;
}

Input* input(Media type) {
    auto& current = type == Media::Music ? music_input : subtitle_input;
    if (current && current->window && (type == Media::Music || !embedded_input)) return current.get();
    HWND player = host_window(type);
    // OLE allows one target per HWND. Music owns the home window while
    // visible; a detached video still accepts subtitles in its own window.
    if (type == Media::Music && player && subtitle_input && subtitle_input->window == player)
        subtitle_input.reset();
    if (type == Media::Subtitles && music_input && music_input->window == player)
        player = nullptr;
    // A final home tick can precede the first visible detached frame.
    if (current && current->window != player) current.reset();
    if (current && current->window) return current.get();
    if (!player) return nullptr;
    if (!current) current = std::make_unique<Input>();
    current->attach(player, type);
    return current->window ? current.get() : nullptr;
}

void pick(Media type) {
    auto* state = input(type);
    if (!state || state->picker.joinable()) return;
    state->finished = false;
    state->picker = std::jthread([state, owner = state->window, type](std::stop_token stop) {
        if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) {
            try { state->selected = choose(owner, type, stop); } catch (...) {}
            CoUninitialize();
        }
        state->finished = true;
    });
}

bool hovering(const std::unique_ptr<Input>& current) {
    return current && current->drop && current->drop->hovered;
}

fs::path poll(Media type) {
    auto* state = input(type);
    if (!state) return {};
    if (state->picker.joinable() && state->finished) {
        state->picker.join();
        if (!state->selected.empty()) return std::exchange(state->selected, {});
    }
    if (state->drop) return std::exchange(state->drop->pending, {});
    return {};
}

} // namespace

namespace cine {
void pick_subtitle() { pick(Media::Subtitles); }
bool drop_hovered() { return hovering(subtitle_input); }
std::filesystem::path poll_subtitle_input() { return poll(Media::Subtitles); }
void shutdown_subtitle_input() { subtitle_input.reset(); }
} // namespace cine

namespace rehearsal {
void pick_lyrics() { pick(Media::Music); }
bool drag_hovered() { return hovering(music_input); }
// Only poll() consumes the selection and joins the thread. Completion between
// poll() and this check must keep the next tick alive to collect the result.
bool picker_open() { return music_input && music_input->picker.joinable(); }
std::filesystem::path poll_lyrics() { return poll(Media::Music); }
void close_input() { music_input.reset(); }
} // namespace rehearsal
