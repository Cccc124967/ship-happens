#include "relay_update.h"
#include "update_manifest.h"
#include "update_signature.h"
#include "update_install.h"
#include "http_client.h"
#include "transfer_io.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <future>
#include <utility>
#include <windows.h>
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

enum class Stage { idle, checking, offer, installing, prepared };
struct Controller {
    Stage stage=Stage::idle;
    std::string status=online ? "尚未检查" : "尚未配置更新仓库";
    Release release;
    std::uint64_t login=session();
    bool auto_check=false, announce=false, requested=false, shown=false;
    Clock::time_point next=Clock::now()+5s;
    std::stop_source cancel;
    std::atomic<float> progress{0};
    std::future<Result> job;

    void start(bool automatic) {
        if (job.valid() || stage!=Stage::idle) return;
        if (!online || !session()) return;
        login=session();
        auto_check=automatic;
        next=Clock::now()+24h;
        announce=requested=shown=false;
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
        announce=requested=shown=false;
    }
    void poll(bool enabled) {
        if (!enabled) announce=false;
        if (session()!=login) {
            if (job.valid()) {
                cancel.request_stop();
                if (job.wait_for(0s)!=std::future_status::ready) return;
                job={};
            }
            cancel_install();
            cancel=std::stop_source{};
            login=session();
            next=Clock::now()+5s;
            failed("尚未检查");
            return;
        }
        if (!job.valid()) {
            if (online && enabled && login && Clock::now()>=next) {
                // Recheck a deferred offer on the next day, never while the
                // user is reading or confirming a particular version.
                if (stage==Stage::offer && !shown && !requested) failed("尚未检查");
                if (stage==Stage::idle) start(true);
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
                announce=enabled && auto_check;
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
    if (state.stage==Stage::offer) state.requested=true;
    else state.start(false);
}
void tick(bool automatic) { state.poll(automatic); }
bool prompt(bool idle) {
    if (state.stage!=Stage::offer || state.login!=session() || !(state.requested || (state.announce && idle))) return false;
    state.announce=state.requested=false;
    state.shown=true;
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
    state.announce=state.requested=state.shown=false;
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
