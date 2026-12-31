#include "../../src/app_data_dir.h"
#include "preferences.h"

#include <charconv>
#include <filesystem>
#include <fstream>
#include <json.hpp>
#include <windows.h>
#if RELAY_PRODUCTION
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#endif

namespace lab {
namespace {

namespace fs = std::filesystem;
using nlohmann::json;

fs::path desktop_dir() {
    const auto size = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (!size) return {};
    std::wstring root(size, L'\0');
    const auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", root.data(), size);
    if (!length || length >= size) return {};
    root.resize(length);
    if (!fs::path(root).is_absolute()) return {};
#if RELAY_PRODUCTION
    return fs::path(root) / station::app_data_dir;
#else
    return fs::path(root) / L"RelayHomeLab";
#endif
}

fs::path profile_dir(const std::string& login) {
    const auto root = desktop_dir();
    if (root.empty()) return {};
#if RELAY_PRODUCTION
    // A fixed-size, case-sensitive key also keeps arbitrary account names out
    // of Windows paths. Never fall back to another profile or to the demo.
    if (login.empty() || login.size() > ULONG_MAX) return {};
    unsigned char digest[32]{};
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
                   reinterpret_cast<PUCHAR>(const_cast<char*>(login.data())),
                   static_cast<ULONG>(login.size()), digest, sizeof(digest)) < 0) return {};
    std::wstring key;
    constexpr auto digits = L"0123456789abcdef";
    for (auto byte : digest) {
        key += digits[byte >> 4];
        key += digits[byte & 15];
    }
    return root / L"profiles" / key;
#else
    (void)login;
    return root;
#endif
}

json read_json(const fs::path& dir, const wchar_t* filename, size_t limit) {
    if (dir.empty()) return {};
    const auto file = dir / filename;
    if (!fs::is_regular_file(file) || fs::file_size(file) > limit) return {};
    std::ifstream input(file, std::ios::binary);
    return json::parse(input);
}

bool write_json(const fs::path& dir, const wchar_t* filename, const json& data, size_t limit) try {
    if (dir.empty()) return false;
    const auto text = data.dump(2);
    if (text.size() > limit) return false;
    fs::create_directories(dir);
    const auto path = dir / filename;
    auto temp = path;
    temp += L".tmp." + std::to_wstring(GetCurrentProcessId());
    std::ofstream output(temp, std::ios::binary | std::ios::trunc);
    output << text;
    output.close();
    if (output && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
    fs::remove(temp);
    return false;
} catch (const std::exception&) {
    return false;
}

constexpr size_t settings_limit = 16384;
constexpr size_t favorites_limit = 8 * 1024 * 1024;

// Check unsigned JSON numbers before narrowing them to a signed type.
int setting(const json& data, const char* key, int low, int high, int fallback) {
    const auto it = data.find(key);
    if (it == data.end() || !it->is_number_integer()) return fallback;
    if (it->is_number_unsigned() && it->get<json::number_unsigned_t>() > unsigned(high)) return fallback;
    const auto value = it->get<json::number_integer_t>();
    return value >= low && value <= high ? static_cast<int>(value) : fallback;
}

// Permissions and proxy use always require an explicit JSON true.
bool enabled(const json& data, const char* key) {
    const auto it = data.find(key);
    return it != data.end() && it->is_boolean() && it->get<bool>();
}

bool write_desktop(const Preferences& p) {
    if (p.close_mode < 0 || p.close_mode > 2) return false;
    return write_json(desktop_dir(), L"desktop.json",
        {{"close_mode", p.close_mode}, {"tray_notifications", p.tray_notifications},
         {"follow_system_proxy", p.follow_system_proxy}, {"auto_update", p.auto_update}}, settings_limit);
}

std::wstring trimmed_name(const std::string& name) {
    if (name.empty() || name.size() > INT_MAX) return {};
    std::wstring wide(name.size(), L'\0');
    const auto length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(),
        static_cast<int>(name.size()), wide.data(), static_cast<int>(wide.size()));
    if (!length) return {};
    wide.resize(length);
    // Trim space separators only. A tab or a newline must fail validation.
    constexpr auto spaces = L" \u00a0\u1680\u2000\u2001\u2002\u2003\u2004\u2005"
                            L"\u2006\u2007\u2008\u2009\u200a\u202f\u205f\u3000";
    const auto first = wide.find_first_not_of(spaces);
    if (first == wide.npos) return {};
    return wide.substr(first, wide.find_last_not_of(spaces) - first + 1);
}

bool valid(const Preferences& p) {
    return valid_name(p.nickname) && p.avatar >= 0 && p.avatar <= 3
        && p.warn >= 1 && p.warn < p.danger && p.danger <= 100
        && p.motion >= 0 && p.motion <= 2 && p.theme >= 0 && p.theme <= 2
        && p.publish_identity >= 0 && p.publish_identity <= 2
        && p.valid_rates() && p.parallel >= 1 && p.parallel <= 10
        && (p.download_directory.empty() || (p.download_directory.find('\0')==std::string::npos &&
            fs::u8path(p.download_directory).is_absolute()))
        && p.close_mode >= 0 && p.close_mode <= 2
        && station::valid_retention(p.retention);
}

json account_settings(const Preferences& p) {
    return {{"nickname", clean_name(p.nickname)}, {"avatar", p.avatar},
        {"publish_identity", p.publish_identity},
        {"warn", p.warn}, {"danger", p.danger}, {"motion", p.motion},
        {"sound", p.sound}, {"images", p.images}, {"video_frames", p.video_frames},
        {"background_music", p.background_music}, {"theme", p.theme},
        {"ask_retention", p.ask_retention}, {"retention", p.retention},
        {"upload_kib", p.upload_kib}, {"download_kib", p.download_kib}, {"parallel", p.parallel},
        {"speed_bits", p.speed_bits}, {"download_directory", p.download_directory}};
}

} // namespace

std::string clean_name(const std::string& name) {
    const auto wide = trimmed_name(name);
    if (wide.empty()) return {};
    std::string result(name.size(), '\0');
    const auto length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(),
        static_cast<int>(wide.size()), result.data(), static_cast<int>(result.size()), nullptr, nullptr);
    result.resize(length);
    return result;
}

bool valid_name(const std::string& name) {
    int count = 0;
    for (const auto c : trimmed_name(name)) {
        if (c < 0x20 || (c >= 0x7f && c <= 0x9f) || c == 0x2028 || c == 0x2029) return false;
        // MultiByteToWideChar already verified the surrogate pairs.
        if (!IS_LOW_SURROGATE(c) && ++count > 16) return false;
    }
    return count != 0;
}

int rate_kib(const std::string& text) {
    if (text.empty()) return 0;
    unsigned value = 0;
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end && value <= INT_MAX ? int(value) : -1;
}

Preferences load_desktop_preferences() {
    Preferences p;
    try {
        const auto data = read_json(desktop_dir(), L"desktop.json", settings_limit);
        p.close_mode = setting(data, "close_mode", 0, 2, 0);
        p.tray_notifications = enabled(data, "tray_notifications");
        p.follow_system_proxy = enabled(data, "follow_system_proxy");
        if (const auto it=data.find("auto_update"); it!=data.end() && it->is_boolean())
            p.auto_update = it->get<bool>();
    } catch (const std::exception&) {
        // Missing or unreadable desktop settings keep the per-option defaults.
    }
    return p;
}

bool load_proxy_preference() {
    return load_desktop_preferences().follow_system_proxy;
}

bool save_close_mode(int mode) {
    try {
        auto desktop = load_desktop_preferences();
        desktop.close_mode = mode;
        return write_desktop(desktop);
    } catch (const std::exception&) {
        return false;
    }
}

Preferences load_preferences(const std::string& login) {
    auto defaults = load_desktop_preferences();
#if RELAY_PRODUCTION
    defaults.account = login;
    defaults.nickname = valid_name(login) ? clean_name(login) : "本机用户";
#endif
    try {
        const auto data = read_json(profile_dir(login), L"settings.json", settings_limit);
        if (!data.is_object()) return defaults;
        // Reject out-of-range integers before narrowing to int.
        for (auto key : {"avatar", "warn", "danger", "motion"}) {
            const auto& n = data.at(key);
            if (!n.is_number_integer() || n < 0 || n > 100) return defaults;
        }
        auto p = defaults;
        p.nickname = clean_name(data.at("nickname").get<std::string>());
        p.avatar = data.at("avatar").get<int>();
        p.publish_identity = setting(data, "publish_identity", 0, 2, defaults.publish_identity);
        p.warn = data.at("warn").get<int>();
        p.danger = data.at("danger").get<int>();
        p.motion = data.at("motion").get<int>();
        p.sound = enabled(data, "sound");
        p.images = enabled(data, "images");
        p.video_frames = enabled(data, "video_frames");
        p.background_music = enabled(data, "background_music");
        p.upload_kib = setting(data, "upload_kib", 0, INT_MAX, defaults.upload_kib);
        p.download_kib = setting(data, "download_kib", 0, INT_MAX, defaults.download_kib);
        p.parallel = setting(data, "parallel", 1, 10, defaults.parallel);
        p.speed_bits = enabled(data, "speed_bits");
        if (const auto dir=data.find("download_directory"); dir!=data.end() && dir->is_string()) {
            const auto value=dir->get<std::string>();
            if (value.find('\0')==std::string::npos && fs::u8path(value).is_absolute())
                p.download_directory=value;
        }
        // Existing accounts retain the original dark appearance until changed.
        if (const auto it = data.find("theme"); it != data.end()) {
            if (!it->is_number_integer() || *it < 0 || *it > 2) return defaults;
            p.theme = it->get<int>();
        }
        // Only skip the upload prompt when an explicit, valid duration was saved.
        // Older profiles and damaged duration fields keep all other preferences.
        if (const auto it = data.find("retention"); it != data.end() && it->is_number_integer()
                && *it >= 0 && *it <= INT_MAX && station::valid_retention(it->get<int>())) {
            p.retention = it->get<int>();
            const auto ask = data.find("ask_retention");
            if (ask != data.end() && ask->is_boolean()) p.ask_retention = ask->get<bool>();
        }
        if (valid(p)) return p;
    } catch (const std::exception&) {
        // Missing or damaged settings never grant any preview permissions.
    }
    return defaults;
}

bool save_preferences(const Preferences& p) {
    try {
        if (!valid(p)) return false;
        const auto data = account_settings(p);
        const auto dir = profile_dir(p.account);
        if (dir.empty()) return false;
        const auto old = load_desktop_preferences();
        const bool changed = p.close_mode != old.close_mode || p.tray_notifications != old.tray_notifications ||
                             p.follow_system_proxy != old.follow_system_proxy || p.auto_update != old.auto_update;
        if (changed && !write_desktop(p)) return false;
        if (write_json(dir, L"settings.json", data, settings_limit)) return true;
        // Keep the old desktop choice if the account file is locked or unwritable.
        if (changed) write_desktop(old);
        return false;
    } catch (const std::exception&) {
        return false;
    }
}

bool set_retention_choice(Preferences& p, int choice) {
    if (choice != ask_retention_choice && !station::valid_retention(choice)) return false;
    try {
        // The home selector saves only this profile. A close prompt may have
        // remembered a newer desktop preference since the profile was loaded.
        auto next = p;
        next.ask_retention = choice == ask_retention_choice;
        if (!next.ask_retention) next.retention = choice;
        if (!valid(next) || !write_json(profile_dir(p.account), L"settings.json", account_settings(next), settings_limit))
            return false;
        p.ask_retention = next.ask_retention;
        p.retention = next.retention;
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

FavoriteIds load_favorites(const std::string& login) {
    try {
        const auto data = read_json(profile_dir(login), L"favorites.json", favorites_limit);
        if (!data.is_array()) return {};
        auto ids = data.get<FavoriteIds>();
        ids.erase("");
        return ids;
    } catch (const std::exception&) {
        return {};
    }
}

bool save_favorites(const std::string& login, const FavoriteIds& ids) {
    try {
        return !ids.contains("") && write_json(profile_dir(login), L"favorites.json", ids, favorites_limit);
    } catch (const std::exception&) {
        return false;
    }
}

} // namespace lab
