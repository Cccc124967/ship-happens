// 基于 WinHTTP 的极简 HTTP 客户端。
// 选它的原因：目标服务器是 https（8443），而 SDK 与 third_party 里都没有 TLS 后端；
// WinHTTP 是 Windows 自带的，支持 TLS 1.2/1.3，零额外依赖。
#pragma once

#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>
#include <vector>

namespace http {

// Process-wide preference, sampled when each new WinHTTP request starts.
void set_follow_system_proxy(bool enabled) noexcept;

struct Header {
    std::string name;
    std::string value;
};

using Headers = std::vector<Header>;
struct Transfer;

// Owned by the queued transfer, never by a worker thread. Only a strong
// entity tag and a known representation size permit appending.
struct DownloadCursor {
    std::uint64_t offset = 0, total = 0;
    std::string etag;
    bool resumable() const { return offset && offset < total && !etag.empty(); }
};

struct Download {
    std::filesystem::path path;
    std::uint64_t max_bytes = UINT64_MAX;
    std::stop_token cancel{};
    const Transfer* transfer = nullptr;
    DownloadCursor* resume = nullptr;
};

struct Response {
    int status = 0;
    std::string body;
    Headers headers;
    std::string error;  // 传输层失败原因；为空表示拿到了 HTTP 响应

    bool transport_ok() const { return error.empty(); }
    std::string header(const std::string& name) const;
};

class Client {
public:
    Client();
    ~Client();

    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    // 解析形如 https://host:port/prefix 的地址。
    bool configure(const std::string& base_url);
    bool ready() const { return m_ready; }
    const std::string& error() const { return m_error; }
    const std::string& base_url() const { return m_base_url; }

    enum class Redirects { Follow, Reject, HttpsOnly };
    Response request(const std::string& method, const std::string& path,
                     const std::string& body = {}, const Headers& headers = {},
                     const Download* download = nullptr, const Transfer* upload = nullptr,
                     Redirects redirects = Redirects::Follow);

private:
    std::wstring m_host;
    int m_port = 0;
    bool m_secure = false;
    std::string m_prefix;
    std::string m_base_url;
    std::string m_error;
    bool m_ready = false;
};

}  // namespace http
