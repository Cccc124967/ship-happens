#pragma once

#include <filesystem>
#include "file_type.h"
#include "tag_drop.h"
#if RELAY_PRODUCTION
#include "window_chrome.h"
#include <kit/saya_window/saya_window.h>
#endif

namespace fs_api { struct FileEntry; }
namespace station::home_drag {
#if RELAY_PRODUCTION
void bind_escape(saya::Window& window);
void copy_image(const jmn::dsl_runtime::WindowRef& window, const fs_api::FileEntry& file);
struct ImageNotice { std::string message; bool error=false; };
ImageNotice image_notice();
void reset_images();
#endif

// Dispatches drag_download for sidebar feedback or a Shell release.
// Check tag_drop::take() before handling a download.
// A view that is unmounted during capture receives Cancel from JMN.
struct Gesture {
    enum class Phase { press, move, release, cancel };
    // A mixed selection containing a directory is a folder drag, too.
    bool step(void* owner, float scale, Phase phase, float x, float y, FileKind kind = FileKind::Other,
              int count = 1, bool directory = false, const fs_api::FileEntry* source = nullptr);
    bool click_allowed() const;

#if RELAY_PRODUCTION
    bool update(const jmn::dsl_runtime::WindowRef& ref, const auto& event, FileKind kind,
                int count = 1, bool directory = false, const fs_api::FileEntry* source = nullptr) {
        using Pointer = decltype(event.phase);
        using Button = decltype(event.button);
        Phase phase;
        if (event.phase == Pointer::Down && event.button == Button::Left) phase = Phase::press;
        else if (!pressed) return false;
        else if (event.phase == Pointer::Move) phase = Phase::move;
        else if (event.phase == Pointer::Up && event.button == Button::Left) phase = Phase::release;
        else if (event.phase == Pointer::Cancel || event.phase == Pointer::Down) phase = Phase::cancel;
        else return false;
        auto* native = native_window(ref);
        if (!native) { pressed = false; return false; }
        if (phase == Phase::press) bind_escape(*native);
        return step(native->native_window(), native->dpi_scale(), phase, event.position.x, event.position.y,
                    kind, count, directory, source);
    }
    bool click() const { return click_allowed(); }
#else
    bool update(const auto&, const auto&, FileKind, int = 1, bool = false, const void* = nullptr) { return false; }
    bool click() const { return true; }
#endif
private:
    float start_x = 0, start_y = 0;
    unsigned sequence = 0;
    long released = 0;
    bool pressed = false, moved = false, over_tags = false;
};

// Consume the pending release synchronously on the UI thread. A Shell target
// that cannot be resolved unambiguously needs a normal Save As dialog.
std::filesystem::path destination();
}
