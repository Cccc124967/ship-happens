#include "http_client.h"
#include "transfer_io.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <charconv>
#include <fstream>

#pragma comment(lib, "winhttp.lib")

namespace http {
namespace {

std::wstring to_wide(const std::string& text) {
    if (text.empty()) return {};
    const int size = ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    std::wstring wide(static_cast<size_t>(size), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), size);
    return wide;
}

std::string to_utf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int size = ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0,
                                           nullptr, nullptr);
    std::string utf8(static_cast<size_t>(size), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), utf8.data(), size, nullptr,
                          nullptr);
    return utf8;
}

std::string lowercase(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

std::string winhttp_error(DWORD code) {
    wchar_t* buffer = nullptr;
    const DWORD length = ::FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::string message = "WinHTTP 错误 " + std::to_string(code);
    if (length && buffer) {
        message += "：";
        message += to_utf8(std::wstring(buffer, length));
        while (!message.empty() && (message.back() == '\n' || message.back() == '\r')) message.pop_back();
    }
    if (buffer) ::LocalFree(buffer);
    return message;
}

// 负责释放 WinHTTP 句柄的小工具。
class Handle {
public:
    Handle() = default;
    explicit Handle(HINTERNET value) : m_value(value) {}
    ~Handle() { close(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    bool valid() const { return m_value != nullptr; }
    HINTERNET get() const { return m_value; }
    void close() {
        if (m_value) {
            ::WinHttpCloseHandle(m_value);
            m_value = nullptr;
        }
    }

private:
    HINTERNET m_value = nullptr;
};

std::atomic_bool follow_system_proxy{false};
}  // namespace

void set_follow_system_proxy(bool enabled) noexcept {
    follow_system_proxy.store(enabled, std::memory_order_relaxed);
}

std::string Response::header(const std::string& name) const {
    const auto target = lowercase(name);
    for (const auto& item : headers) {
        if (lowercase(item.name) == target) return item.value;
    }
    return {};
}

Client::Client() = default;
Client::~Client() = default;

bool Client::configure(const std::string& base_url) {
    m_ready = false;
    m_error.clear();
    m_host.clear();
    m_port = 0;
    m_secure = false;
    m_prefix.clear();
    m_base_url = base_url;

    if (base_url.empty()) {
        m_error = "服务器地址为空";
        return false;
    }

    std::wstring wide = to_wide(base_url);
    const std::wstring normalized =
        (wide.rfind(L"http://", 0) == 0 || wide.rfind(L"https://", 0) == 0) ? wide : (L"http://" + wide);

    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = static_cast<DWORD>(-1);
    parts.dwUrlPathLength = static_cast<DWORD>(-1);
    parts.dwSchemeLength = static_cast<DWORD>(-1);

    if (!::WinHttpCrackUrl(normalized.c_str(), static_cast<DWORD>(normalized.size()), 0, &parts)) {
        m_error = "服务器地址无法解析：" + base_url;
        return false;
    }

    m_host.assign(parts.lpszHostName, parts.dwHostNameLength);
    m_secure = parts.nScheme == INTERNET_SCHEME_HTTPS;
    m_port = parts.nPort != 0 ? parts.nPort : (m_secure ? 443 : 80);

    if (parts.dwUrlPathLength > 0) {
        std::wstring path(parts.lpszUrlPath, parts.dwUrlPathLength);
        while (!path.empty() && path.back() == L'/') path.pop_back();
        m_prefix = to_utf8(path);
    }

    m_ready = true;
    return true;
}

// A weak validator cannot be used with If-Range. Keep only quoted opaque
// values safe to put back in a WinHTTP request header.
static std::string strong_etag(const Response& response) {
    auto tag = response.header("ETag");
    if (tag.size() < 2 || tag.front() != '"' || tag.back() != '"') return {};
    for (size_t i = 1; i + 1 < tag.size(); ++i) {
        const auto c = static_cast<unsigned char>(tag[i]);
        if (c < 0x21 || c == '"' || c >= 0x7f) return {};
    }
    return tag;
}

// Only the open-ended range we actually requested may extend the staged
// prefix. All validation happens before opening the file for write.
static std::string save_download(HINTERNET request, const Download& target, const Response& response) {
    const auto length = response.header("Content-Length");
    std::uint64_t expected = 0;
    if (!length.empty()) {
        const auto end = length.data() + length.size();
        const auto parsed = std::from_chars(length.data(), end, expected);
        if (parsed.ec != std::errc{} || parsed.ptr != end) return "文件长度无效";
        if (expected > target.max_bytes) return "文件过大";
    }
    std::uint64_t total = 0;
    auto cursor = target.resume;
    if (cursor) {
        for (const auto* key : {"content-length", "content-range", "etag", "content-encoding"}) {
            if (std::count_if(response.headers.begin(), response.headers.end(),
                    [key](const Header& h) { return lowercase(h.name) == key; }) > 1)
                return "下载响应头重复";
        }
        const auto encoding = lowercase(response.header("Content-Encoding"));
        if (!encoding.empty() && encoding != "identity") return "服务器返回了不支持的文件编码";
        const auto range = response.header("Content-Range");
        if (response.status == 206) {
            if (!cursor->resumable() || strong_etag(response) != cursor->etag ||
                cursor->total > target.max_bytes ||
                range != "bytes " + std::to_string(cursor->offset) + "-" +
                    std::to_string(cursor->total - 1) + "/" + std::to_string(cursor->total) ||
                (!length.empty() && expected != cursor->total - cursor->offset)) {
                cursor->etag.clear(); // A later retry must fetch a full representation.
                return "文件版本或续传范围不匹配，请重试";
            }
            total = cursor->offset;
            expected = cursor->total;
        } else {
            // An ignored Range or changed If-Range validator is a full
            // replacement, never a suffix to append to the previous file.
            if (!range.empty()) return "完整下载响应包含了意外的分段范围";
            if (target.max_bytes != UINT64_MAX) {
                if (!length.empty() && expected != target.max_bytes) return "文件长度已变化，请刷新列表";
                expected = target.max_bytes;
            }
        }
    }
    if (target.cancel.stop_requested()) return "已取消";
    std::ofstream out(target.path, std::ios::binary | (total ? std::ios::app : std::ios::trunc));
    if (!out) return "无法创建临时文件";
    if (total && out.seekp(0, std::ios::end).tellp() != static_cast<std::streamoff>(total))
        return "暂存文件长度已变化";
    if (cursor && !total) *cursor = {0, expected, strong_etag(response)};
    std::array<char, 64 * 1024> buffer;
    const auto transfer = target.transfer;
    const auto size = expected ? expected : transfer ? transfer->size : 0;
    if (transfer && cursor) transfer->baseline(total, size);
    for (;;) {
        if (cursor && !length.empty() && total == expected) break;
        if (target.cancel.stop_requested()) return "已取消";
        DWORD wanted = static_cast<DWORD>(buffer.size());
        if (transfer) {
            // Read at most the remaining payload. A final EOF probe on
            // chunked responses must not cost another full time slice.
            if (size) wanted = static_cast<DWORD>(std::min<std::uint64_t>(wanted, total < size ? size - total : 1));
            wanted = transfer->limit.take(wanted, target.cancel);
            if (!wanted) return "已取消";
        }
        DWORD bytes = 0;
        if (!::WinHttpReadData(request, buffer.data(), wanted, &bytes))
            return winhttp_error(::GetLastError());
        if (transfer) transfer->limit.refund(wanted - bytes);
        if (!bytes) break;
        if (bytes > target.max_bytes - total) return "文件过大";
        total += bytes;
        if (!out.write(buffer.data(), bytes)) return "写入临时文件失败";
        if (cursor) cursor->offset = total;
        if (transfer) transfer->report(total, expected);
    }
    out.close();
    if (!out) return "写入临时文件失败";
    if ((!length.empty() || (cursor && expected)) && total != expected) return "文件传输不完整";
    if (!total) return "文件为空";
    return {};
}

Response Client::request(const std::string& method, const std::string& path, const std::string& body,
                         const Headers& headers, const Download* download, const Transfer* upload,
                         Redirects redirects) {
    if (!m_ready) {
        Response result;
        result.error = m_error.empty() ? "HTTP 客户端未配置" : m_error;
        return result;
    }

    // Snapshot once per request, including for clients created before a settings
    // change. Let Windows choose the proxy, bypass list and PAC route for this URL.
    // Never replay a submitted write over a second, direct connection.
    const DWORD access_type = follow_system_proxy.load(std::memory_order_relaxed)
        ? WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY : WINHTTP_ACCESS_TYPE_NO_PROXY;
    Response result;
    if ((download && download->cancel.stop_requested()) || (upload && upload->cancel.stop_requested())) {
        result.error = "已取消";
        return result;
    }
    Handle session(::WinHttpOpen(L"FileStationDesktop/0.1", access_type,
                                 WINHTTP_NO_PROXY_NAME,
                                 WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session.valid()) {
        result.error = "建立会话失败 · " + winhttp_error(::GetLastError());
        return result;
    }

    ::WinHttpSetTimeouts(session.get(), 5000, 5000, 20000, 20000);

    Handle connect(::WinHttpConnect(session.get(), m_host.c_str(), static_cast<INTERNET_PORT>(m_port), 0));
    if (!connect.valid()) {
        result.error = "解析或连接主机失败 · " + winhttp_error(::GetLastError());
        return result;
    }

    const std::wstring target = to_wide(m_prefix + path);
    const std::wstring wide_method = to_wide(method);

    Handle request(::WinHttpOpenRequest(connect.get(), wide_method.c_str(), target.c_str(), nullptr,
                                        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                        m_secure ? WINHTTP_FLAG_SECURE : 0));
    if (!request.valid()) {
        result.error = "创建请求失败 · " + winhttp_error(::GetLastError());
        return result;
    }
    if (redirects != Redirects::Follow) {
        // GitHub Releases redirects to its asset host. Only the unauthenticated
        // update client opts in, and it must stay on HTTPS for all hops.
        if (redirects==Redirects::HttpsOnly && (!m_secure || !headers.empty() || method!="GET")) {
            result.error = "更新请求必须使用匿名 HTTPS";
            return result;
        }
        DWORD policy = redirects==Redirects::Reject ? WINHTTP_OPTION_REDIRECT_POLICY_NEVER :
                                                       WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
        if (!::WinHttpSetOption(request.get(), WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy))) {
            result.error = "无法设置请求重定向策略 · " + winhttp_error(::GetLastError());
            return result;
        }
    }

    // 老版本 Windows 上 WinHTTP 的默认协议集只有 SSL3/TLS1.0，而现代服务端早关掉了，
    // 握手会被对端直接掐断，表现正是 ERROR_WINHTTP_CONNECTION_ERROR(12030)。
    // 这里显式声明 TLS1.2（以及可用的 1.3），把协商抬到服务端认的版本。
    if (m_secure) {
        DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
#ifdef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
        protocols |= WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
#endif
        ::WinHttpSetOption(request.get(), WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
    }

    std::wstring header_block;
    for (const auto& item : headers) {
        header_block += to_wide(item.name + ": " + item.value) + L"\r\n";
    }
    if (download && download->resume) {
        const auto& cursor = *download->resume;
        header_block += L"Accept-Encoding: identity\r\n";
        if (cursor.resumable()) {
            header_block += L"Range: bytes=" + std::to_wstring(cursor.offset) + L"-\r\n";
            header_block += L"If-Range: " + to_wide(cursor.etag) + L"\r\n";
        }
    }
    if (!header_block.empty()) {
        if (!::WinHttpAddRequestHeaders(request.get(), header_block.c_str(),
                                        static_cast<DWORD>(header_block.size()), WINHTTP_ADDREQ_FLAG_ADD)) {
            result.error = winhttp_error(::GetLastError());
            return result;
        }
    }

    LPVOID body_pointer = body.empty() || upload ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data());
    const DWORD body_size = static_cast<DWORD>(body.size());

    if (!::WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, body_pointer, upload ? 0 : body_size,
                              body_size, 0)) {
        result.error = "发送请求失败 · " + winhttp_error(::GetLastError());
        return result;
    }

    // Keep the server's PATCH and offset semantics, but pace the actual
    // writes and publish progress inside each chunk.
    if (upload) {
        DWORD sent = 0;
        while (sent < body_size) {
            const auto wanted = upload->limit.take(std::min<DWORD>(64 * 1024, body_size - sent), upload->cancel);
            if (!wanted) { result.error = "已取消"; return result; }
            DWORD written = 0;
            if (!::WinHttpWriteData(request.get(), body.data() + sent, wanted, &written)) {
                result.error = "发送文件失败 · " + winhttp_error(::GetLastError());
                return result;
            }
            if (!written) { result.error = "未能写入文件内容"; return result; }
            upload->limit.refund(wanted - written);
            sent += written;
            upload->report(sent);
        }
    }

    if (!::WinHttpReceiveResponse(request.get(), nullptr)) {
        result.error = "等待响应失败（TLS 握手或服务端断开）· " + winhttp_error(::GetLastError());
        return result;
    }

    DWORD status = 0;
    DWORD status_size = sizeof(status);
    if (::WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                              WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size, WINHTTP_NO_HEADER_INDEX)) {
        result.status = static_cast<int>(status);
    }

    // 原始响应头，按 CRLF 切开。
    DWORD raw_size = 0;
    ::WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, nullptr,
                          &raw_size, WINHTTP_NO_HEADER_INDEX);
    if (raw_size > 0 && ::GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
        std::wstring raw(raw_size / sizeof(wchar_t) + 1, L'\0');
        if (::WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX,
                                  raw.data(), &raw_size, WINHTTP_NO_HEADER_INDEX)) {
            raw.resize(raw_size / sizeof(wchar_t));
            const std::string lines = to_utf8(raw);
            size_t start = 0;
            while (start < lines.size()) {
                const size_t end = lines.find("\r\n", start);
                const std::string line =
                    lines.substr(start, end == std::string::npos ? std::string::npos : end - start);
                if (!line.empty()) {
                    const size_t colon = line.find(':');
                    if (colon != std::string::npos) {
                        Header header;
                        header.name = line.substr(0, colon);
                        header.value = line.substr(colon + 1);
                        while (!header.value.empty() &&
                               (header.value.front() == ' ' || header.value.front() == '\t')) {
                            header.value.erase(header.value.begin());
                        }
                        result.headers.push_back(std::move(header));
                    }
                }
                if (end == std::string::npos) break;
                start = end + 2;
            }
        }
    }

    if (download) {
        if (result.status == 200 || (result.status == 206 && download->resume))
            result.error = save_download(request.get(), *download, result);
        if (result.status == 416 && download->resume) download->resume->etag.clear();
        if (result.status == 429 && download->resume) {
            // Distinguish an occupied download slot from other throttling.
            // Never put an error response in the staged payload.
            std::array<char, 16 * 1024> body;
            DWORD used = 0;
            while (used < body.size() && !download->cancel.stop_requested()) {
                DWORD read = 0;
                if (!::WinHttpReadData(request.get(), body.data() + used,
                                      static_cast<DWORD>(body.size() - used), &read)) break;
                if (!read) { result.body.assign(body.data(), used); break; }
                used += read;
            }
        }
        return result;
    }

    // 响应体。
    for (;;) {
        DWORD available = 0;
        if (!::WinHttpQueryDataAvailable(request.get(), &available)) {
            result.error = winhttp_error(::GetLastError());
            return result;
        }
        if (available == 0) break;
        std::string chunk(available, '\0');
        DWORD read = 0;
        if (!::WinHttpReadData(request.get(), chunk.data(), available, &read)) {
            result.error = winhttp_error(::GetLastError());
            return result;
        }
        chunk.resize(read);
        result.body += chunk;
        if (read == 0) break;
    }

    return result;
}

}  // namespace http
