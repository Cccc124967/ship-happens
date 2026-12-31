#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <climits>
#include <filesystem>
#include <string>
#include <string_view>

namespace ship_platform {

inline std::filesystem::path executable_dir() {
    std::wstring path;
    // A return equal to the buffer capacity indicates a truncated path.
    for (DWORD capacity = 512; capacity <= 32768; capacity *= 2) {
        path.resize(capacity);
        const DWORD size = GetModuleFileNameW(nullptr, path.data(), capacity);
        if (!size) return {};
        if (size < capacity) {
            path.resize(size);
            return std::filesystem::path(path).parent_path();
        }
    }
    return {};
}

inline std::string wide_to_utf8(std::wstring_view text) {
    if (text.empty() || text.size() > INT_MAX) return {};
    const int length = static_cast<int>(text.size());
    const int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(),
                                          length, nullptr, 0, nullptr, nullptr);
    if (!bytes) return {};
    std::string result(bytes, '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), length,
                            result.data(), bytes, nullptr, nullptr) != bytes) return {};
    return result;
}

} // namespace ship_platform
