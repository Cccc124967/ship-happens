#pragma once

#include "app_data_dir.h"
#include "json.hpp"
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <windows.h>
#include <ws2tcpip.h>

#pragma comment(lib, "ws2_32.lib")

namespace station::server_config {
namespace fs = std::filesystem;

// The server is a per-user setting. Never look for it in the working directory,
// the install folder, or the session containing the bearer token.
inline fs::path directory() {
    const auto local = _wgetenv(L"LOCALAPPDATA");
    if (!local || !fs::path(local).is_absolute()) return {};
    return fs::path(local) / app_data_dir;
}

inline bool valid_host(std::string_view host) {
    if (host.empty() || host.size() > 253) return false;
    if (host.front() == '[' && host.back() == ']') {
        IN6_ADDR addr{};
        return InetPtonA(AF_INET6, std::string(host.substr(1, host.size()-2)).c_str(), &addr) == 1;
    }
    if (host.find_first_not_of("0123456789.") == host.npos) {
        IN_ADDR addr{};
        return InetPtonA(AF_INET, std::string(host).c_str(), &addr) == 1;
    }
    if (host.back() == '.') return false;
    while (!host.empty()) {
        auto dot = host.find('.');
        auto part = host.substr(0, dot);
        if (part.empty() || part.size() > 63 || part.front() == '-' || part.back() == '-' ||
            part.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != part.npos) return false;
        if (dot == host.npos) break;
        host.remove_prefix(dot + 1);
    }
    return true;
}

inline std::string normalize(std::string url) {
    if (url.size() > 2048) return {};
    url.erase(0, url.find_first_not_of(" \t\r\n"));
    url.erase(url.find_last_not_of(" \t\r\n") + 1);
    if (url.empty()) return {};
    for (unsigned char c : url) if (c <= 32 || c >= 127) return {};
    auto scheme = url.find("://");
    if (scheme == url.npos) url.insert(0, "https://");
    const auto start = url.find("://") + 3;
    const auto end = url.find('/', start);
    for (size_t i = 0; i < url.size() && i < end; ++i)
        if (url[i] >= 'A' && url[i] <= 'Z') url[i] += 'a' - 'A';
    if (!url.starts_with("https://") && !url.starts_with("http://")) return {};
    std::string_view authority = std::string_view(url).substr(start, end - start);
    auto colon = authority.rfind(':');
    if (colon != authority.npos && !authority.ends_with(']')) {
        auto port = authority.substr(colon + 1);
        unsigned value = 0;
        auto [ptr, ec] = std::from_chars(port.data(), port.data()+port.size(), value);
        if (ec != std::errc{} || ptr != port.data()+port.size() || value == 0 || value > 65535) return {};
        authority = authority.substr(0, colon);
    }
    if (!valid_host(authority)) return {};
    while (url.back() == '/') url.pop_back();
    if (end < url.size()) {
        const auto path = std::string_view(url).substr(end);
        if (path.find_first_not_of("/abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._~") != path.npos ||
            path.find("//") != path.npos || path.find("/./") != path.npos || path.find("/../") != path.npos ||
            path.ends_with("/.") || path.ends_with("/..")) return {};
    }
    return url.size() <= 2048 ? url : std::string{};
}

inline std::string load() {
    try {
        auto dir = directory();
        if (dir.empty()) return {};
        const auto path = dir / L"server.json";
        std::error_code ec;
        if (fs::file_size(path, ec) > 8192 || ec) return {};
        std::ifstream in(path, std::ios::binary);
        auto settings = nlohmann::json::parse(in, nullptr, false);
        if (settings.is_object()) return normalize(settings.value("url", std::string{}));
    } catch (const std::exception&) {}
    return {};
}

inline bool save(const std::string& normalized) {
    try {
        auto dir = directory();
        if (dir.empty()) return false;
        fs::create_directories(dir);
        const auto path = dir / L"server.json";
        const auto tmp = dir / (L"server-" + std::to_wstring(GetCurrentProcessId()) + L".tmp");
        const auto data = nlohmann::json{{"url", normalized}}.dump(2);
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << data;
        out.close();
        if (out && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return true;
        std::error_code ec;
        fs::remove(tmp, ec);
    } catch (const std::exception&) {}
    return false;
}
} // namespace station::server_config
