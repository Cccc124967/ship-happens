#include "app_data_dir.h"
#include "fs_api.h"
#include "login_memory.h"
#include "file_cleanup.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "http_client.h"
#include "transfer_io.h"
#include "json.hpp"
#include "music_source.h"
#include "pdf_source.h"
#include "video_source.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commdlg.h>
#include "server_config.h"
#include "transfer_checkpoint.h"
#include "upload_path.h"
#include "upload_history.h"

#pragma comment(lib, "comdlg32.lib")

namespace fs_api {
namespace {

using nlohmann::json;

std::mutex g_mu;
http::Client g_http;
std::string g_base = station::server_config::load();
std::string g_token;
std::string g_user;
std::string g_last_error;
std::vector<FileEntry> g_files;
std::unordered_map<std::string, FileEntry> g_public_files;
std::string g_next_cursor;
bool g_logged_in = false;
std::atomic<std::uint64_t> g_session_generation = 0;

std::string row_label(const FileEntry& file) {
    return file.name + "  ·  " + file.size_text;
}

FileEntry find_legacy_row(const std::string& row) {
    std::lock_guard<std::mutex> lock(g_mu);
    for (const auto& file : g_files) {
        if (row_label(file) == row) return file;
    }
    return {};
}

std::string error_message(const std::string& body) {
    if (body.empty()) return {};
    try {
        auto j = json::parse(body);
        if (j.empty()) return {};
        if (j.contains("error") && j["error"].is_object() && j["error"].contains("message") &&
            j["error"]["message"].is_string()) {
            return j["error"]["message"].get<std::string>();
        }
    } catch (const std::exception&) {
        // 不是 JSON，退回原文。
    }
    return body.size() > 200 ? body.substr(0, 200) : body;
}

std::string cookie_token(const std::string& set_cookie) {
    const std::string key = "transit_session=";
    const auto pos = set_cookie.find(key);
    if (pos == std::string::npos) return {};
    const auto begin = pos + key.size();
    const auto end = set_cookie.find(';', begin);
    return set_cookie.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
}

std::string human_size(long long bytes) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double value = static_cast<double>(bytes);
    int unit = 0;
    while (value >= 1024.0 && unit < 4) {
        value /= 1024.0;
        ++unit;
    }
    char buffer[64];
    if (unit == 0) {
        std::snprintf(buffer, sizeof(buffer), "%lld B", bytes);
    } else {
        std::snprintf(buffer, sizeof(buffer), "%.1f %s", value, units[unit]);
    }
    return buffer;
}

// 调用方须已持有 g_mu。
http::Response call_locked(const std::string& method, const std::string& path, const std::string& body = {},
                           http::Headers extra = {}, const http::Download* download = nullptr) {
    if (!g_http.ready() || g_http.base_url() != g_base) {
        g_http.configure(g_base);
    }
    // 后端 httpapi.allowRequest 对「带 Cookie 的写请求」强制 Origin == public_origin
    // （CSRF 防护）。桌面客户端走 Bearer 更干净：token() 优先读 Authorization，
    // cookieAuth 因此为 false，不带 Origin 也能通过。
    if (!g_token.empty()) {
        extra.push_back(http::Header{"Authorization", "Bearer " + g_token});
    }
    return g_http.request(method, path, body, extra, download, nullptr, http::Client::Redirects::Reject);
}

// Earlier versions persisted a bearer even when the user never opted in.
// Retire that cache without reading it or migrating it into login memory.
void discard_legacy_session() {
    const auto dir = station::server_config::directory();
    if (!dir.empty()) DeleteFileW((dir/L"session.json").c_str());
}

// Invalidate even a same-account re-login that happens to reuse a token.
void reset_login_locked() {
    ++g_session_generation;
    g_token.clear();
    g_user.clear();
    g_logged_in = false;
    g_files.clear();
    g_public_files.clear();
    g_next_cursor.clear();
}

}  // namespace


void set_base_url(const std::string& url) {
    std::lock_guard<std::mutex> lock(g_mu);
    auto next = station::server_config::normalize(url);
    if (next == g_base) return;
    g_base = std::move(next);
    reset_login_locked();
}

std::string save_server_url(const std::string& url) {
    auto next = station::server_config::normalize(url);
    http::Client check;
    if (next.empty() || !check.configure(next)) return "请填写有效的服务器地址，例如 https://files.example.org";
    std::lock_guard lock(g_mu);
    if (g_logged_in) return "请先退出登录再切换服务器";
    if (!station::server_config::save(next)) return "无法保存服务器配置，请检查本机应用数据目录";
    if (next != g_base) {
        reset_login_locked();
        discard_legacy_session();
        g_base = std::move(next);
    }
    return {};
}

std::string base_url() {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_base;
}

static PingResult ping_result(const http::Response& res) {
    if (!res.transport_ok()) return {false, "连接失败：" + res.error};
    if (res.status == 401) return {true, "服务器在线（未登录）"};
    if (res.status == 200) return {true, "服务器在线"};
    return {false, "服务器响应 HTTP " + std::to_string(res.status)};
}

PingResult ping() {
    // 登录可以和匿名探测同时进行，网络等待不占用会话锁。
    http::Client client;
    if (!client.configure(base_url())) return {false, "请在登录页设置服务器地址"};
    return ping_result(client.request("GET", "/api/v1/me", {}, {}, nullptr, nullptr, http::Client::Redirects::Reject));
}

static std::string login_locked(const std::string& username, const std::string& password,const std::string& expected_server) {
    if (g_base.empty()) return "请先设置服务器地址";
    if (!expected_server.empty() && g_base!=expected_server) return "服务器已切换，请重新填写登录信息";
    if (username.empty()) return "请填写账号";

    reset_login_locked();
    json body{{"username", username}, {"password", password}};
    auto res = call_locked("POST", "/api/v1/login", body.dump(),
                           {http::Header{"Content-Type", "application/json"}});
    if (!res.transport_ok()) return "连接失败：" + res.error;

    if (res.status != 200) {
        if (res.status == 401) return "登录失败：账号或密码不正确";
        if (res.status == 429) return "尝试太频繁了，等几分钟再试";
        const auto message = error_message(res.body);
        if (message.find("too many requests") != std::string::npos ||
            message.find("Too Many Requests") != std::string::npos) {
            return "尝试太频繁了，等几分钟再试";
        }
        return message.empty() ? ("登录失败：HTTP " + std::to_string(res.status)) : ("登录失败：" + message);
    }

    const auto payload = json::parse(res.body, nullptr, false);
    if (payload.contains("token") && payload["token"].is_string()) g_token = payload["token"].get<std::string>();
    if (g_token.empty()) g_token = cookie_token(res.header("Set-Cookie"));
    if (g_token.empty()) return "登录响应里没有会话凭据";
    g_logged_in = true;

    auto me = call_locked("GET", "/api/v1/me");
    if (me.transport_ok() && me.status == 200) {
        try {
            auto j = json::parse(me.body);
            if (j.contains("username") && j["username"].is_string()) g_user = j["username"].get<std::string>();
        } catch (const std::exception&) {
        }
    }
    if (g_user.empty()) g_user = username;
    g_last_error.clear();
    return {};
}

std::string login(const std::string& username, const std::string& password,const std::string& expected_server) {
    std::lock_guard lock(g_mu);
    return login_locked(username,password,expected_server);
}

std::string login(const station::login_memory::Form& form,std::string& warning) {
    std::lock_guard lock(g_mu);
    if (form.server.empty()) return "请先设置服务器地址";
    auto error=login_locked(form.account,form.password,form.server);
    if (!error.empty()) return error;
    if (!form.save(g_user,g_token)) warning="已登录，但无法保存登录选项，请检查本机应用数据目录";
    return {};
}

std::string submit_account(AccountAction action, const std::string& username,
                           const std::string& code, const std::string& password, std::string* warning) {
    const bool signup = action == AccountAction::Register;
    const auto length = [](const std::string& text) {
        return std::count_if(text.begin(), text.end(), [](unsigned char c) { return (c & 0xc0) != 0x80; });
    };
    if (username.empty()) return "请填写账号";
    if (signup && (length(username) < 3 || length(username) > 32)) return "账号需要 3 至 32 个字符";
    if (code.empty()) return signup ? "请填写邀请码" : "请填写重置码";
    if (length(password) < 12) return "密码至少需要 12 个字符";

    json body{{"username", username}, {signup ? "invite_code" : "reset_code", code},
              {signup ? "password" : "new_password", password}};
    http::Client client;
    if (!client.configure(base_url())) return "请先设置服务器地址";
    const auto res = client.request("POST", signup ? "/api/v1/register" : "/api/v1/password/reset",
                                    body.dump(), {http::Header{"Content-Type", "application/json"}},
                                    nullptr, nullptr, http::Client::Redirects::Reject);
    if (!res.transport_ok()) return "网络失败：" + res.error;
    if (res.status >= 200 && res.status < 300) {
        if (!signup && !station::login_memory::forget_password(client.base_url(),username) && warning)
            *warning="密码已重置，但未能清除本机保存的旧密码";
        return {};
    }
    if (res.status == 429) return "操作太频繁，请稍后再试";
    const auto message = error_message(res.body);
    return message.empty() ? "提交失败，HTTP " + std::to_string(res.status) : message;
}

std::string logout() {
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_token.empty()) {
        station::login_memory::forget_session(g_base,g_token);
        (void)call_locked("POST", "/api/v1/logout", "{}", {http::Header{"Content-Type", "application/json"}});
    }
    reset_login_locked();
    discard_legacy_session();
    return {};
}

bool logged_in() {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_logged_in;
}

std::string current_user() {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_user;
}

RestoredSession restore_session() {
    std::lock_guard<std::mutex> lock(g_mu);
    discard_legacy_session();
    auto saved=station::login_memory::saved_session(g_base);
    if (saved.token.empty() || saved.user.empty()) return {};
    reset_login_locked();
    // A revoked or expired session requires an interactive login. Never
    // silently POST a password or replace an administrator's newer session.
    auto res=call_locked("GET","/api/v1/me",{},{{"Authorization","Bearer "+saved.token}});
    if (!res.transport_ok() || (res.status!=200 && res.status!=401 && res.status!=403))
        return {{},ping_result(res).online};
    const auto me=json::parse(res.body,nullptr,false);
    if (res.status!=200 || !me.is_object() || !me.contains("username") || me["username"]!=saved.user) {
        station::login_memory::forget_session(g_base,saved.token);
        return {{},true,true};
    }
    g_user=std::move(saved.user);
    g_token=std::move(saved.token);
    g_logged_in = true;
    return {g_user, true};
}

static std::string optional_text(const json& item, const char* key) {
    const auto it = item.find(key);
    return it != item.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

namespace {
std::string url_part(const std::string& value);

long long seconds(const json& item, const char* key) {
    auto it = item.find(key);
    return it == item.end() || it->is_null() ? 0 : it->get<long long>();
}

FileEntry file_entry(const json& item) {
    FileEntry file{item.at("id").get<std::string>(), item.value("name", std::string("（未命名）")),
                   human_size(item.value("size", 0LL)), optional_text(item, "content_type")};
    file.folder_id = optional_text(item, "folder_id");
    if (file.folder_id == "root") file.folder_id.clear();
    file.size_bytes = item.value("size", 0LL);
    file.created_at = seconds(item, "created_at");
    file.updated_at = seconds(item, "updated_at");
    file.expires_at = seconds(item, "expires_at");
    file.downloads = item.value("downloads", 0LL);
    file.shares = item.value("shares", 0LL);
    file.persistent = optional_text(item, "retention") == "persistent";
    file.is_public = item.value("public", false);
    file.anonymous = file.is_public && item.contains("public_anonymous") && item["public_anonymous"] == true;
    file.risk = optional_text(item, "risk");
    if (item.contains("risk") && !item["risk"].is_string()) file.risk = "unknown";
    if (!file.risk.empty()) {
        file.type.preview = station::ServerPreview::None;
        file.type.thumbnail = false;
    }
    return file;
}

bool valid_id(const std::string& id) {
    return !id.empty() && id != "." && id != "..";
}

std::string content_path(const FileEntry& file) {
    return (file.public_owner.empty() ? "files/" : "public/") + url_part(file.id) + "/content";
}

bool listed_locked(const FileEntry& file) {
    if (file.public_owner.empty()) return std::find(g_files.begin(), g_files.end(), file) != g_files.end();
    const auto it = g_public_files.find(file.id);
    return it != g_public_files.end() && it->second == file;
}

// Preserve the authenticated session across pages. In particular a slow
// thumbnail, folder or notice request must never hold the shared cache lock.
struct Session {
    http::Client client;
    std::string token, account;
    std::uint64_t generation;
    std::optional<upload_history::Index> history;
    Session() {
        std::lock_guard lock(g_mu);
        client.configure(g_base);
        generation = g_session_generation;
        account = g_user;
        if (g_logged_in) token = g_token;
    }
    bool current_locked() const {
        return !token.empty() && g_logged_in && generation == g_session_generation &&
               token == g_token && account == g_user && client.base_url() == g_base;
    }
    FileEntry parse_file(const json& item) {
        auto file = file_entry(item);
        if (!valid_id(file.id) || optional_text(item, "retention") != "temporary") return file;
        // An explicit server value, even null or an unknown tier, always wins.
        const auto it = item.find("upload_retention_seconds");
        if (it != item.end()) {
            if (it->is_number_unsigned()) {
                switch (it->get<std::uint64_t>()) {
                case 86400: file.upload_retention_days = 1; break;
                case 604800: file.upload_retention_days = 7; break;
                case 2592000: file.upload_retention_days = 30; break;
                }
            }
            return file;
        }
        if (file.size_bytes <= 0 || !item.at("size").is_number_unsigned()) return file;
        const auto key = upload_history::key(client.base_url(), account, file.id, file.size_bytes);
        if (key) {
            if (!history) history.emplace();
            file.upload_retention_days = history->lookup(*key);
        }
        return file;
    }
    void remember_upload(const std::string& id, std::uint64_t size, int days) const {
        if (!upload_history::temporary(days)) return;
        {
            std::lock_guard lock(g_mu);
            if (!current_locked()) return;
        }
        const auto key = upload_history::key(client.base_url(), account, id, size);
        if (key) upload_history::record(*key, days);
    }
    std::string send(http::Response& response, const std::string& method, const std::string& path,
                     const json& input = nullptr, const http::Download* sink = nullptr) {
        http::Headers headers;
        if (!input.is_null()) headers.push_back({"Content-Type","application/json"});
        return send_raw(response, method, path, input.is_null() ? std::string{} : input.dump(),
                        std::move(headers), sink);
    }
    std::string send_raw(http::Response& response, const std::string& method, const std::string& path,
                         const std::string& body, http::Headers headers, const http::Download* sink,
                         const http::Transfer* upload = nullptr,
                         http::Client::Redirects redirects = http::Client::Redirects::Reject) {
        {
            std::lock_guard lock(g_mu);
            if (!current_locked()) return "请先登录";
        }
        headers.push_back({"Authorization","Bearer " + token});
        response = client.request(method, "/api/v1/" + path, body, headers, sink, upload, redirects);
        {
            std::lock_guard lock(g_mu);
            if (!current_locked()) return "登录会话已切换";
            if (response.status == 401) {
                station::login_memory::forget_session(g_base,g_token);
                g_logged_in = false;
                return "登录会话已失效，请重新登录";
            }
        }
        if (!response.transport_ok()) return "连接失败：" + response.error;
        if (response.status == 200 || response.status == 201 || response.status == 204 ||
            (response.status == 206 && sink && sink->resume)) return {};
        if (response.status == 429) return "请求过于频繁，请稍后再试";
        const auto message = error_message(response.body);
        return message.empty() ? "请求失败：HTTP " + std::to_string(response.status) : message;
    }
    std::string write(const std::string& method, const std::string& path, const json& body = nullptr) {
        http::Response response;
        return send(response,method,path,body);
    }
    template<class Visit>
    std::string pages(const std::string& path, Visit visit, std::string* first_cursor = nullptr,
                      const std::function<bool()>& before_page = {}) {
        // A cleanup preview can outlive its read snapshot. Reopen on confirmation.
        struct EndRead {
            std::optional<upload_history::Index>& history;
            ~EndRead() { history.reset(); }
        } end_read{history};
        std::string cursor;
        std::unordered_set<std::string> seen;
        do {
            if (before_page && !before_page()) return "已停止读取文件";
            http::Response response;
            const auto separator = path.find('?') == path.npos ? "?cursor=" : "&cursor=";
            const auto error = send(response, "GET", path + (cursor.empty() ? "" : separator + url_part(cursor)));
            if (!error.empty()) return error;
            try {
                const auto data = json::parse(response.body);
                const auto& items = data.at("items");
                if (!items.is_array()) return "列表格式无效";
                for (const auto& item : items) visit(item);
                const auto next = data.find("next_cursor");
                if (next == data.end() || next->is_null()) return {};
                cursor = next->get<std::string>();
                if (cursor.empty() || !seen.insert(cursor).second) return "列表分页游标无效";
                if (first_cursor) {
                    *first_cursor = cursor;
                    return {};
                }
            } catch (const json::exception&) { return "服务器返回的列表格式无效"; }
        } while (!cursor.empty());
        return {};
    }
};

template<class T, class Parse>
std::string fetch(const std::string& path, std::vector<T>& out, Parse parse) {
    std::vector<T> result;
    auto error = Session{}.pages(path,[&](const json& item) { result.push_back(parse(item)); });
    if (error.empty()) out = std::move(result);
    return error;
}

} // namespace

std::string refresh_files(std::vector<FileEntry>* all) {
    Session session;
    std::vector<FileEntry> files;
    std::string next;
    auto error = session.pages("files?limit=100", [&](const json& item) {
        files.push_back(session.parse_file(item));
    }, all ? nullptr : &next);
    std::lock_guard lock(g_mu);
    if (!session.current_locked()) return error.empty() ? "登录会话已切换" : error;
    if (error.empty()) {
        if (all) *all = files;
        g_files.swap(files);
        g_next_cursor = std::move(next);
    }
    g_last_error = error;
    return error;
}

std::string list_folders(std::vector<Folder>& folders) {
    Session session;
    std::vector<Folder> result;
    std::unordered_set<std::string> visited{"root"};
    // The API returns direct children only. Traverse iteratively, retaining
    // each parent id for every continuation page, including empty branches.
    for (size_t i = 0; i <= result.size(); ++i) {
        const std::string parent = i == 0 ? "root" : result[i-1].id;
        auto error = session.pages("folders?parent_id=" + url_part(parent) + "&limit=100",[&](const json& item) {
            auto id = item.at("id").get<std::string>();
            if (!valid_id(id) || !visited.insert(id).second) return;
            result.push_back({std::move(id), item.at("name").get<std::string>(),
                              parent == "root" ? "" : parent, seconds(item,"created_at")});
        });
        if (!error.empty()) return error;
    }
    folders = std::move(result);
    return {};
}

std::string list_public_files(std::vector<FileEntry>& files) {
    Session session;
    std::vector<FileEntry> rows;
    std::unordered_map<std::string, FileEntry> index;
    bool invalid = false;
    auto error = session.pages("public?limit=100", [&](const json& item) {
        // PublicFile has no private folder, retention tier or share count.
        // Do not consult the signed-in user's local upload history here.
        auto file = file_entry(item);
        // Never copy an owner disclosed by a faulty anonymous response into
        // the catalog, preview keys or persisted downloads.
        file.anonymous = item.value("anonymous", false);
        file.public_owner = file.anonymous ? anonymous_publisher : optional_text(item, "owner");
        file.published_at = seconds(item, "published_at");
        file.created_at = file.published_at;
        file.folder_id.clear();
        file.shares = 0;
        file.is_public = true;
        file.persistent = !file.expires_at;
        file.type.thumbnail = false; // The /thumb endpoint is owner-only.
        if (!valid_id(file.id) || file.public_owner.find_first_not_of(" \t\n\r") == file.public_owner.npos ||
            file.public_owner.find('\0') != file.public_owner.npos || file.published_at <= 0 ||
            file.size_bytes <= 0 || !index.emplace(file.id, file).second) {
            invalid = true;
            return;
        }
        rows.push_back(std::move(file));
    });
    if (!error.empty()) return error;
    if (invalid) return "公开文件信息无效，请刷新后重试";
    std::lock_guard lock(g_mu);
    if (!session.current_locked()) return "登录会话已切换";
    g_public_files.swap(index);
    files = std::move(rows);
    return {};
}

std::string create_folder(const std::string& name, const std::string& parent_id) {
    if (!valid_folder_name(name)) return "文件夹名称无效";
    return Session{}.write("POST","folders",{{"parent_id",parent_id.empty() ? "root" : parent_id},
                                              {"paths",json::array({json::array({name})})}});
}

FolderSession::FolderSession() {
    std::lock_guard lock(g_mu);
    if (g_logged_in) generation = g_session_generation;
}

bool FolderSession::current() const {
    std::lock_guard lock(g_mu);
    return generation && generation == g_session_generation && g_logged_in && !g_token.empty();
}

std::string FolderSession::prepare(const std::string& parent_id, const std::vector<std::string>& paths,
                                   std::map<std::string,std::string>& ids, std::vector<Folder>& folders,
                                   std::stop_token cancel) const {
    Session session;
    if (!generation || generation != session.generation || session.token.empty()) return "请重新登录";
    const auto valid_folder_id = [](const std::string& id) {
        return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == id.npos;
    };
    const std::string base = parent_id == "root" ? "" : parent_id;
    if (!base.empty() && !valid_folder_id(base)) return "目标文件夹无效，请刷新后重试";
    if (paths.empty()) return "没有可创建的文件夹";

    // Validate the whole local tree before the first write. Each prefix has
    // already been checked as its own path, including empty directories.
    std::map<std::string,std::string> mapping;
    std::vector<const std::string*> ordered;
    for (const auto& path : paths) {
        if (cancel.stop_requested()) return "已取消";
        const auto split = path.rfind('/');
        const auto leaf = split == path.npos ? 0 : split + 1;
        if (!valid_folder_name(std::string_view(path).substr(leaf)) ||
            (leaf && !mapping.contains(path.substr(0, split)))) return "文件夹路径无效或缺少上级目录";
        if (std::count(path.begin(), path.end(), '/') >= (base.empty() ? 64 : 63))
            return "文件夹层级不能超过 64 层";
        if (mapping.try_emplace(path).second) ordered.push_back(&path);
    }

    // CreatePaths atomically creates or reuses an exact path under the
    // specified base. Batches may overlap in their prefixes and can be
    // retried safely. Do not expose a partial mapping to the upload queue.
    std::vector<Folder> resolved;
    resolved.reserve(ordered.size());
    std::unordered_set<std::string> seen{base};
    while (resolved.size() < ordered.size()) {
        if (cancel.stop_requested()) return "已取消";
        json body{{"parent_id", base.empty() ? "root" : base}, {"paths",json::array()}};
        auto& batch = body["paths"];
        auto bytes = body.dump().size();
        while (batch.size() < 100 && resolved.size() + batch.size() < ordered.size()) {
            const auto& path = *ordered[resolved.size() + batch.size()];
            auto parts = json::array();
            std::size_t start = 0;
            for (;;) {
                const auto next = path.find('/', start);
                parts.push_back(path.substr(start, next - start));
                if (next == path.npos) break;
                start = next + 1;
            }
            // Count the actual encoded UTF-8 JSON, including escaping.
            const auto extra = parts.dump().size() + (batch.empty() ? 0 : 1);
            if (bytes + extra > 64 * 1024) break;
            bytes += extra;
            batch.push_back(std::move(parts));
        }
        if (batch.empty()) return "文件夹路径过长";
        if (cancel.stop_requested()) return "已取消";
        http::Response response;
        auto error = session.send(response, "POST", "folders", body);
        if (cancel.stop_requested()) return "已取消";
        if (!error.empty()) return "创建文件夹失败：" + error;
        const auto data = json::parse(response.body, nullptr, false);
        constexpr auto mismatch = "服务器返回的文件夹信息不一致，已停止上传";
        if (response.status != 200 || !data.contains("items") || !data["items"].is_array() ||
            data["items"].size() != batch.size()) return mismatch;
        for (const auto& item : data["items"]) {
            const auto& path = *ordered[resolved.size()];
            const auto split = path.rfind('/');
            const auto& parent = split == path.npos ? base : mapping.at(path.substr(0,split));
            const auto id = optional_text(item,"id");
            const auto name = optional_text(item,"name");
            auto actual = optional_text(item,"parent_id");
            if (actual == "root") actual.clear();
            if (!valid_folder_id(id) || !seen.insert(id).second ||
                name != path.substr(split == path.npos ? 0 : split + 1) || actual != parent ||
                (item.contains("parent_id") && !item["parent_id"].is_string()) ||
                (item.contains("created_at") && !item["created_at"].is_number_integer())) return mismatch;
            mapping.at(path) = id;
            resolved.push_back({id, name, parent, seconds(item,"created_at")});
        }
    }
    if (cancel.stop_requested()) return "已取消";
    if (!current()) return "登录会话已切换，请重新选择上传目录";
    ids = std::move(mapping);
    folders = std::move(resolved);
    return {};
}

std::string quota(Quota& result) {
    http::Response response;
    auto error = Session{}.send(response,"GET","me");
    if (!error.empty()) return error;
    try {
        const auto user = json::parse(response.body);
        result = {user.at("quota_bytes").get<long long>(),user.at("used_bytes").get<long long>(),
                  user.value("unread_notices",0LL),user.value("thumbnails",false)};
        return {};
    } catch (const json::exception&) { return "服务器未返回有效的配额信息"; }
}

std::string list_notices(std::vector<Notice>& notices) {
    return fetch("notices?limit=100",notices,[](const json& j) {
        return Notice{j.at("id").get<long long>(),seconds(j,"at"),seconds(j,"read_at"),
                      j.at("message").get<std::string>()};
    });
}

std::string read_notice(long long id) {
    if (id < 0) return "通知编号无效";
    return Session{}.write("POST",id ? "notices/"+std::to_string(id)+"/read" : "notices/read-all");
}

// Only a missing/null expiry denotes a legacy permanent clip. Reject malformed
// timestamps instead of displaying the corresponding text as permanent.
static long long clip_time(const json& item, const char* key) {
    const auto it = item.find(key);
    if (it == item.end() || it->is_null()) return 0;
    if (!it->is_number_unsigned() || *it == 0 || *it > 253402300799ULL) return -1;
    return it->get<long long>();
}

std::string list_clips(std::vector<Clip>& clips) {
    std::vector<Clip> result;
    const auto error = fetch("clipboard?limit=100",result,[](const json& j) {
        return Clip{j.at("id").get<std::string>(),j.at("content").get<std::string>(),
                    seconds(j,"created_at"),clip_time(j,"expires_at")};
    });
    if (!error.empty()) return error;
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    if (std::any_of(result.begin(),result.end(),[](const Clip& item) { return item.expires_at < 0; }))
        return "剪贴板到期时间无效";
    std::erase_if(result,[now](const Clip& item) { return item.expires_at && item.expires_at <= now; });
    clips = std::move(result);
    return {};
}

std::string add_clip(const std::string& content, station::UploadRetention retention) {
    if (content.size()>8192 || content.find('\0')!=content.npos ||
        content.find_first_not_of(" \r\n\t\f\v")==content.npos) return "请输入 1 至 8192 字节的有效文本";
    const int days = station::retention_days(retention);
    if (days < 0) return "请选择剪贴板保存时间";
    Session session;
    json body{{"content",content}};
    if (days) {
        // A legacy handler may ignore retention and persist the text forever.
        // Probe on this session for each write, with no redirected or fallback POST.
        http::Response limits;
        const auto error = session.send_raw(limits,"GET","limits",{},{},nullptr,nullptr,
                                            http::Client::Redirects::Reject);
        constexpr auto unsupported = "当前服务端不支持剪贴板限时保存，文本未发送";
        if (limits.status == 404 || limits.status == 405 || limits.status == 501) return unsupported;
        if (!error.empty()) return "无法确认剪贴板保存时间，文本未发送：" + error;
        const auto data = json::parse(limits.body,nullptr,false);
        if (limits.status != 200 || !data.contains("clipboard_retention") ||
            !data["clipboard_retention"].is_boolean() || !data["clipboard_retention"].get<bool>())
            return unsupported;
        body["retention"] = "temporary";
        body["expires_in"] = std::to_string(days * 24) + "h";
    }
    http::Response response;
    const auto error = session.send_raw(response,"POST","clipboard",body.dump(),
        {{"Content-Type","application/json"}},nullptr,nullptr,http::Client::Redirects::Reject);
    if (!error.empty() || !days) return error;
    const auto receipt = json::parse(response.body,nullptr,false);
    const auto created = clip_time(receipt,"created_at");
    if (response.status != 201 || !valid_id(optional_text(receipt,"id")) ||
        optional_text(receipt,"content") != content || created <= 0 ||
        clip_time(receipt,"expires_at") != created + days * 86400LL)
        return "无法确认剪贴板保存时间，请先刷新核对";
    return {};
}

std::string remove_clip(const std::string& id) {
    if (!valid_id(id)) return "剪贴板记录无效";
    return Session{}.write("DELETE","clipboard/"+url_part(id));
}

std::string list_shares(std::vector<Share>& shares) {
    return fetch("shares",shares,[](const json& j) {
        return Share{j.at("id").get<long long>(),seconds(j,"created_at"),seconds(j,"expires_at"),
                     j.value("downloads",0LL),j.at("url").get<std::string>(),
                     j.at("file_id").get<std::string>(),optional_text(j,"file_name"),j.value("requires_code",false)};
    });
}

std::string revoke_share(long long id) {
    if (id<=0) return "分享编号无效";
    return Session{}.write("DELETE","shares/"+std::to_string(id));
}

std::string set_retention(const FileEntry& file, bool persistent) {
    if (!file.public_owner.empty()) return "请从个人文件管理保留时间";
    if (!valid_id(file.id)) return "无效的文件标识";
    return Session{}.write("PATCH","files/"+url_part(file.id),{{"retention",persistent ? "persistent" : "temporary"}});
}

std::string set_public(const FileEntry& file, bool publish, bool anonymous) {
    if (!file.public_owner.empty()) return "请从个人文件管理公开状态";
    if (!valid_id(file.id)) return "无效的文件标识";
    const auto path = "files/" + url_part(file.id) + "/public";
    if (!publish || !anonymous) return Session{}.write(publish ? "PUT" : "DELETE", path);

    // A legacy server could ignore a field in a normal publish request.
    // Keep the endpoint distinct, including across HTTP 307/308 redirects.
    http::Response response;
    const auto error = Session{}.send_raw(response, "PUT", path + "/anonymous", {}, {}, nullptr, nullptr,
                                          http::Client::Redirects::Reject);
    if (response.status == 404 || response.status == 405 || response.status == 501)
        return "当前服务端不支持匿名发布，未尝试实名发布";
    if (response.status == 401 || response.status == 429 ||
        (!response.status && response.transport_ok())) return error;
    constexpr auto uncertain = "无法确认匿名发布，请检查公开状态";
    if (!error.empty() || response.status != 200) return uncertain;
    const auto receipt = json::parse(response.body, nullptr, false);
    if (optional_text(receipt, "id") != file.id || !receipt.contains("anonymous") ||
        receipt["anonymous"] != true) return uncertain;
    const auto owner = receipt.find("owner");
    if (owner != receipt.end() && !owner->is_null() && *owner != "" && *owner != anonymous_publisher)
        return uncertain;
    return {};
}

std::vector<std::string> file_rows() {
    std::lock_guard<std::mutex> lock(g_mu);
    std::vector<std::string> rows;
    rows.reserve(g_files.size());
    for (const auto& file : g_files) rows.push_back(row_label(file));
    return rows;
}

std::vector<FileEntry> file_entries() {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_files;
}

std::string last_error() {
    std::lock_guard<std::mutex> lock(g_mu);
    return g_last_error;
}

std::string transfer_checkpoint(const UploadResume& resume) {
    const auto copy = resume.checkpoint.load();
    return copy ? *copy : std::string{};
}

std::string transfer_checkpoint(const DownloadResume& resume) {
    const auto copy = resume.checkpoint.load();
    return copy ? *copy : std::string{};
}

// ---- 分块上传状态机 ----
namespace {
constexpr std::uint64_t kChunkSize = 1024 * 1024;  // 1 MiB

// Each worker drives its own state machine, including the original login and
// server. Session checks the shared credentials before and after each request;
// neither file I/O nor bandwidth waits can hold the account mutex.
struct UploadState {
    std::optional<Session> session;
    std::ifstream stream;
    std::string id, status;
    std::uint64_t size = 0, offset = 0;
    int days = 0;

    void finish(std::string message) {
        if (stream.is_open()) stream.close();
        session.reset();
        status = std::move(message);
    }
};
thread_local UploadState current_upload;

std::string locate_upload_id(const std::string& location) {
    if (location.empty()) return {};
    const auto slash = location.find_last_of('/');
    return slash == std::string::npos ? location : location.substr(slash + 1);
}

std::string create_upload(Session& session, std::string& id, const std::filesystem::path& source,
                          const std::string& folder, int days, std::uint64_t size,
                          bool* capacity_limited = nullptr) {
    const auto name = source.filename().u8string();
    json body{{"name", std::string(name.begin(), name.end())}, {"size", size},
              {"retention", days ? "temporary" : "persistent"}};
    if (days) body["expires_in"] = std::to_string(days * 24) + "h";
    if (!folder.empty()) body["folder_id"] = folder;
    http::Response res;
    auto error = session.send(res, "POST", "uploads", body);
    id.clear();
    if (capacity_limited && res.transport_ok() && res.status == 429) {
        const auto failure = json::parse(res.body, nullptr, false);
        if (failure.contains("error") && optional_text(failure["error"], "code") == "upload_concurrency")
            *capacity_limited = true;
    }
    if (res.status == 201 || res.status == 200) {
        const auto data = json::parse(res.body, nullptr, false);
        const auto body_id = optional_text(data, "id");
        const auto location = locate_upload_id(res.header("Location"));
        id = location.empty() ? body_id : location;
        if (!valid_id(id)) id.clear();
        // HEAD only reports length and offset. Never retain a session for
        // retry if the requested folder was ignored or cannot be verified.
        auto actual = optional_text(data, "folder_id");
        if (actual == "root") actual.clear();
        if ((!location.empty() && !body_id.empty() && location != body_id) ||
            (data.contains("folder_id") && !data["folder_id"].is_string()) ||
            (folder == "root" ? !actual.empty() : actual != folder)) {
            id.clear();
            if (error.empty()) return "服务器未确认上传目录，已停止上传";
        }
    }
    if (!error.empty()) return "创建上传失败：" + error;
    if (res.status != 201 && res.status != 200) return "创建上传失败：HTTP " + std::to_string(res.status);
    if (id.empty()) return "服务器没有返回上传会话 id";
    return {};
}

std::string patch_upload(Session& session, const std::string& id, std::uint64_t offset, std::uint64_t size,
                         int days, const std::string& chunk, const http::Transfer* transfer, http::Response& res,
                         bool* confirmed = nullptr) {
    std::optional<http::Transfer> progress;
    if (transfer) {
        progress.emplace(*transfer);
        progress->offset = offset;
        progress->size = size;
    }
    auto error = session.send_raw(res, "PATCH", "uploads/" + url_part(id), chunk,
                                  {{"Content-Type", "application/offset+octet-stream"},
                                   {"Upload-Offset", std::to_string(offset)}},
                                  nullptr, progress ? &*progress : nullptr);
    if (!error.empty()) return "上传失败：" + error;
    if (res.status != 204 && res.status != 200) return "上传失败：HTTP " + std::to_string(res.status);
    const auto reported = res.header("Upload-Offset");
    if (!reported.empty() && reported != std::to_string(offset + chunk.size()))
        return "上传偏移不一致，请重新上传";
    if (offset + chunk.size() == size && res.header("X-File-Id") == id) {
        if (confirmed) *confirmed = true;
        session.remember_upload(id, size, days);
    }
    return {};
}
}  // namespace

bool upload_begin(const std::string& path, const std::string& folder_id, station::UploadRetention retention) {
    auto& job = current_upload;
    job.finish({});
    job.size = job.offset = 0;
    auto fail = [&](std::string message) { job.finish(std::move(message)); return false; };
    // Upload durations use Go hours. A persistent upload must omit expires_in entirely.
    const int days = station::retention_days(retention);
    if (days < 0) return fail("上传保存时间无效");

    const auto source = std::filesystem::u8path(path);
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(source, ec);
    if (ec) return fail("无法读取文件");
    if (!std::filesystem::is_regular_file(status)) return fail("仅支持普通文件，请移除文件夹或链接后重试");
    const auto size = std::filesystem::file_size(source, ec);
    if (ec) return fail("无法读取文件大小");
    if (!size) return fail("不能上传空文件");

    job.stream.open(source, std::ios::binary);
    if (!job.stream.is_open()) return fail("无法打开文件");
    job.size = size;
    job.days = days;

    job.session.emplace();
    auto error = create_upload(*job.session, job.id, source, folder_id, days, size);
    if (!error.empty()) return fail(std::move(error));

    job.status = "上传中…";
    return true;
}

bool upload_done() {
    return !current_upload.session;
}

bool upload_succeeded() {
    return upload_done() && current_upload.size > 0 && current_upload.offset == current_upload.size;
}

float upload_progress() {
    const auto& job = current_upload;
    return job.size ? static_cast<float>(static_cast<double>(job.offset) / job.size) : 1.f;
}

std::string upload_step(const http::Transfer* transfer) {
    auto& job = current_upload;
    if (upload_done()) return job.status;
    auto finish = [&](std::string message) { job.finish(std::move(message)); return job.status; };
    if (transfer && transfer->cancel.stop_requested()) return finish("已取消");

    const auto maximum = transfer ? transfer->limit.chunk_size(kChunkSize) : kChunkSize;
    const auto take = std::min(job.size - job.offset, maximum);
    std::string chunk(static_cast<size_t>(take), '\0');
    if (!job.stream.read(chunk.data(), static_cast<std::streamsize>(take))) return finish("读取文件失败");

    http::Response res;
    auto error = patch_upload(*job.session, job.id, job.offset, job.size, job.days, chunk, transfer, res);
    if (!error.empty()) return finish(std::move(error));
    job.offset += take;
    if (job.offset == job.size) return finish("上传完成");
    return job.status;
}

std::string upload_status() {
    return current_upload.status;
}

namespace {
// A queued directory entry can wait a long time between confirmation and
// open. Also check the handle itself in case an ancestor was redirected
// between checking its attributes and opening the file.
bool matches_import_path(HANDLE file, const std::filesystem::path& path) {
    const auto count = GetFinalPathNameByHandleW(file, nullptr, 0, FILE_NAME_NORMALIZED);
    if (!count) return false;
    std::wstring actual(count, L'\0');
    const auto length = GetFinalPathNameByHandleW(file, actual.data(), count, FILE_NAME_NORMALIZED);
    if (!length || length >= count) return false;
    std::wstring_view normalized(actual.data(), length);
    if (normalized.starts_with(L"\\\\?\\")) normalized.remove_prefix(4);
    return normalized.size() == path.native().size() &&
           CompareStringOrdinal(normalized.data(), int(normalized.size()), path.c_str(),
                                int(path.native().size()), TRUE) == CSTR_EQUAL;
}

// Only this record survives a pause. One worker at a time borrows it. File
// handles are deliberately closed before returning so the user can edit or
// remove a paused file; the next worker must then reject the changed source.
struct UploadCheckpoint {
    Session session;
    std::filesystem::path path;
    std::string folder, id;
    int days = 0;
    station::UploadStamp source{};
    std::uint64_t attempted = 0;
    bool complete = false, confirmed = false;

    bool current() const {
        std::lock_guard lock(g_mu);
        return session.current_locked();
    }
};

json upload_record(const UploadCheckpoint& job) {
    const auto& s = job.source;
    json record{{"version", 1}, {"upload", job.id}, {"path", checkpoint::path_text(job.path)},
                {"folder", job.folder}, {"days", job.days}, {"attempted", job.attempted},
                {"complete", job.complete},
                {"source", {s.volume, s.index, s.size, s.created, s.written, s.changed}}};
    if (job.complete && job.confirmed) record["confirmed"] = true;
    return record;
}

bool upload_number(const std::string& text, std::uint64_t& value) {
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

std::string check_upload(UploadCheckpoint& job, std::uint64_t& offset, bool allow_restart) {
    job.confirmed = false;
    http::Response head;
    auto error = job.session.send(head, "HEAD", "uploads/" + url_part(job.id));
    if (!job.current()) return "登录会话已切换，上传已停止";
    if (head.transport_ok() && (head.status == 404 || head.status == 410)) {
        // The last PATCH can finalize the upload and remove its session
        // before its response arrives. A blind POST would duplicate the file.
        if (job.attempted == job.source.size) {
            http::Response file;
            error = job.session.send(file, "GET", "files/" + url_part(job.id));
            if (!job.current()) return "登录会话已切换，上传已停止";
            if (error.empty() && file.status == 200) {
                const auto data = json::parse(file.body, nullptr, false);
                if (optional_text(data, "id") != job.id || !data.contains("size") ||
                    !data["size"].is_number_unsigned() || data["size"].get<std::uint64_t>() != job.source.size)
                    return "服务器文件信息不一致，请刷新文件列表后核对";
                job.confirmed = true;
                job.session.remember_upload(job.id, job.source.size, job.days);
                offset = job.source.size;
                return {};
            }
            if (!file.transport_ok() || (file.status != 404 && file.status != 410))
                return "无法确认上传结果，请刷新文件列表后核对，避免重复上传";
        }
        if (!allow_restart) return "上传会话已失效，请重试";
        job.id.clear();
        job.attempted = offset = 0;
        return {};
    }
    if (!error.empty()) return "无法核对上传进度：" + error;
    std::uint64_t length = 0;
    if (!upload_number(head.header("Upload-Length"), length) || length != job.source.size)
        return "服务器上传长度不一致，请取消后重新上传";
    // The last PATCH might have committed just a prefix. A recovered server
    // can also roll back to an earlier offset. Never skip unsent bytes.
    if (!upload_number(head.header("Upload-Offset"), offset) || offset > job.attempted)
        return "服务器上传偏移异常，请取消后重新上传";
    return {};
}
} // namespace

bool restore_upload(UploadResume& resume, const std::string& data, const std::filesystem::path& path,
                    const std::string& folder, station::UploadRetention retention) {
    if (resume.state || data.empty() || data.size() > 256 * 1024) return false;
    try {
        if (!checkpoint::safe_path(std::filesystem::absolute(path))) return false;
        const auto record = json::parse(data);
        const auto& source = record.at("source");
        auto job = std::make_shared<UploadCheckpoint>();
        if (!job->current()) return false;
        job->path = path;
        job->folder = folder;
        job->days = station::retention_days(retention);
        job->id = record.at("upload").get<std::string>();
        job->attempted = record.at("attempted").get<std::uint64_t>();
        job->complete = record.at("complete").get<bool>();
        job->confirmed = record.value("confirmed", false);
        job->source = {source.at(0).get<DWORD>(), source.at(1).get<std::uint64_t>(),
                       source.at(2).get<std::uint64_t>(), source.at(3).get<LONGLONG>(),
                       source.at(4).get<LONGLONG>(), source.at(5).get<LONGLONG>()};
        // Require an exact round trip, including the caller's path and
        // options. The next worker still opens and checks the actual source
        // and asks the server for its committed offset before sending data.
        if (job->days < 0 || !job->source.size || job->source.size > INT64_MAX ||
            job->attempted > job->source.size || (job->complete && job->attempted != job->source.size) ||
            (job->id.empty() ? job->attempted != 0 : !valid_id(job->id)) ||
            job->id.size() > 4096 || job->id.find_first_of("/\\\r\n") != job->id.npos ||
            job->id.find('\0') != job->id.npos || upload_record(*job).dump() != record.dump()) return false;
        checkpoint::publish(resume, record);
        resume.state = std::move(job);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

std::string upload_resumable(const std::filesystem::path& path, const std::string& folder,
                             station::UploadRetention retention, UploadResume& resume, http::Transfer& transfer) {
    if (transfer.cancel.stop_requested()) return "已取消";
    const int days = station::retention_days(retention);
    if (days < 0) return "上传保存时间无效";
    auto job = std::static_pointer_cast<UploadCheckpoint>(resume.state);
    if (job) {
        if (!job->current()) return "登录会话已切换，上传已停止";
        if (job->path != path || job->folder != folder || job->days != days) return "上传任务不匹配";
        if (job->complete) return {};
    }

    // Snapshot and read the very same handle. Deny concurrent writes and
    // replacement while active, and never follow a last-component symlink.
    if (resume.directory_import && !checkpoint::safe_path(path))
        return "上传路径不可用或包含链接，请重新选择文件夹";
    const auto handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return "无法打开上传文件，请确认文件存在且未被占用";
    const std::unique_ptr<void, decltype(&CloseHandle)> close_file(handle, CloseHandle);
    if (resume.directory_import && !matches_import_path(handle, path))
        return "上传路径已发生变化，请重新选择文件夹";
    station::UploadStamp identity{};
    if (!read_upload_stamp(handle, identity))
        return "无法读取上传文件信息，请选择普通文件";
    if (resume.directory_import && resume.import_stamp && *resume.import_stamp != identity)
        return "源文件已更改或被替换，请取消后重新选择文件夹";
    if (!identity.size) return "不能上传空文件";
    if (!job) {
        job = std::make_shared<UploadCheckpoint>();
        if (!job->current()) return "请先登录";
        job->path = path;
        job->folder = folder;
        job->days = days;
        job->source = identity;
        resume.state = job;
        checkpoint::publish(resume, upload_record(*job));
    } else if (job->source != identity) {
        return "源文件已更改，请取消后重新上传";
    }

    std::uint64_t offset = 0;
    if (!job->id.empty()) {
        auto error = check_upload(*job, offset, true);
        checkpoint::publish(resume, upload_record(*job));
        if (!error.empty()) return error;
    }
    if (job->id.empty()) {
        if (transfer.cancel.stop_requested()) return "已取消";
        auto error = create_upload(job->session, job->id, path, folder, days, identity.size,
                                   &resume.capacity_limited);
        checkpoint::publish(resume, upload_record(*job));
        if (!error.empty()) return error;
    }
    bool reconciled = false;
    for (;;) {
        transfer.baseline(offset, identity.size);
        LARGE_INTEGER position{};
        position.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(handle, position, nullptr, FILE_BEGIN)) return "无法定位上传文件";
        while (offset < identity.size) {
            if (transfer.cancel.stop_requested()) return "已取消";
            const auto take = std::min(identity.size - offset, transfer.limit.chunk_size(kChunkSize));
            std::string chunk(static_cast<size_t>(take), '\0');
            DWORD count = 0;
            if (!ReadFile(handle, chunk.data(), static_cast<DWORD>(take), &count, nullptr) || count != take)
                return "读取上传文件失败";
            http::Response res;
            if (offset + take > job->attempted) {
                job->attempted = offset + take;
                checkpoint::publish(resume, upload_record(*job));
            }
            auto error = patch_upload(job->session, job->id, offset, identity.size, days, chunk, &transfer, res,
                                      &job->confirmed);
            if (error.empty()) {
                offset += take;
                continue;
            }
            if (transfer.cancel.stop_requested()) return "已取消";
            if (!res.transport_ok() && offset + take == identity.size) {
                const auto check = check_upload(*job, offset, false);
                if (!check.empty()) return check;
                transfer.baseline(offset, identity.size);
                if (offset == identity.size) break;
                return error;
            }
            if (res.status != 409 || !res.transport_ok()) return error;
            if (reconciled) return "上传偏移仍有冲突，请稍后重试";
            reconciled = true;
            error = check_upload(*job, offset, false);
            if (!error.empty()) return error;
            break; // Seek to the server's position and read the chunk afresh.
        }
        if (offset == identity.size) {
            transfer.baseline(offset, identity.size);
            job->complete = true;
            checkpoint::publish(resume, upload_record(*job));
            return {};
        }
    }
}

bool upload_pending(const UploadResume& resume) {
    const auto job = std::static_pointer_cast<UploadCheckpoint>(resume.state);
    return job && !job->complete && !job->id.empty();
}

std::string completed_upload_id(const UploadResume& resume) {
    const auto job = std::static_pointer_cast<UploadCheckpoint>(resume.state);
    // The upload session may exist before a file is published. Only the final
    // matching X-File-Id or a reconciled file GET authorizes attaching a tag.
    if (!job || !job->complete || !job->confirmed || !job->current()) return {};
    return job->id;
}

std::string discard_upload(UploadResume& resume) {
    const auto job = std::static_pointer_cast<UploadCheckpoint>(resume.state);
    if (upload_pending(resume)) {
        if (!job->current()) return "登录会话已切换，无法清理上传";
        http::Response res;
        auto error = job->session.send(res, "DELETE", "uploads/" + url_part(job->id));
        // A previous DELETE may have succeeded with its response lost.
        if (!error.empty() && !(res.transport_ok() && (res.status == 404 || res.status == 410)))
            return "取消上传失败：" + error;
    }
    resume.state.reset();
    resume.checkpoint.store(nullptr);
    return {};
}

bool set_clipboard(const std::string& text) {
    const int wide_len = ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (wide_len <= 0) return false;
    std::wstring wide(static_cast<size_t>(wide_len), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wide.data(), wide_len);

    if (!::OpenClipboard(nullptr)) return false;
    ::EmptyClipboard();
    const size_t bytes = (wide.size()) * sizeof(wchar_t);
    HGLOBAL block = ::GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (block == nullptr) {
        ::CloseClipboard();
        return false;
    }
    if (void* target = ::GlobalLock(block)) {
        std::memcpy(target, wide.c_str(), bytes);
        ::GlobalUnlock(block);
    }
    const bool ok = ::SetClipboardData(CF_UNICODETEXT, block) != nullptr;
    if (!ok) ::GlobalFree(block);
    ::CloseClipboard();
    return ok;
}

std::string share_row(const std::string& row) {
    std::string link;
    auto error = create_share_link(find_legacy_row(row), link);
    if (!error.empty()) return error;
    return (set_clipboard(link) ? "已复制分享链接：" : "分享链接：") + link;
}

std::string create_share_link(const FileEntry& file, std::string& link, bool requires_code,
                              const std::string& expires_in, std::string* code) {
    link.clear();
    if (code) code->clear();
    if (!file.public_owner.empty()) return "请从个人文件创建取件链接";
    if (!valid_id(file.id)) return "无效的文件标识";
    json body{{"requires_code", requires_code}};
    if (!expires_in.empty()) body["expires_in"] = expires_in;
    Session session;
    http::Response response;
    auto error = session.send(response,"POST","files/"+url_part(file.id)+"/shares",body);
    if (!error.empty()) return error;
    const auto data = json::parse(response.body,nullptr,false);
    link = optional_text(data,"url");
    const auto token = optional_text(data,"token");
    if (link.empty() && !token.empty()) link = session.client.base_url() + "/s/" + url_part(token);
    if (link.empty()) return "服务器没有返回分享链接";
    if (code) *code = optional_text(data,"code");
    return {};
}

std::string pick_file() {
    wchar_t buffer[MAX_PATH * 4] = {};
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = ::GetActiveWindow();
    dialog.lpstrFile = buffer;
    dialog.nMaxFile = static_cast<DWORD>(MAX_PATH * 4);
    dialog.lpstrFilter = L"所有文件\0*.*\0";
    dialog.nFilterIndex = 1;
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_EXPLORER;

    if (!::GetOpenFileNameW(&dialog)) return {};
    const int size = ::WideCharToMultiByte(CP_UTF8, 0, buffer, -1, nullptr, 0, nullptr, nullptr);
    if (size <= 1) return {};
    std::string utf8(static_cast<size_t>(size), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, buffer, -1, utf8.data(), size, nullptr, nullptr);
    utf8.pop_back();  // 去掉结尾的 NUL
    return utf8;
}

std::string delete_row(const std::string& row) {
    return delete_file(find_legacy_row(row));
}

std::string delete_file(const FileEntry& file, bool* success) {
    if (success) *success = false;
    if (!file.public_owner.empty()) return "请从个人文件删除";
    if (!valid_id(file.id)) return "无效的文件标识";
    auto error = Session{}.write("DELETE","files/"+url_part(file.id));
    if (!error.empty()) return error;
    if (success) *success = true;
    return "已删除：" + file.name;
}

std::string download_row(const std::string& row) {
    const auto file = find_legacy_row(row);
    if (!logged_in()) return "未登录";
    if (file.id.empty()) return "找不到这一行对应的文件";
    const auto path = pick_download_path(file);
    return path.empty() ? std::string{} : download_to(file, path);
}

std::filesystem::path pick_download_path(const FileEntry& file) {
    const std::string name = file.name.empty() ? "download.bin" : file.name;

    // 让用户选保存位置，默认文件名用原名。
    wchar_t path_buffer[MAX_PATH * 4] = {};
    const int wide_len = ::MultiByteToWideChar(CP_UTF8, 0, name.c_str(), -1, nullptr, 0);
    if (wide_len > 0 && wide_len < MAX_PATH * 4) {
        ::MultiByteToWideChar(CP_UTF8, 0, name.c_str(), -1, path_buffer, wide_len);
    }
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = ::GetActiveWindow();
    dialog.lpstrFile = path_buffer;
    dialog.nMaxFile = static_cast<DWORD>(MAX_PATH * 4);
    dialog.lpstrFilter = L"所有文件\0*.*\0";
    dialog.nFilterIndex = 1;
    dialog.lpstrTitle = L"保存到";
    dialog.Flags = OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR | OFN_EXPLORER;
    if (!::GetSaveFileNameW(&dialog)) return {};  // 用户取消
    return std::filesystem::path(path_buffer);
}


namespace {

// Use server metadata only for display and matching. Never let a remote
// filename select a local directory, a device name or an alternate stream.
struct StagedDownload {
    std::filesystem::path folder, payload, lyrics;
    bool retained = false;
    bool create(const std::filesystem::path& parent, const std::string& prefix) {
        std::random_device random;
        auto path = parent / (prefix + std::to_string(random()) + "-" + std::to_string(random()));
        std::error_code ec;
        if (!std::filesystem::create_directory(path, ec)) return false;
        folder = std::move(path);
        return true;
    }
    void clear() {
        if (retained) return;
        std::error_code ec;
        if (!lyrics.empty()) std::filesystem::remove(lyrics, ec);
        if (!payload.empty()) std::filesystem::remove(payload, ec);
        if (!folder.empty()) std::filesystem::remove(folder, ec);
        lyrics.clear();
        payload.clear();
        folder.clear();
    }
    ~StagedDownload() { clear(); }
};

// The save dialog authorizes replacing the file the user saw, not one
// written by another application while this download was paused.
struct DownloadStamp {
    bool present = false;
    DWORD volume = 0;
    std::uint64_t index = 0, created = 0, written = 0, size = 0;
    bool operator==(const DownloadStamp&) const = default;
};

std::optional<DownloadStamp> download_stamp(const std::filesystem::path& path, bool directory = false,
                                            bool private_file = false) {
    const auto flags = FILE_FLAG_OPEN_REPARSE_POINT | (directory ? FILE_FLAG_BACKUP_SEMANTICS : 0);
    const auto share = FILE_SHARE_READ | FILE_SHARE_DELETE | (directory ? FILE_SHARE_WRITE : 0);
    const auto handle = ::CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, share, nullptr, OPEN_EXISTING, flags, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        if (::GetLastError() == ERROR_FILE_NOT_FOUND) return DownloadStamp{};
        return std::nullopt;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = ::GetFileType(handle) == FILE_TYPE_DISK && ::GetFileInformationByHandle(handle, &info);
    ::CloseHandle(handle);
    if (!ok || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
        bool(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != directory ||
        (private_file && info.nNumberOfLinks != 1))
        return std::nullopt;
    auto combine = [](DWORD high, DWORD low) { return (std::uint64_t(high) << 32) | low; };
    return DownloadStamp{true, info.dwVolumeSerialNumber,
                         combine(info.nFileIndexHigh, info.nFileIndexLow),
                         combine(info.ftCreationTime.dwHighDateTime, info.ftCreationTime.dwLowDateTime),
                         directory ? 0 : combine(info.ftLastWriteTime.dwHighDateTime, info.ftLastWriteTime.dwLowDateTime),
                         directory ? 0 : combine(info.nFileSizeHigh, info.nFileSizeLow)};
}

// This state outlives a worker but belongs to just one file and login.
// Discarding the task also releases the private staging directory.
struct FileDownload {
    std::optional<Session> session;
    StagedDownload staged;
    std::filesystem::path destination;
    std::string id;
    std::string public_owner;
    long long published_at = 0;
    bool anonymous = false;
    long long size = 0, version = 0;
    std::optional<DownloadStamp> original, parent;
    DownloadStamp partial, directory;
    http::DownloadCursor cursor;
    bool complete = false, restored = false;

    bool stage_matches() const {
        return directory.present && (!restored || checkpoint::safe_path(staged.payload)) &&
               download_stamp(destination.parent_path(), true) == parent &&
               download_stamp(staged.folder, true) == directory &&
               download_stamp(staged.payload, false, true) == partial;
    }
    ~FileDownload() {
        if (staged.retained || !directory.present) return;
        // A checkpoint grants ownership of precisely one regular file and
        // its private directory. Never remove a replacement or recurse.
        try {
            if (!stage_matches()) staged.retained = true;
            if (!partial.present) staged.payload.clear();
        } catch (...) {
            staged.retained = true;
        }
    }
};

json save_stamp(const DownloadStamp& s) {
    return json::array({s.present, s.volume, s.index, s.created, s.written, s.size});
}

DownloadStamp load_stamp(const json& s) {
    return {s.at(0).get<bool>(), s.at(1).get<DWORD>(), s.at(2).get<std::uint64_t>(),
            s.at(3).get<std::uint64_t>(), s.at(4).get<std::uint64_t>(), s.at(5).get<std::uint64_t>()};
}

json download_record(const FileDownload& state) {
    json record{{"version", 1}, {"destination", checkpoint::path_text(state.destination)},
                {"original", state.original ? save_stamp(*state.original) : json(nullptr)},
                {"parent", state.parent ? save_stamp(*state.parent) : json(nullptr)}};
    if (state.directory.present) {
        record["staged"] = {
            {"id", state.id}, {"size", state.size}, {"updated", state.version},
            {"folder", state.staged.folder.filename().string()}, {"directory", save_stamp(state.directory)},
            {"payload", state.staged.payload.filename().string()}, {"partial", save_stamp(state.partial)},
            {"offset", state.cursor.offset}, {"total", state.cursor.total}, {"etag", state.cursor.etag},
            {"complete", state.complete}};
        if (!state.public_owner.empty()) {
            record["staged"]["public_owner"] = state.public_owner;
            record["staged"]["published_at"] = state.published_at;
            if (state.anonymous) record["staged"]["anonymous"] = true;
        }
    }
    return record;
}

bool create_partial(FileDownload& state) {
    const auto stamp = download_stamp(state.staged.folder, true);
    if (!stamp || !stamp->present) return false;
    // Use a second independent random name, not a generic download.bin
    // which could already belong to a different application or user.
    std::random_device random;
    const auto name = "Relay-" + std::to_string(random()) + "-" + std::to_string(random()) + ".part";
    const auto path = state.staged.folder / name;
    const auto handle = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    ::CloseHandle(handle);
    state.staged.payload = path;
    const auto partial = download_stamp(path, false, true);
    if (!partial || !partial->present) return false;
    state.directory = *stamp;
    state.partial = *partial;
    return true;
}

std::string music_suffix(const FileEntry& file) {
    const auto& ext = file.type.extension;
    if (station::classify_file("track." + ext).kind == station::FileKind::Audio) return "." + ext;
    if (file.content_type == "audio/mpeg") return ".mp3";
    if (file.content_type == "audio/flac") return ".flac";
    if (file.content_type == "audio/mp4") return ".m4a";
    if (file.content_type == "audio/wav" || file.content_type == "audio/wave") return ".wav";
    return ".audio";
}

std::string url_part(const std::string& value) {
    constexpr char hex[] = "0123456789ABCDEF";
    std::string encoded;
    for (const unsigned char c : value) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '~' || c == '.') {
            encoded += static_cast<char>(c);
        } else {
            encoded += '%';
            encoded += hex[c >> 4];
            encoded += hex[c & 15];
        }
    }
    return encoded;
}

std::string download_content_locked(const std::string& id, const http::Download& target) {
    if (id.empty() || id == "." || id == "..") return "无效的文件标识";
    const auto res = call_locked("GET", "/api/v1/files/" + url_part(id) + "/content", {}, {}, &target);
    if (!res.transport_ok()) return "读取失败：" + res.error;
    switch (res.status) {
        case 200: return {};
        case 401: return "登录会话已失效，请重新登录";
        case 403: return "没有读取权限";
        case 404: return "文件已过期或被删除，请刷新列表";
        case 429: return "下载任务太多，请稍后再试";
        default: return "读取失败：HTTP " + std::to_string(res.status);
    }
}

// Reject an HTML/JSON error page served as 200 and obviously incomplete
// transfers before publishing a local copy. The viewer does the full parse.
bool has_pdf_markers(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const std::streamoff size = input.tellg();
    if (size < 20) return false;
    char header[8];
    if (!input.seekg(0).read(header, sizeof header) ||
        std::memcmp(header, "%PDF-", 5) != 0 || header[6] != '.') return false;
    const auto bytes = std::min<std::streamoff>(size, 2048);
    std::string tail(static_cast<size_t>(bytes), '\0');
    if (!input.seekg(size - bytes).read(tail.data(), bytes)) return false;
    const auto eof = tail.rfind("%%EOF");
    return eof != std::string::npos && tail.rfind("startxref", eof) != std::string::npos;
}

std::string stage_pdf(const FileEntry& file, const std::filesystem::path& parent, StagedDownload& staged, std::stop_token cancel = {}) {
    if (file.type.kind != station::FileKind::Pdf || !valid_id(file.id)) return "请选择 PDF 文件";
    if (!file.risk.empty() || (!file.public_owner.empty() && file.type.preview != station::ServerPreview::Pdf))
        return "此文件不支持预览";
    Session session;
    {
        std::lock_guard lock(g_mu);
        if (!session.current_locked()) return "请先登录";
        if (!listed_locked(file)) return "文件列表已变化，请刷新后再试";
    }
    if (!staged.create(parent, "RelayPDF-")) return "无法创建 PDF 临时目录";
    staged.payload = staged.folder / "preview.pdf";
    const http::Download sink{staged.payload, UINT64_MAX, cancel};
    http::Response response;
    auto error = session.send(response, "GET", content_path(file), nullptr, &sink);
    if (!error.empty()) return error;
    std::error_code ec;
    const auto bytes = std::filesystem::file_size(staged.payload, ec);
    if (ec || (file.size_bytes > 0 && bytes != static_cast<std::uintmax_t>(file.size_bytes)))
        return "PDF 传输不完整";
    if (!has_pdf_markers(staged.payload)) return "下载的内容不是完整的 PDF 文件";
    return {};
}

// The console can cache a single page. Its optional continuation must not
// replace that snapshot. The workspace already has every page.
std::string lyric_id_locked(const FileEntry& audio, const std::string& title) {
    const auto expected = std::filesystem::u8path(title + ".lrc").wstring();
    std::string match;
    auto consider = [&](const FileEntry& item) {
        if (!item.risk.empty() || item.folder_id != audio.folder_id || item.id == audio.id || item.id.empty() ||
            item.type.extension != "lrc") return true;
        const auto name = std::filesystem::u8path(item.name).wstring();
        if (::CompareStringOrdinal(name.data(), static_cast<int>(name.size()), expected.data(),
                                   static_cast<int>(expected.size()), TRUE) != CSTR_EQUAL) return true;
        if (!match.empty() && match != item.id) return false;
        match = item.id;
        return true;
    };
    for (const auto& item : g_files) if (!consider(item)) return {};
    std::unordered_set<std::string> visited;
    auto cursor = g_next_cursor;
    while (!cursor.empty()) {
        if (!visited.insert(cursor).second) return {};
        const auto res = call_locked("GET", "/api/v1/files?limit=100&cursor=" + url_part(cursor));
        if (!res.transport_ok() || res.status != 200) return {};
        const auto page = json::parse(res.body);
        if (!page.contains("items") || !page["items"].is_array()) return {};
        for (const auto& item : page["items"]) if (!consider(file_entry(item))) return {};
        cursor = optional_text(page, "next_cursor");
    }
    return match;
}

} // namespace

void snapshot_download(DownloadResume& resume, const std::filesystem::path& path) {
    // Capture only the save dialog's destination. A queued item must not
    // hold the session lock, open a stream or create a staging directory.
    if (resume.staging) return;
    auto state = std::make_shared<FileDownload>();
    std::error_code ec;
    state->destination = std::filesystem::absolute(path, ec);
    if (!ec) {
        state->original = download_stamp(state->destination);
        state->parent = download_stamp(state->destination.parent_path(), true);
        checkpoint::publish(resume, download_record(*state));
    }
    resume.staging = std::move(state);
}

bool snapshot_new_download(DownloadResume& resume, const std::filesystem::path& path) {
    if (resume.staging || !checkpoint::regular_name(path.filename().native())) return false;
    snapshot_download(resume, path);
    const auto state = std::static_pointer_cast<FileDownload>(resume.staging);
    return state->parent && state->parent->present && state->original && !state->original->present &&
           checkpoint::safe_path(state->destination);
}

void retain_download(DownloadResume& resume) {
    if (auto state = std::static_pointer_cast<FileDownload>(resume.staging))
        state->staged.retained = true;
}

bool restore_download(DownloadResume& resume, const std::string& data, const std::filesystem::path& path,
                      const FileEntry& file) {
    if (resume.staging || data.empty() || data.size() > 256 * 1024) return false;
    try {
        auto state = std::make_shared<FileDownload>();
        // Never adopt (or delete) a path until every field and every file
        // identity has been validated against the caller's selected path.
        state->staged.retained = true;
        state->restored = true;
        state->destination = std::filesystem::absolute(path);
        if (!checkpoint::safe_path(state->destination)) return false;
        const auto record = json::parse(data);
        if (!record.at("original").is_null()) state->original = load_stamp(record.at("original"));
        if (!record.at("parent").is_null()) state->parent = load_stamp(record.at("parent"));
        if (!state->parent || !state->parent->present ||
            download_stamp(state->destination.parent_path(), true) != state->parent) return false;
        if (record.contains("staged")) {
            const auto& part = record.at("staged");
            const auto folder = part.at("folder").get<std::string>();
            const auto payload = part.at("payload").get<std::string>();
            if (!checkpoint::generated(folder, "RelayDownload-") || !checkpoint::generated(payload, "Relay-", ".part"))
                return false;
            state->staged.folder = state->destination.parent_path() / folder;
            state->staged.payload = state->staged.folder / payload;
            state->id = file.id;
            state->public_owner = file.public_owner;
            state->published_at = file.published_at;
            state->anonymous = !file.public_owner.empty() && file.anonymous;
            state->size = file.size_bytes;
            state->version = file.updated_at;
            state->directory = load_stamp(part.at("directory"));
            state->partial = load_stamp(part.at("partial"));
            state->complete = part.at("complete").get<bool>();
            auto& cursor = state->cursor;
            cursor.offset = part.at("offset").get<std::uint64_t>();
            cursor.total = part.at("total").get<std::uint64_t>();
            cursor.etag = part.at("etag").get<std::string>();
            if (!valid_id(file.id) || file.size_bytes < 0 || !state->partial.present ||
                !checkpoint::valid_tag(cursor.etag) || cursor.offset != state->partial.size ||
                (cursor.total && cursor.offset > cursor.total) ||
                (file.size_bytes && cursor.total && cursor.total != std::uint64_t(file.size_bytes)) ||
                (state->complete && (!cursor.offset || cursor.offset != cursor.total)) ||
                !state->stage_matches()) return false;
            state->session.emplace(); // Always bind to the currently authenticated session.
            std::lock_guard lock(g_mu);
            if (!state->session->current_locked()) return false;
        }
        if (download_record(*state).dump() != record.dump()) return false;
        checkpoint::publish(resume, record);
        state->staged.retained = false;
        resume.staging = std::move(state);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

std::string download_to(const FileEntry& file, const std::filesystem::path& path, bool* success,
                        const http::Transfer* transfer, DownloadResume* resume) {
    namespace fs = std::filesystem;
    if (success) *success = false;
    if (!valid_id(file.id) || path.empty()) return "下载目标无效";
    std::error_code ec;
    const auto target = fs::absolute(path,ec);
    if (ec) return "下载位置无效";
    constexpr auto conflict = "目标文件已变化或被占用，请重新选择保存位置";
    if (resume && !resume->staging) snapshot_download(*resume, path);
    auto state = resume ? std::static_pointer_cast<FileDownload>(resume->staging) : std::make_shared<FileDownload>();
    if (resume) {
        if (!state->original) return "无法检查目标文件，请检查权限或占用";
        if (state->destination != target || !state->parent || !state->parent->present ||
            (state->restored && !checkpoint::safe_path(target)) ||
            download_stamp(target.parent_path(), true) != state->parent ||
            download_stamp(target) != state->original) return conflict;
    }
    if (!state->session) {
        state->id = file.id;
        state->public_owner = file.public_owner;
        state->published_at = file.published_at;
        state->anonymous = !file.public_owner.empty() && file.anonymous;
        state->size = file.size_bytes;
        state->version = file.updated_at;
        if (!state->staged.create(target.parent_path(), "RelayDownload-")) return "无法在该位置创建临时文件";
        if (resume) {
            if (!create_partial(*state)) {
                state->staged.clear();
                return "无法创建下载暂存文件";
            }
            checkpoint::publish(*resume, download_record(*state));
        } else state->staged.payload = state->staged.folder / "download.bin";
        state->session.emplace();
    } else {
        if (state->id != file.id || state->public_owner != file.public_owner ||
            state->anonymous != (!file.public_owner.empty() && file.anonymous) ||
            state->published_at != file.published_at || state->size != file.size_bytes ||
            state->version != file.updated_at) return "下载任务已变化，请重新下载";
        if (!state->stage_matches()) return "下载暂存文件已变化，请重新下载";
    }
    const auto& payload = state->staged.payload;
    const auto expected = file.size_bytes > 0 ? static_cast<std::uint64_t>(file.size_bytes) : UINT64_MAX;
    const http::Download sink{payload, expected, transfer ? transfer->cancel : std::stop_token{}, transfer,
                              resume ? &state->cursor : nullptr};
    // Keep the paused percentage while waiting for headers or a server
    // slot. A full 200 will establish a new baseline at byte zero.
    if (transfer && state->cursor.offset) transfer->baseline(state->cursor.offset, state->cursor.total);
    if (!state->complete) {
        http::Response response;
        auto error = state->session->send(response, "GET", content_path(file), nullptr, &sink);
        if (resume) {
            if (response.status == 429 && response.transport_ok()) {
                const auto failure = json::parse(response.body, nullptr, false);
                if (failure.contains("error") && optional_text(failure["error"], "code") == "download_concurrency")
                    resume->capacity_limited = true;
            }
            // The output stream has closed, even on a canceled or failed read.
            // Never trust a buffered byte count after a failed flush.
            const auto partial = download_stamp(payload, false, true);
            if (!partial) return "无法检查下载暂存文件";
            if (!partial->present || state->partial.volume != partial->volume ||
                state->partial.index != partial->index || state->partial.created != partial->created)
                return "下载暂存文件已变化，请重新下载";
            state->partial = *partial;
            if (partial->size != state->cursor.offset) {
                state->cursor = {};
                state->cursor.offset = partial->size;
                checkpoint::publish(*resume, download_record(*state));
                return "暂存文件写入不完整，请重试";
            }
            checkpoint::publish(*resume, download_record(*state));
        }
        if (!error.empty()) return error;
        if (response.status != 200 && !(resume && response.status == 206)) return "下载响应无效";
        state->complete = true;
        if (resume) {
            if (!state->cursor.total) state->cursor.total = state->cursor.offset;
            checkpoint::publish(*resume, download_record(*state));
        }
    }
    const auto bytes = fs::file_size(payload, ec);
    if (ec || (file.size_bytes > 0 && bytes != static_cast<std::uintmax_t>(file.size_bytes))) {
        state->complete = false;
        return "文件传输不完整";
    }
    if (resume) {
        std::lock_guard lock(g_mu);
        if (!state->session->current_locked()) return "登录会话已切换";
    }
    if (resume && (download_stamp(target) != state->original || !state->stage_matches())) return conflict;
    if (sink.cancel.stop_requested()) return "已取消";
    DWORD flags = MOVEFILE_WRITE_THROUGH;
    if (!resume || state->original->present) flags |= MOVEFILE_REPLACE_EXISTING;
    if (!MoveFileExW(payload.c_str(), target.c_str(), flags))
        return "无法写入目标文件，请检查权限或占用";
    if (resume) {
        state->partial = {};
        resume->staging.reset();
        resume->checkpoint.store(nullptr);
    }
    if (success) *success = true;
    return "已保存：" + file.name + "（" + human_size(static_cast<long long>(bytes)) + "）";
}

// Both decoders own a private, cancellable download. Only a whitelisted
// extension is derived from the remote name.
template<class Source>
static std::string stage_media(const FileEntry& file, Source& source, std::stop_token cancel) {
    namespace fs = std::filesystem;
    source = {};
    const bool audio = file.type.kind == station::FileKind::Audio;
    if (!valid_id(file.id)) return "文件 ID 无效";
    if (!file.risk.empty() || (!file.public_owner.empty() && !audio && file.type.preview != station::ServerPreview::Video))
        return "此文件不支持预览";
    Session session;
    {
        std::lock_guard lock(g_mu);
        if (!session.current_locked()) return "请先登录";
        if (!listed_locked(file)) return "文件列表已变化，请刷新后再试";
    }
    std::error_code ec;
    auto root = fs::temp_directory_path(ec);
    auto copy = std::make_shared<StagedDownload>();
    if (ec || !copy->create(root, audio ? "RelayMusic-" : "RelayVideo-")) return "无法创建媒体临时目录";
    if (audio) {
        copy->payload = copy->folder / ("track" + music_suffix(file));
    } else {
        const auto& ext = file.type.extension;
        const auto suffix = station::classify_file("video."+ext).kind == station::FileKind::Video &&
                            ext.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789")==ext.npos
            ? "."+ext : file.content_type=="video/webm" ? ".webm" : ".mp4";
        copy->payload = copy->folder / ("video"+suffix);
    }
    const http::Download sink{copy->payload, UINT64_MAX, cancel};
    http::Response response;
    auto error = session.send(response,"GET",content_path(file),nullptr,&sink);
    if (!error.empty()) return error;
    const auto bytes = fs::file_size(copy->payload,ec);
    if (ec || (file.size_bytes>0 && static_cast<std::uintmax_t>(file.size_bytes)!=bytes)) return audio ? "音频传输不完整" : "视频传输不完整";
    const auto dot = file.name.find_last_of('.');
    source = {copy->payload,file.name.substr(0,dot==0 ? std::string::npos : dot),std::move(copy)};
    return {};
}

std::string prepare_video(const FileEntry& file, station::VideoSource& source, std::stop_token cancel) {
    if (file.type.kind != station::FileKind::Video) { source = {}; return "请选择视频文件"; }
    return stage_media(file, source, cancel);
}

std::string preview_music(const FileEntry& file, ::music::Source& source, std::stop_token cancel) {
    if (file.type.kind != station::FileKind::Audio) { source = {}; return "请选择音频文件"; }
    return stage_media(file, source, cancel);
}

std::string thumbnail(const FileEntry& file, std::vector<unsigned char>& bytes) {
    bytes.clear();
    if (!file.public_owner.empty() || !file.risk.empty() || !file.type.thumbnail || !valid_id(file.id)) return {};
    http::Response response;
    auto error = Session{}.send(response,"GET","files/"+url_part(file.id)+"/thumb");
    if (!error.empty() || response.status==204) return error;
    bytes.assign(response.body.begin(),response.body.end());
    return {};
}

std::string preview_image(const FileEntry& file, std::vector<unsigned char>& bytes) {
    bytes.clear();
    if (!valid_id(file.id) || !file.risk.empty() || file.type.preview!=station::ServerPreview::Image)
        return "此图片格式暂不支持预览";
    // Match the gallery's decoder budget before downloading the full image.
    if (file.size_bytes > 64LL*1024*1024) return "图片过大，无法预览";
    http::Response response;
    Session session;
    if (!file.public_owner.empty()) {
        std::lock_guard lock(g_mu);
        if (!session.current_locked() || !listed_locked(file)) return "文件列表已变化，请刷新后再试";
    }
    auto error = session.send(response,"GET",content_path(file));
    if (!error.empty()) return error;
    if (response.body.empty() || (file.size_bytes>0 && static_cast<size_t>(file.size_bytes)!=response.body.size()))
        return "图片传输不完整";
    bytes.assign(response.body.begin(),response.body.end());
    return {};
}

std::uint64_t image_session() noexcept {
    return g_session_generation.load();
}

std::optional<bool> listed_image(const FileEntry& file, std::uint64_t generation) {
    std::unique_lock lock(g_mu, std::try_to_lock);
    if (!lock) return std::nullopt;
    return generation && generation == g_session_generation && g_logged_in &&
           !g_token.empty() && listed_locked(file);
}

std::string download_image(const FileEntry& file, std::uint64_t generation,
                           const std::filesystem::path& path, std::stop_token cancel) {
    if (!valid_id(file.id) || !file.risk.empty() || file.type.kind != station::FileKind::Image ||
        (!file.public_owner.empty() && file.type.preview != station::ServerPreview::Image))
        return "此图片不支持复制或拖出";
    if (file.size_bytes <= 0 || file.size_bytes > 32LL * 1024 * 1024) return "图片大小超出限制";
    Session session;
    {
        std::lock_guard lock(g_mu);
        if (!generation || session.generation != generation || !session.current_locked() || !listed_locked(file))
            return "文件列表已变化，请刷新后再试";
    }
    const auto expected = static_cast<std::uint64_t>(file.size_bytes);
    const http::Download sink{path, expected, cancel};
    http::Response response;
    auto error = session.send(response, "GET", content_path(file), nullptr, &sink);
    if (!error.empty()) return error;
    std::error_code ec;
    if (response.status != 200 || std::filesystem::file_size(path, ec) != expected || ec)
        return "图片传输不完整";
    return cancel.stop_requested() ? "已取消" : "";
}

std::string prepare_music(const FileEntry& file, ::music::Source& source) {
    source = {};
    // Public tracks have no private folder and must never pick up the
    // signed-in user's similarly named lyric file.
    if (!file.public_owner.empty()) return preview_music(file, source, {});
    if (!file.risk.empty()) return "此文件不支持预览";
    // Keep both requests under the same authenticated session and file list.
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_logged_in || g_token.empty()) return "请先登录";
    if (file.type.kind != station::FileKind::Audio) return "请选择音频文件";
    if (std::find(g_files.begin(), g_files.end(), file) == g_files.end())
        return "文件列表已变化，请刷新后再试";
    auto copy = std::make_shared<StagedDownload>();
    std::error_code ec;
    const auto root = std::filesystem::temp_directory_path(ec);
    if (ec) return "找不到临时目录";
    if (!copy->create(root, "RelayMusic-")) return "无法创建音乐临时目录";
    copy->payload = copy->folder / ("track" + music_suffix(file));
    const auto error = download_content_locked(file.id, {copy->payload});
    if (!error.empty()) return error;
    const auto dot = file.name.find_last_of('.');
    auto title = file.name.substr(0, dot == 0 ? std::string::npos : dot);
    try {
        const auto id = lyric_id_locked(file, title);
        if (!id.empty()) {
            copy->lyrics = copy->folder / "track.lrc";
            if (!download_content_locked(id, {copy->lyrics, 2 * 1024 * 1024}).empty())
                std::filesystem::remove(copy->lyrics, ec);
        }
    } catch (const std::exception&) {
        // Malformed optional metadata or a failed companion never blocks audio.
        if (!copy->lyrics.empty()) std::filesystem::remove(copy->lyrics, ec);
    }
    source = {copy->payload, std::move(title), std::move(copy)};
    return {};
}

std::string preview_pdf(const FileEntry& file, relaypdf::Source& source, std::stop_token cancel) {
    source = {};
    std::error_code ec;
    const auto root = std::filesystem::temp_directory_path(ec);
    if (ec) return "找不到临时目录";
    auto copy = std::make_shared<StagedDownload>();
    if (auto error = stage_pdf(file, root, *copy, cancel); !error.empty()) return error;
    source = {copy->payload, file.name.empty() ? "文档.pdf" : file.name, std::move(copy)};
    return {};
}

std::string prepare_pdf(const FileEntry& file, const std::filesystem::path& destination,
                        std::filesystem::path& local_path) {
    namespace fs = std::filesystem;
    local_path.clear();
    if (destination.empty() || _wcsicmp(destination.extension().c_str(), L".pdf") != 0 ||
        destination.filename().native().find(L':') != std::wstring::npos)
        return "请选择扩展名为 .pdf 的文件";

    constexpr auto conflict = "同名文件已存在，请换一个文件名";
    std::error_code ec;
    auto target = fs::absolute(destination, ec);
    if (ec) return "无法使用该保存路径";
    if (fs::exists(target, ec)) return conflict;
    if (ec) return "无法访问该保存位置";

    StagedDownload staged;
    if (auto error = stage_pdf(file, target.parent_path(), staged); !error.empty()) return error;

    // Publish on the same volume. Omit REPLACE_EXISTING even after the
    // preflight check because a file may have appeared during the download.
    if (!::MoveFileExW(staged.payload.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH)) {
        const auto code = ::GetLastError();
        if (code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS) return conflict;
        return "无法保存 PDF，请选择其他位置";
    }
    local_path = std::move(target);
    return {};
}

#include "file_cleanup.inc"
}  // namespace fs_api
