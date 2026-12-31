#include "../../src/app_data_dir.h"
#include "tag_store.h"
#if RELAY_PRODUCTION
#include "fs_api.h"
#endif

#include <algorithm>
#include <filesystem>
#include <memory>
#include <json.hpp>
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")

namespace orgcat {
namespace {
namespace fs = std::filesystem;
using nlohmann::json;
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;
constexpr DWORD max_size = 32 * 1024 * 1024;

std::string digest(std::string text) {
    unsigned char bytes[32]{};
    if (text.size() > ULONG_MAX ||
        BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(text.data()),
                   ULONG(text.size()), bytes, sizeof(bytes)) < 0) return {};
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    for (auto b : bytes) {
        result += hex[b >> 4];
        result += hex[b & 15];
    }
    return result;
}

#if RELAY_PRODUCTION
constexpr auto app = station::app_data_dir;
std::string server_address() { return fs_api::base_url(); }
#else
constexpr auto app = L"RelayHomeLab";
std::string server_address() { return "offline"; }
#endif

fs::path profile(const std::string& account, const std::string& server) {
    if (account.empty() || server.empty()) return {};
    const auto key = digest(json::array({"Relay tags v1", server, account}).dump());
    const auto size = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
    if (key.empty() || !size) return {};
    std::wstring root(size, L'\0');
    const auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", root.data(), size);
    if (!length || length >= size) return {};
    root.resize(length);
    if (!fs::path(root).is_absolute()) return {};
    return fs::path(root) / app / L"tags" / (key + ".json");
}

bool valid(const StoredTags& tags, int next) {
    if (next < -100000000 || next > -2) return false;
    std::set<int> ids;
    // Keep the v1 reserved names. An existing custom tag can predate the
    // clipboard shortcut. The editor prevents new conflicts with that entry.
    std::set<std::string> names{"全部文件", "我的收藏", "即将到期"};
    for (const auto& t : tags) {
        if (t.id <= next || t.id >= -1 || !ids.insert(t.id).second ||
            t.icon < -1 || t.icon > 6 || t.mask < 0 || t.mask >= (1 << 10) ||
            (t.mask && !t.extensions.empty())) return false;
        if (!tag_text::valid_name(t.name) || !names.insert(lower(t.name)).second) return false;
        if (!std::is_sorted(t.extensions.begin(), t.extensions.end()) ||
            std::adjacent_find(t.extensions.begin(), t.extensions.end()) != t.extensions.end() ||
            !tag_text::fits_editor(t.extensions) ||
            !std::all_of(t.extensions.begin(), t.extensions.end(), tag_text::valid_extension)) return false;
        for (const auto& id : t.files)
            if (!tag_text::token(id) || id == "." || id == "..") return false;
    }
    return true;
}

bool integer(const json& item, int& result) {
    if (!item.is_number_integer() ||
        (item.is_number_unsigned() && item.get<json::number_unsigned_t>() > INT_MAX)) return false;
    const auto n = item.get<json::number_integer_t>();
    if (n < INT_MIN || n > INT_MAX) return false;
    result = int(n);
    return true;
}

struct Snapshot {
    StoredTags tags;
    int next = -2;
};

// Bind the checksum to the account/server key as well as the complete
// document. A copied profile or a valid-JSON bit flip must not be adopted.
bool read(const fs::path& file, Snapshot& out) {
    const auto raw = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (raw == INVALID_HANDLE_VALUE) {
        const auto error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
    }
    Handle close(raw, CloseHandle);
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(raw, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        info.nFileSizeHigh || !info.nFileSizeLow || info.nFileSizeLow > max_size) return false;
    std::string bytes(info.nFileSizeLow, '\0');
    DWORD n = 0;
    if (!ReadFile(raw, bytes.data(), info.nFileSizeLow, &n, nullptr) || n != bytes.size() ||
        bytes.find('\0') != bytes.npos) return false;
    auto doc = json::parse(bytes);
    int version;
    if (!doc.is_object() || doc.size() != 4 || !integer(doc.at("version"), version) || version != 1 ||
        !integer(doc.at("next_id"), out.next) || !doc.at("tags").is_array()) return false;
    const auto sum = doc.at("checksum").get<std::string>();
    doc.erase("checksum");
    if (sum.empty() || sum != digest(file.stem().string() + doc.dump())) return false;
    for (const auto& row : doc.at("tags")) {
        StoredTag t{};
        if (!row.is_object() || row.size() != 6 || !integer(row.at("id"), t.id) ||
            !integer(row.at("icon"), t.icon) || !integer(row.at("mask"), t.mask) ||
            !row.at("files").is_array() || !row.at("extensions").is_array()) return false;
        row.at("name").get_to(t.name);
        row.at("extensions").get_to(t.extensions);
        row.at("files").get_to(t.files);
        if (t.files.size() != row.at("files").size()) return false;
        out.tags.push_back(std::move(t));
    }
    return valid(out.tags, out.next);
}

bool replace(const fs::path& file, const std::string& data) {
    if (data.size() > max_size) return false;
    auto temp = file;
    temp += L".tmp." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetTickCount64());
    const auto handle = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    const bool written = WriteFile(handle, data.data(), DWORD(data.size()), &n, nullptr) &&
                         n == data.size() && FlushFileBuffers(handle);
    CloseHandle(handle);
    if (written && MoveFileExW(temp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return true;
    DeleteFileW(temp.c_str());
    return false;
}
} // namespace

bool TagProfile::load(StoredTags& out, int& next_id) const try {
    const auto file = profile(account, server);
    Snapshot data;
    if (file.empty() || !read(file, data)) return false;
    out.swap(data.tags);
    next_id = data.next;
    return true;
} catch (const std::exception&) { return false; }

bool TagProfile::save(StoredTags tags, int next_id) const try {
    const auto file = profile(account, server);
    for (auto& t : tags) std::sort(t.extensions.begin(), t.extensions.end());
    if (file.empty() || !valid(tags, next_id)) return false;
    fs::create_directories(file.parent_path());
    // Serialize the read-check-replace sequence across Relay instances.
    auto lock = file;
    lock += L".lock";
    const auto raw = CreateFileW(lock.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW,
                                 FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (raw == INVALID_HANDLE_VALUE) return false;
    Handle guard(raw, CloseHandle);
    Snapshot old;
    if (!read(file, old) || next_id > old.next) return false;
    std::set<int> current;
    for (const auto& t : old.tags) current.insert(t.id);
    json rows = json::array();
    for (const auto& t : tags) {
        // A completed upload may still target a deleted tag by its old ID.
        if (t.id > old.next && !current.contains(t.id)) return false;
        rows.push_back({{"id", t.id}, {"name", t.name}, {"icon", t.icon}, {"mask", t.mask},
                        {"extensions", t.extensions}, {"files", t.files}});
    }
    json doc{{"version", 1}, {"next_id", next_id}, {"tags", std::move(rows)}};
    const auto sum = digest(file.stem().string() + doc.dump());
    if (sum.empty()) return false;
    doc["checksum"] = sum;
    return replace(file, doc.dump());
} catch (const std::exception&) { return false; }

bool load_tags(const std::string& account, StoredTags& out, int& next_id) {
    return TagProfile{account, server_address()}.load(out, next_id);
}

bool save_tags(const std::string& account, const StoredTags& tags, int next_id) {
    return TagProfile{account, server_address()}.save(tags, next_id);
}
} // namespace orgcat
