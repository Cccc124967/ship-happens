#include "relay_update.h"
#include "update_manifest.h"
#include "update_signature.h"
#include "update_install.h"
#include "app_data_dir.h"
#include "fs_api.h"
#include "http_client.h"
#include "transfer_io.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <future>
#include <utility>
#include <windows.h>
#include <bcrypt.h>
#include <objbase.h>

namespace relay_update {
namespace {
namespace fs=std::filesystem;
using Clock=std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr auto current=RELAY_DESKTOP_VERSION;
constexpr auto edition="client";
constexpr auto repo=RELAY_GITHUB_REPOSITORY;
constexpr bool online=*repo!=0;
std::uint64_t session() { return online ? 1 : 0; }

struct TempFile {
    fs::path path;
    TempFile() {
        GUID id{};
        wchar_t name[40]{};
        if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id,name,40)) throw std::runtime_error("temp");
        path=fs::temp_directory_path()/(std::wstring(L"Relay-")+name+L".tmp");
        const auto handle=CreateFileW(path.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_TEMPORARY,nullptr);
        if (handle==INVALID_HANDLE_VALUE) throw std::runtime_error("temp");
        CloseHandle(handle);
    }
    ~TempFile() { std::error_code ec; fs::remove(path,ec); }
};

struct Result {
    std::string message;
    std::optional<Release> release;
};

Result inspect(const fs::path& path) {
    std::error_code ec;
    const auto size=fs::file_size(path,ec);
    if (ec || !size || size>max_envelope_size) return {"更新清单大小无效"};
    std::string envelope(static_cast<size_t>(size),'\0'), payload;
    std::ifstream stream(path,std::ios::binary);
    if (!stream.read(envelope.data(),envelope.size()) || stream.peek()!=EOF ||
        !verify_manifest(envelope,payload)) return {"更新清单签名无效"};
    auto release=parse_payload(payload,edition);
    if (!release) return {"更新清单格式或客户端版本类型不匹配"};
    if (parse_version(release->version)<=parse_version(current)) return {"已是最新版本"};
    return {"发现新版本 "+release->version,std::move(release)};
}

std::string fetch(const std::string& path,const http::Download& sink) {
    http::Client client;
    if (!online || !client.configure(std::string("https://github.com/")+repo+"/releases")) return "尚未配置更新仓库";
    const auto reply=client.request("GET",path,{}, {},&sink,nullptr,http::Client::Redirects::HttpsOnly);
    if (!reply.transport_ok()) return "无法获取更新，请检查网络后重试";
    if (reply.status==404) return "未找到可用的发布文件";
    if (reply.status!=200) return "获取更新失败 · HTTP "+std::to_string(reply.status);
    return {};
}

Result check(std::uint64_t login,std::stop_token cancel) {
    TempFile file;
    http::Download sink{file.path,max_envelope_size,cancel};
    auto error=fetch("/latest/download/Relay-Client-win-x64.json",sink);
    if (!error.empty()) return {error};
    return inspect(file.path);
}

Result install(const Release& release,std::uint64_t login,std::stop_token cancel,std::atomic<float>& progress) {
    TempFile file;
    http::RateLimit limit;
    http::Transfer transfer{limit,progress,cancel,release.size};
    http::Download sink{file.path,release.size,cancel,&transfer};
    // Pin the version shown to the user even if the release changes mid-download.
    auto error=fetch("/download/v"+release.version+"/Relay-Client-win-x64.zip",sink);
    if (!error.empty()) return {error};
    if (cancel.stop_requested() || login!=session()) return {"已取消更新"};
    if (!verify_zip(file.path,release)) return {"更新包大小或 SHA256 不匹配，已停止安装"};
    progress.store(1.f);
    if (cancel.stop_requested() || login!=session()) return {"已取消更新"};
    return {prepare_install(file.path,release.sha256,release.version)};
}

// Only a version string is persisted. Never cache a release, a download URL
// or server credentials in a notification. The directory is edition-specific.
struct ReadMark {
    std::string account, version;
    fs::path path;
    void bind(const std::string& user) try {
        account=user;
        version.clear();
        path.clear();
        if (user.empty()) return;
        auto key=fs_api::base_url();
        if (key.empty()) return;
        key+='\0';
        key+=user;
        unsigned char digest[32]{};
        if (key.size()>ULONG_MAX || BCryptHash(BCRYPT_SHA256_ALG_HANDLE,nullptr,0,
            reinterpret_cast<PUCHAR>(key.data()),ULONG(key.size()),digest,sizeof(digest))<0) return;
        std::wstring name;
        for (const auto b:digest) {
            constexpr auto hex=L"0123456789abcdef";
            name+=hex[b>>4]; name+=hex[b&15];
        }
        const auto size=GetEnvironmentVariableW(L"LOCALAPPDATA",nullptr,0);
        if (!size) return;
        std::wstring root(size,L'\0');
        const auto n=GetEnvironmentVariableW(L"LOCALAPPDATA",root.data(),size);
        if (!n || n>=size) return;
        root.resize(n);
        if (!fs::path(root).is_absolute()) return;
        path=fs::path(root)/station::app_data_dir/L"updates"/(name+L".seen");
        std::error_code ec;
        if (fs::file_size(path,ec)>17 || ec) return;
        std::ifstream in(path,std::ios::binary);
        std::string text;
        if (std::getline(in,text) && parse_version(text)) version=std::move(text);
    } catch (...) { path.clear(); }
    void read(const std::string& offered) try {
        if (offered.empty() || version==offered) return;
        version=offered;
        if (path.empty()) return;
        fs::create_directories(path.parent_path());
        auto tmp=path;
        tmp+=L"."+std::to_wstring(GetCurrentProcessId())+L".tmp";
        std::ofstream out(tmp,std::ios::binary|std::ios::trunc);
        out<<version;
        out.close();
        if (!out || !MoveFileExW(tmp.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING)) fs::remove(tmp);
    } catch (...) { /* Read-only profiles keep the in-memory mark. */ }
};

enum class Stage { idle, checking, offer, installing, prepared };
struct Controller {
    Stage stage=Stage::idle;
    std::string status=online ? "尚未检查" : "尚未配置更新仓库";
    Release release;
    std::uint64_t login=session();
    ReadMark seen;
    std::uint64_t revision=0;
    bool requested=false, shown=false;
    Clock::time_point next=Clock::now()+5s;
    std::stop_source cancel;
    std::atomic<float> progress{0};
    std::future<Result> job;

    void start() {
        if (job.valid() || stage!=Stage::idle) return;
        if (!online || !login || login!=session()) return;
        next=Clock::now()+24h;
        requested=shown=false;
        stage=Stage::checking;
        status="正在检查更新…";
        try {
            job=std::async(std::launch::async,check,login,cancel.get_token());
        } catch (...) { failed("无法启动更新检查"); }
    }
    void failed(std::string message) {
        status=std::move(message);
        stage=Stage::idle;
        release={};
        requested=shown=false;
    }
    void poll(bool enabled,const std::string& account) {
        if (session()!=login) {
            if (job.valid()) {
                cancel.request_stop();
                if (job.wait_for(0s)!=std::future_status::ready) return;
                job={};
            }
            cancel_install();
            cancel=std::stop_source{};
            login=session();
            seen={};
            next=Clock::now()+5s;
            failed("尚未检查");
            return;
        }
        if (!login) return;
        if (account!=seen.account) {
            seen.bind(account);
            ++revision;
            requested=shown=false;
        }
        if (!job.valid()) {
            if (online && enabled && login && Clock::now()>=next) {
                // Recheck a deferred offer on the next day, never while the
                // user is reading or confirming a particular version.
                if (stage==Stage::offer && !shown && !requested) failed("尚未检查");
                if (stage==Stage::idle) start();
            }
            return;
        }
        if (job.wait_for(0s)!=std::future_status::ready) return;
        try {
            auto result=job.get();
            if (stage==Stage::checking) {
                if (!result.release) { failed(result.message); return; }
                status=std::move(result.message);
                release=std::move(*result.release);
                stage=Stage::offer;
                ++revision;
            } else if (cancel.stop_requested()) {
                cancel_install();
                cancel=std::stop_source{};
                failed("已取消更新");
            } else if (!result.message.empty()) failed(result.message);
            else {
                stage=Stage::prepared;
                status="更新已就绪，正在重启…";
            }
        } catch (...) {
            if (cancel.stop_requested()) cancel=std::stop_source{};
            failed("更新失败，请检查可用空间和访问权限");
        }
    }
};
Controller state;
} // namespace

View view(int) {
    View result;
    result.current=current;
    result.automatic=online;
    result.version=state.release.version;
    result.notes=state.release.notes;
    result.status=state.status;
    result.busy=state.stage!=Stage::idle && state.stage!=Stage::offer;
    result.available=state.stage==Stage::offer;
    if (result.available) result.action="查看更新";
    else if (!result.busy && online && session()) result.action="检查更新";
    if (state.stage==Stage::installing) {
        result.progress=static_cast<int>(100*state.progress.load());
        if (result.progress==100) result.status="正在准备安装…";
    }
    return result;
}
void activate() {
    if (state.login!=session() || state.shown) return;
    if (state.stage==Stage::offer) state.requested=true;
    else state.start();
}
Notice notice() {
    if (!state.login || state.login!=session() || state.seen.account.empty()) return {};
    Notice result;
    result.status=state.status;
    result.busy=state.stage!=Stage::idle && state.stage!=Stage::offer;
    if (state.stage==Stage::offer) {
        result.version=state.release.version;
        result.revision=state.revision;
        result.unread=state.seen.version!=result.version;
    }
    return result;
}
void open_notice(const Notice& displayed) {
    if (displayed.revision && displayed.revision==notice().revision) activate();
}
void mark_read(const Notice& displayed) {
    if (displayed.unread && displayed==notice()) state.seen.read(displayed.version);
}
void tick(bool automatic,const std::string& account) { state.poll(automatic,account); }
bool prompt(bool can_prompt) {
    // Never revive a click after its originating sheet has been dismissed.
    if (!std::exchange(state.requested,false) || !can_prompt || state.stage!=Stage::offer ||
        state.shown || state.login!=session()) return false;
    state.shown=true;
    state.seen.read(state.release.version);
    return true;
}
bool accept() {
    if (state.stage!=Stage::offer || !state.shown || state.login!=session()) return false;
    state.stage=Stage::installing;
    state.status="正在下载更新…";
    state.progress.store(0);
    try {
        state.job=std::async(std::launch::async,install,state.release,state.login,state.cancel.get_token(),std::ref(state.progress));
        return true;
    } catch (...) { state.failed("无法启动更新"); return false; }
}
void defer() {
    state.requested=state.shown=false;
}
void stop() {
    if (state.stage==Stage::installing) {
        state.cancel.request_stop();
        state.status="正在取消更新…";
        cancel_install();
    }
}
bool ready() { return state.stage==Stage::prepared && state.login==session(); }
void cancel_exit() {
    cancel_install();
    state.failed("未能安全退出，已取消安装");
}
void shutdown() {
    if (ready()) commit_install();
    else {
        state.cancel.request_stop();
        if (state.job.valid()) state.job.wait();
        cancel_install();
    }
}
std::string startup_message() { return take_install_message(); }
} // namespace relay_update
