#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace station::image_exchange {

struct Image;
using Ready = std::shared_ptr<const Image>;
enum class Outcome { dropped, cancelled, failed };

inline constexpr std::uint64_t max_bytes = 32ull * 1024 * 1024;
inline constexpr bool supported_extension(std::string_view ext) noexcept {
    return ext == "png" || ext == "apng" || ext == "jpg" || ext == "jpeg" ||
           ext == "jpe" || ext == "jfif" || ext == "bmp" || ext == "gif" || ext == "webp";
}

// Decode on a worker. Only the first frame is rasterized. File drops retain
// the original, so the cache must keep the path alive after a successful handoff.
Ready prepare(const std::filesystem::path& path, std::string& error);
// Oversize rasters and WebP without a system decoder can still be file drops.
bool can_copy(const Ready& image) noexcept;

// UI thread. Drag enters a nested OLE loop. Only copy writes the clipboard.
bool copy(HWND owner, const Ready& image);
Outcome drag(const Ready& image);
bool is_own_drag() noexcept;

} // namespace station::image_exchange
