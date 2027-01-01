#include "live_art.h"
#include "image_cache.h"
#include "home_drag.h"

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <atomic>
#include <chrono>
#include <future>
#include <list>

namespace lab {
namespace {
using Microsoft::WRL::ComPtr;
constexpr std::size_t MiB = 1024 * 1024;
constexpr std::size_t max_input = 64 * MiB;

struct Picture {
    ImageSource image;
    std::size_t bytes = 0;
};

// Decode the first raster frame on a worker. WIC provides premultiplied RGBA
// directly, including for transparent covers. Never treat uploaded art as SVG.
Picture decode(std::vector<unsigned char>& bytes, bool full) {
    if (bytes.empty() || bytes.size() > max_input) return {};
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return {};
    struct Apartment { ~Apartment() { CoUninitialize(); } } apartment;
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    UINT w = 0, h = 0;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromMemory(bytes.data(), DWORD(bytes.size()))) ||
        FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) ||
        FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&w, &h)) ||
        !w || !h || std::uint64_t(w) * h > 100'000'000) return {};

    IWICBitmapSource* source = frame.Get();
    ComPtr<IWICBitmapScaler> scaler;
    const UINT extent = full ? 3840 : 512;
    const UINT longest = std::max(w, h);
    if (longest > extent) {
        w = std::max(1u, UINT(std::uint64_t(w) * extent / longest));
        h = std::max(1u, UINT(std::uint64_t(h) * extent / longest));
        if (FAILED(factory->CreateBitmapScaler(&scaler)) ||
            FAILED(scaler->Initialize(source, w, h, WICBitmapInterpolationModeFant))) return {};
        source = scaler.Get();
    }
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(source, GUID_WICPixelFormat32bppPRGBA, WICBitmapDitherTypeNone,
                                     nullptr, 0, WICBitmapPaletteTypeCustom))) return {};
    std::vector<std::uint8_t> pixels(w * h * 4);
    if (FAILED(converter->CopyPixels(nullptr, 4 * w, UINT(pixels.size()), pixels.data()))) return {};
    return {ImageSource::rgba8(w, h, pixels), pixels.size()};
}

struct Entry {
    std::string key;
    Picture picture;
    std::chrono::steady_clock::time_point retry_after{};
    std::atomic_bool done = false;
};

// Only the UI thread mutates the LRU. The worker sees an immutable file
// descriptor and a weak delivery address, never a user, catalog or widget.
struct Gallery {
    std::uint64_t generation = 0;
    bool active = false;
    std::list<std::shared_ptr<Entry>> recent;
    std::array<std::future<void>, 2> slots;

    ImageSource cached(const std::string& key) {
        if (key.empty()) return {};
        auto it = std::find_if(recent.begin(), recent.end(), [&](const auto& e) { return e->key == key; });
        if (it == recent.end() || !(*it)->done.load() || !(*it)->picture.image) return {};
        recent.splice(recent.begin(), recent, it);
        return recent.front()->picture.image;
    }

    void prune() {
        std::size_t bytes = 0, count = 0;
        recent.remove_if([&](const auto& e) {
            if (!e->done.load()) return false;
            bytes += e->picture.bytes;
            return ++count > 80 || bytes > 80 * MiB;
        });
    }
};
thread_local Gallery gallery;

void fetch(fs_api::FileEntry file, bool full, std::weak_ptr<Entry> target) {
    Picture result;
    try {
        if (target.expired()) return;
        std::vector<unsigned char> bytes;
        auto error = full ? fs_api::preview_image(file, bytes) : fs_api::thumbnail(file, bytes);
        if (error.empty() && !target.expired()) result = decode(bytes, full);
    } catch (const std::exception&) {
        // A failed transfer or decode keeps the type icon, just like HTTP 204.
    }
    if (auto entry = target.lock()) {
        if (!result.image) entry->retry_after = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        entry->picture = std::move(result);
        entry->done.store(true);
    }
}

bool full_image(const File& item) {
    return item.type.kind == station::FileKind::Image && item.type.preview == station::ServerPreview::Image;
}
bool thumbnail_available(const File& item) {
    return remote.quota && remote.quota->thumbnails && item.type.thumbnail;
}
} // namespace

int clear_preview_cache() {
    // Workers hold only weak destinations. Retiring the generation also
    // invalidates the cache keys of any visible tiles on their next update.
    if (gallery.active) station::home_drag::reset_images();
    const int n=int(gallery.recent.size())+(gallery.active ? station::image_cache::clear() : 0);
    gallery.recent.clear();
    ++gallery.generation;
    return n;
}

void end_art() {
    gallery.active = false;
    clear_preview_cache();
    // Retain the two worker slots across logins. Dropping a running async
    // future blocks the UI, and replacing the pool would bypass the limit.
}

void begin_art() {
    end_art();
    gallery.active = true;
}

bool can_reveal(int id) {
    const auto& item = file(id);
    return full_image(item) || (item.type.kind == station::FileKind::Audio && thumbnail_available(item));
}

std::string art_key(int id, bool focus, bool allowed) {
    if (!gallery.active || !allowed) return {};
    const auto& item = file(id);
    const auto& entry = item.remote;
    const bool full = focus && full_image(item);
    if (entry.id.empty() || !entry.risk.empty() || (full ? entry.size_bytes > static_cast<long long>(max_input)
                                  : !thumbnail_available(item))) return {};
    return std::format("{}:{}:{}:{}:{}:{}:{}:{}:{}", gallery.generation,full,entry.updated_at,entry.size_bytes,entry.anonymous,
                       entry.public_owner.size(),entry.public_owner,entry.published_at,entry.id);
}

ArtResult opening_art(int id, bool focus, const std::string& key) {
    // Check permission and identity before trying either resolution. A video
    // poster uses the very same key on the tile and in the preview.
    if (key.empty() || key != art_key(id, focus, true)) return {{}, true};
    if (auto image = gallery.cached(key)) return {std::move(image), true};
    if (focus && full_image(file(id))) return {gallery.cached(art_key(id, false, true)), false};
    return {};
}

ArtResult poll_art(int id, bool focus, const std::string& key) {
    if (key.empty() || key != art_key(id, focus, true)) return {{}, true};
    auto& history = gallery.recent;
    auto found = std::find_if(history.begin(), history.end(), [&](const auto& e) { return e->key == key; });
    if (found != history.end()) {
        const auto entry = *found;
        if (!entry->done.load()) return {};
        // Do not hammer a missing cover while scrolling. Reopening it later
        // can recover from a transient failure without signing out.
        if (entry->picture.image || std::chrono::steady_clock::now() < entry->retry_after) {
            history.splice(history.begin(), history, found);
            gallery.prune();
            return {entry->picture.image, true};
        }
        history.erase(found);
    }
    // No background queue. A waiting card retries only while it is visible
    // and authorized. A scroll, a changed selection or a revoked permission
    // unmounts its timer before another network request can start.
    for (auto& slot : gallery.slots) {
        if (slot.valid() && slot.wait_for(std::chrono::seconds(0)) != std::future_status::ready) continue;
        auto entry = std::make_shared<Entry>();
        entry->key = key;
        const auto& item = file(id);
        try {
            slot = std::async(std::launch::async, fetch, item.remote, focus && full_image(item),
                              std::weak_ptr<Entry>(entry));
        } catch (const std::system_error&) {
            return {{}, true};
        }
        history.push_front(std::move(entry));
        gallery.prune();
        break;
    }
    return {};
}
} // namespace lab
