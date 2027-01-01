#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "login_memory.h"
#include "server_config.h"
#include <bcrypt.h>
#include <wincrypt.h>
#include <algorithm>
#include <memory>
#include <vector>

namespace station::login_memory {
namespace {
namespace fs = std::filesystem;
constexpr DWORD limit=64*1024;
struct ProtectedBuffer {
    DATA_BLOB blob{};
    ~ProtectedBuffer() {
        if (!blob.pbData) return;
        SecureZeroMemory(blob.pbData,blob.cbData);
        LocalFree(blob.pbData);
    }
};

// Bind the encrypted pair to this edition and the entire normalized URL,
// including scheme, port and path. The filename contains neither login field.
struct Record {
    BYTE key[32]{};
    fs::path path;
    bool init(const std::string& server) {
        const auto dir=server_config::directory();
        if (dir.empty() || server.empty() || server_config::normalize(server)!=server) return false;
        std::wstring scope=std::wstring(app_data_dir)+L"/login/v1/";
        scope.append(server.begin(),server.end());
        if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE,nullptr,0,reinterpret_cast<PUCHAR>(scope.data()),
                       ULONG(scope.size()*sizeof(wchar_t)),key,sizeof(key))<0) return false;
        std::wstring name;
        for (BYTE b:key) {
            constexpr auto hex=L"0123456789abcdef";
            name+=hex[b>>4];
            name+=hex[b&15];
        }
        path=dir/L"logins"/(name+L".bin");
        return true;
    }
    bool erase() const {
        if (DeleteFileW(path.c_str())) return true;
        const auto error=GetLastError();
        return error==ERROR_FILE_NOT_FOUND || error==ERROR_PATH_NOT_FOUND;
    }
    // Legacy records contain just account NUL password. Only a successful
    // interactive opt-in appends NUL token to the encrypted payload.
    bool write(const std::string& account,const std::string& password,std::string_view token={}) {
        if (account.empty() || account.size()+password.size()+token.size()+2>limit ||
            account.find('\0')!=account.npos || password.find('\0')!=password.npos ||
            token.find('\0')!=token.npos || (!token.empty() && password.empty())) return false;
        std::vector<BYTE> data(account.size()+1+password.size()+(token.empty() ? 0 : 1+token.size()));
        std::copy(account.begin(),account.end(),data.begin());
        std::copy(password.begin(),password.end(),data.begin()+account.size()+1);
        if (!token.empty()) std::copy(token.begin(),token.end(),data.end()-token.size());
        DATA_BLOB plain{DWORD(data.size()),data.data()},entropy{sizeof(key),key};
        ProtectedBuffer out;
        const auto ok=CryptProtectData(&plain,nullptr,&entropy,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&out.blob);
        SecureZeroMemory(data.data(),data.size());
        if (!ok || out.blob.cbData>limit) return false;
        fs::create_directories(path.parent_path());
        auto tmp=path;
        tmp+=L"."+std::to_wstring(GetCurrentProcessId())+L"."+std::to_wstring(GetTickCount64())+L".tmp";
        const auto handle=CreateFileW(tmp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
        if (handle==INVALID_HANDLE_VALUE) return false;
        DWORD n=0;
        const bool written=WriteFile(handle,out.blob.pbData,out.blob.cbData,&n,nullptr) &&
                           n==out.blob.cbData && FlushFileBuffers(handle);
        CloseHandle(handle);
        if (written && MoveFileExW(tmp.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))
            return true;
        DeleteFileW(tmp.c_str());
        return false;
    }
    // Missing records are normal. A damaged record never populates either field.
    bool read(Form& form,Session* session=nullptr) {
        const auto h=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_DELETE,nullptr,
                                 OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        if (h==INVALID_HANDLE_VALUE) {
            const auto error=GetLastError();
            return error==ERROR_FILE_NOT_FOUND || error==ERROR_PATH_NOT_FOUND;
        }
        const std::unique_ptr<void,decltype(&CloseHandle)> handle(h,CloseHandle);
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(h,&info) ||
            (info.dwFileAttributes&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY)) ||
            info.nFileSizeHigh || !info.nFileSizeLow || info.nFileSizeLow>limit) return false;
        std::vector<BYTE> data(info.nFileSizeLow);
        DWORD n=0;
        if (!ReadFile(h,data.data(),DWORD(data.size()),&n,nullptr) || n!=data.size()) return false;
        DATA_BLOB in{n,data.data()},entropy{sizeof(key),key};
        ProtectedBuffer out;
        if (!CryptUnprotectData(&in,nullptr,&entropy,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&out.blob) ||
            !out.blob.cbData || out.blob.cbData>limit) return false;
        const std::string_view text(reinterpret_cast<char*>(out.blob.pbData),out.blob.cbData);
        const auto split=text.find('\0');
        if (!split || split==text.npos) return false;
        const auto next=text.find('\0',split+1);
        if (next!=text.npos && (next==split+1 || next+1==text.size() || text.find('\0',next+1)!=text.npos))
            return false;
        if (session && next!=text.npos) {
            session->user=text.substr(0,split);
            session->token=text.substr(next+1);
        }
        form.account=text.substr(0,split);
        form.password=text.substr(split+1,next==text.npos ? text.npos : next-split-1);
        form.auto_login=next!=text.npos;
        form.remember_account=true;
        form.remember_password=form.autofilled=!form.password.empty();
        return true;
    }
};
} // namespace

Form load(const std::string& server) {
    Form form{server};
    try {
        Record record;
        if (record.init(server)) record.read(form);
    } catch (...) { return Form{server}; }
    return form;
}

bool forget_password(const std::string& server,const std::string& account) try {
    Record record;
    Form saved;
    if (!record.init(server)) return false;
    // Explicit opt-out applies to the whole server slot, including a corrupt
    // record. A password reset must first verify the slot's account.
    if (!record.read(saved)) return account.empty() && record.erase();
    if (!saved.remember_password || (!account.empty() && account!=saved.account)) return true;
    saved.clear_password();
    // Prefer removing the whole pair to leaving a revoked password on disk.
    return record.write(saved.account,{}) || record.erase();
} catch (...) { return false; }

Session saved_session(const std::string& server) try {
    Record record;
    Form form;
    Session result;
    if (!record.init(server) || !record.read(form,&result)) return {};
    form.clear_password();
    return result;
} catch (...) { return {}; }

bool forget_session(const std::string& server,const std::string& token) try {
    Record record;
    Form form;
    Session saved;
    if (!record.init(server)) return false;
    if (!record.read(form,&saved)) return token.empty() && record.erase();
    // Logout or expiry in an older instance must not clear a newer login.
    const bool remove=form.auto_login && (token.empty() || token==saved.token);
    const bool ok=!remove || record.write(form.account,form.password) || record.erase();
    form.clear_password();
    return ok;
} catch (...) { return false; }

bool Form::save(const std::string& user,const std::string& token) const try {
    Record record;
    if (!record.init(server)) return false;
    if (!remember_account) return record.erase();
    if (!remember_password) return record.write(user,{});
    if (!auto_login) return record.write(user,password);
    return !token.empty() && record.write(user,password,token);
} catch (...) { return false; }

void Form::clear_password() {
    if (!password.empty()) SecureZeroMemory(password.data(),password.size());
    password.clear();
    autofilled=false;
}

void Form::edit_account(std::string value) {
    if (value==account) return;
    if (autofilled) {
        clear_password();
        remember_password=auto_login=false;
    }
    account=std::move(value);
}

void Form::edit_password(std::string value) {
    if (value==password) return;
    clear_password();
    password=std::move(value);
}

bool Form::toggle_account() try {
    if (remember_account) {
        // Even a read-only profile must not cause the next successful login
        // to save a new password against the user's choice.
        remember_account=remember_password=auto_login=false;
        if (autofilled) clear_password();
        Record record;
        return server.empty() || (record.init(server) && record.erase());
    }
    remember_account=true;
    return true;
} catch (...) { return false; }

bool Form::toggle_password() {
    if (remember_password) {
        remember_password=auto_login=false;
        if (autofilled) clear_password();
        return server.empty() || forget_password(server,{});
    }
    remember_account=remember_password=true;
    return true;
}

bool Form::toggle_auto() {
    if (auto_login) {
        auto_login=false;
        return server.empty() || forget_session(server,{});
    }
    remember_account=remember_password=auto_login=true;
    return true;
}
} // namespace station::login_memory
