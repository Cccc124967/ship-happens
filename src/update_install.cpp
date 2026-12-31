#include "update_install.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>

#include <array>
#include <charconv>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>

namespace relay_update {
namespace {
namespace fs = std::filesystem;
constexpr auto program = L"FileStationDesktop.exe";

struct Handle {
    HANDLE value{};
    ~Handle() { close(); }
    Handle() = default;
    explicit Handle(HANDLE handle) : value(handle) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    explicit operator bool() const { return value && value != INVALID_HANDLE_VALUE; }
    void close() { if (*this) CloseHandle(std::exchange(value,nullptr)); }
};

struct Installation {
    Handle ready, commit, cancel, process;
    fs::path helper;
    bool prepared = false;
};
std::mutex guard;
std::shared_ptr<Installation> active;

bool dotted_version(std::string_view version) {
    for (int i=0; i<3; ++i) {
        const auto dot = version.find('.');
        if ((dot==version.npos) != (i==2)) return false;
        const auto part = version.substr(0,dot);
        if (part.empty() || (part.size()>1 && part.front()=='0')) return false;
        unsigned short value;
        const auto end=part.data()+part.size();
        const auto parsed=std::from_chars(part.data(),end,value);
        if (parsed.ec!=std::errc{} || parsed.ptr!=end) return false;
        if (i<2) version.remove_prefix(dot+1);
    }
    return true;
}

bool hex(std::string_view text, size_t size) {
    return text.size()==size && text.find_first_not_of("0123456789abcdefABCDEF")==text.npos;
}

bool plain_file(fs::path path) {
    const auto& text=path.native();
    if (text.size()<4 || text[1]!=L':' || text[2]!=L'\\' || text.find_first_of(L":\"\r\n",2)!=text.npos ||
        !path.is_absolute() || path.lexically_normal()!=path) return false;
    const auto drive=GetDriveTypeW(path.root_path().c_str());
    if (drive!=DRIVE_FIXED && drive!=DRIVE_REMOVABLE) return false;
    bool directory=false;
    for (;;) {
        const DWORD attributes=GetFileAttributesW(path.c_str());
        if (attributes==INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            bool(attributes & FILE_ATTRIBUTE_DIRECTORY)!=directory) return false;
        if (path==path.root_path()) return true;
        directory=true;
        path=path.parent_path();
    }
}

fs::path install_dir() {
    std::wstring path(32768,L'\0');
    const auto size=GetModuleFileNameW(nullptr,path.data(),DWORD(path.size()));
    if (!size || size>=path.size()) return {};
    path.resize(size);
    const fs::path exe(path);
    if (exe.filename()!=program || !plain_file(exe)) return {};
    return exe.parent_path();
}

std::wstring make_token() {
    std::array<unsigned char,16> bytes{};
    if (BCryptGenRandom(nullptr,bytes.data(),ULONG(bytes.size()),BCRYPT_USE_SYSTEM_PREFERRED_RNG)!=0) return {};
    std::wstring token;
    constexpr auto digits=L"0123456789abcdef";
    for (auto value:bytes) {
        token+=digits[value>>4];
        token+=digits[value&15];
    }
    return token;
}

bool new_event(Handle& handle,const std::wstring& name) {
    handle.value=CreateEventW(nullptr,TRUE,FALSE,name.c_str());
    return handle && GetLastError()!=ERROR_ALREADY_EXISTS;
}

// The helper is a locally compiled .NET Framework executable. Hold its file
// read-only while Windows loads it. Never run anything from the ZIP here.
bool write_helper(const fs::path& path,Handle& lock) {
    const auto id=FindResourceW(nullptr,MAKEINTRESOURCEW(401),MAKEINTRESOURCEW(10));
    if (!id) return false;
    const auto size=SizeofResource(nullptr,id);
    const auto resource=LoadResource(nullptr,id);
    const auto bytes=resource ? LockResource(resource) : nullptr;
    if (!bytes || !size) return false;
    Handle file(CreateFileW(path.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr));
    DWORD count=0;
    if (!file || !WriteFile(file.value,bytes,size,&count,nullptr) || count!=size) return false;
    file.close();
    lock.value=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    std::string copy(size,'\0');
    return lock && GetFileSize(lock.value,nullptr)==size && ReadFile(lock.value,copy.data(),size,&count,nullptr) &&
           count==size && copy==std::string_view(static_cast<const char*>(bytes),size);
}

// A running helper cannot remove its own executable. A cancelled install is
// cleaned by the old client, a completed one by the restarted client.
void cleanup_helper(const fs::path& helper) noexcept {
    try {
        if (helper.empty() || !plain_file(helper)) return;
        const auto dir=helper.parent_path();
        if (DeleteFileW(helper.c_str())) { RemoveDirectoryW(dir.c_str()); return; }
        std::thread([helper,dir] {
            try {
                for (int i=0;i<100;++i) {
                    Sleep(100);
                    if (!plain_file(helper)) break;
                    if (DeleteFileW(helper.c_str())) { RemoveDirectoryW(dir.c_str()); break; }
                }
            } catch (...) {}
        }).detach();
    } catch (...) {}
}

std::string launch(const std::shared_ptr<Installation>& state,const fs::path& zip,
                   const std::string& digest,const std::string& version,const std::wstring& token) {
    const auto root=install_dir();
    if (root.empty() || !plain_file(zip)) return "请将程序和更新包放在本地普通目录中，再试一次";
    wchar_t system[MAX_PATH]{};
    if (const auto n=GetSystemDirectoryW(system,MAX_PATH); !n || n>=MAX_PATH) return "找不到 Windows 系统目录";
    const auto dir=root/(L".relay-"+token);
    const auto exe=dir/L"apply_update.exe";
    state->helper=exe;
    // No command interpreter or elevation verb.
    // Apart from the quoted local paths, all arguments are fixed or numeric.
    auto command=L"\""+exe.wstring()+L"\" "+std::to_wstring(GetCurrentProcessId())+L" "+program+L" \""+zip.wstring()+
        L"\" "+std::wstring(digest.begin(),digest.end())+L" "+std::wstring(version.begin(),version.end())+L" "+token;
    if (!CreateDirectoryW(dir.c_str(),nullptr)) return "无法写入程序目录，请将程序移至可写目录后更新";
    struct Stage {
        const fs::path& exe;
        const fs::path& dir;
        bool handed_off=false;
        ~Stage() {
            if (!handed_off) {
                cleanup_helper(exe);
                RemoveDirectoryW(dir.c_str());
            }
        }
    } stage{exe,dir};
    Handle lock;
    if (!write_helper(exe,lock)) return "无法准备内置更新助手";
    STARTUPINFOW startup{sizeof(STARTUPINFOW)};
    startup.dwFlags=STARTF_USESHOWWINDOW;
    startup.wShowWindow=SW_HIDE;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(exe.c_str(),command.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,
                        system,&startup,&process)) return "无法启动内置更新助手，请手动安装更新";
    CloseHandle(process.hThread);
    state->process.value=process.hProcess;
    const HANDLE waits[]={state->cancel.value,state->process.value,state->ready.value};
    const DWORD result=WaitForMultipleObjects(3,waits,FALSE,120000);
    lock.close();
    if (result==WAIT_OBJECT_0+2) {
        stage.handed_off=true;
        return {};
    }
    if (result!=WAIT_OBJECT_0+1) {
        SetEvent(state->cancel.value);
        // This runs on the preparation worker. Let the helper close the
        // read-locked ZIP before the caller removes its temporary download.
        WaitForSingleObject(state->process.value,15000);
        return result==WAIT_OBJECT_0 ? "已取消安装" : "更新助手准备超时，请稍后再试";
    }
    DWORD code=0;
    GetExitCodeProcess(state->process.value,&code);
    switch (code) {
    case 11: return "请检查当前程序的版本、安装目录和读写权限";
    case 12: return "更新包校验失败，请重新下载";
    case 13: return "更新包内容异常或磁盘空间不足";
    case 14: return "更新包的程序版本或版本分支不匹配";
    default: return "系统无法运行更新助手，请手动安装更新";
    }
}
}

std::string prepare_install(const fs::path& zip,const std::string& sha256,const std::string& version) {
    if (!dotted_version(version) || !hex(sha256,64)) return "无效的更新版本或校验值";
    std::shared_ptr<Installation> state;
    try {
        const auto token=make_token();
        const auto base=L"Local\\Relay-"+token;
        state=std::make_shared<Installation>();
        if (token.empty() || !new_event(state->ready,base+L"-ready") ||
            !new_event(state->commit,base+L"-commit") || !new_event(state->cancel,base+L"-cancel"))
            return "无法初始化更新助手";
        {
            std::lock_guard lock(guard);
            if (active) return "已有更新正在准备安装";
            active=state;
        }
        auto path=zip;
        auto error=launch(state,path.make_preferred(),sha256,version,token);
        std::lock_guard lock(guard);
        if (state!=active) {
            if (error.empty()) cleanup_helper(state->helper);
            return "已取消安装";
        }
        if (error.empty()) state->prepared=true;
        else active.reset();
        return error;
    } catch (...) {
        std::lock_guard lock(guard);
        if (state && active==state) {
            SetEvent(state->cancel.value);
            active.reset();
        }
        return "准备安装更新失败";
    }
}

void commit_install() {
    std::lock_guard lock(guard);
    if (active && active->prepared) SetEvent(active->commit.value);
}

void cancel_install() {
    std::shared_ptr<Installation> prepared;
    {
        std::lock_guard lock(guard);
        if (!active) return;
        SetEvent(active->cancel.value);
        if (active->prepared) prepared=active;
        active.reset();
    }
    if (prepared) {
        // During shutdown a background cleaner may no longer get a turn.
        WaitForSingleObject(prepared->process.value,250);
        cleanup_helper(prepared->helper);
    }
}

std::string take_install_message() {
    const auto root=install_dir();
    if (root.empty()) return {};
    const auto path=root/(std::wstring(L".")+program+L".relay-update");
    Handle file(CreateFileW(path.c_str(),GENERIC_READ|DELETE,0,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr));
    if (!file) return {};
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file.value,&info) || info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT ||
        info.nNumberOfLinks!=1 || info.nFileSizeHigh || info.nFileSizeLow>128) return {};
    std::string text(info.nFileSizeLow,'\0');
    DWORD count=0;
    if (!ReadFile(file.value,text.data(),DWORD(text.size()),&count,nullptr) || count!=text.size()) return {};
    constexpr std::string_view prefix="RelayUpdate/1 ";
    const auto split=text.rfind(' ');
    if (!text.starts_with(prefix) || split<=prefix.size()) return {};
    const auto version=text.substr(split+1);
    if (!dotted_version(version)) return {};
    const auto sep=text.find('-',prefix.size());
    if (sep>=split) return {};
    const auto token=text.substr(sep+1,split-sep-1);
    if (!hex(token,32)) return {};
    const auto status=text.substr(prefix.size(),sep-prefix.size());
    std::string message;
    if (status=="ok") message="已更新至 "+version;
    else if (status=="rollback") message="安装 "+version+" 失败，已恢复原版本。请关闭其他实例后重试";
    else if (status=="recovery")
        message="更新未完成，原文件备份位于程序目录下的 .relay-"+token+"\\old";
    else return {};
    cleanup_helper(root/(".relay-"+token)/L"apply_update.exe");
    FILE_DISPOSITION_INFO remove{TRUE};
    SetFileInformationByHandle(file.value,FileDispositionInfo,&remove,sizeof(remove));
    return message;
}
}
