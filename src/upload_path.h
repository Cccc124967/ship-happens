#pragma once

#include "upload_stamp.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <string>
#include <string_view>

namespace fs_api {
inline bool read_upload_stamp(HANDLE file, station::UploadStamp& stamp) {
    BY_HANDLE_FILE_INFORMATION info{};
    FILE_BASIC_INFO times{};
    if (GetFileType(file) != FILE_TYPE_DISK || !GetFileInformationByHandle(file, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        !GetFileInformationByHandleEx(file, FileBasicInfo, &times, sizeof(times))) return false;
    stamp = {info.dwVolumeSerialNumber,
             (std::uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow,
             (std::uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow,
             times.CreationTime.QuadPart, times.LastWriteTime.QuadPart, times.ChangeTime.QuadPart};
    return true;
}

// One UTF-8 path segment. The service limits bytes, not UTF-16 units.
inline bool valid_folder_name(std::string_view name) {
    if (name.empty() || name.size() > 255 || name == "." || name == ".." ||
        name.find_first_of("/\\") != name.npos) return false;
    wchar_t wide[255];
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), int(name.size()), wide, 255);
    bool visible = false;
    for (int i = 0; i < n; ++i) {
        const auto c = wide[i];
        if (c < 32 || (c >= 0x7f && c <= 0x9f)) return false;
        if (c != L' ' && c != 0xa0 && c != 0x1680 && !(c >= 0x2000 && c <= 0x200a) &&
            c != 0x2028 && c != 0x2029 && c != 0x202f && c != 0x205f && c != 0x3000) visible = true;
    }
    return visible;
}

namespace checkpoint {
// Apply the same Win32 name rules to a new selection and to a restored task.
inline bool regular_name(std::wstring_view part) {
    if (part.empty() || part.back() == L'.' || part.back() == L' ' ||
        part.find_first_of(L":*?\"<>|") != part.npos) return false;
    for (wchar_t c : part) if (c < 32) return false;
    auto base = std::wstring(part.substr(0, part.find(L'.')));
    while (!base.empty() && base.back() == L' ') base.pop_back();
    for (auto& c : base) if (c >= L'a' && c <= L'z') c -= L'a' - L'A';
    if (base == L"CON" || base == L"NUL" || base == L"AUX" || base == L"PRN" ||
        base == L"CONIN$" || base == L"CONOUT$") return false;
    return base.size() != 4 || (!base.starts_with(L"COM") && !base.starts_with(L"LPT")) ||
           std::wstring_view(L"0123456789¹²³").find(base.back()) == part.npos;
}
} // namespace checkpoint
} // namespace fs_api
