#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "app_data_dir.h"
#include "transfer_queue.h"
#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <json.hpp>
#include <map>

namespace station {
namespace {
namespace fs=std::filesystem;
using nlohmann::json;
using Phase=TransferPhase;

// Encrypt the complete manifest, including local paths. The entropy also
// binds it to this server + authenticated principal if the file is moved.
struct Store {
    fs::path directory;
    BYTE key[32]{};
    static constexpr DWORD limit=128u*1024*1024;
    bool init(const std::string& server,const std::string& account) {
        if (server.empty() || account.empty()) return false;
        auto input=json::array({"Relay transfers v1",server,account}).dump();
        if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE,nullptr,0,reinterpret_cast<PUCHAR>(input.data()),
                       ULONG(input.size()),key,sizeof(key))<0) return false;
        std::wstring name;
        for (auto b:key) {
            constexpr auto hex=L"0123456789abcdef";
            name+=hex[b>>4];
            name+=hex[b&15];
        }
        const auto size=GetEnvironmentVariableW(L"LOCALAPPDATA",nullptr,0);
        if (!size) return false;
        std::wstring base(size,L'\0');
        const auto n=GetEnvironmentVariableW(L"LOCALAPPDATA",base.data(),size);
        if (!n || n>=size) return false;
        base.resize(n);
        if (!fs::path(base).is_absolute()) return false;
        directory=fs::path(base)/station::app_data_dir/L"transfers"/name;
        return true;
    }
    bool write(std::string plain) {
        if (plain.empty() || plain.size()>limit) return false;
        DATA_BLOB in{DWORD(plain.size()),reinterpret_cast<BYTE*>(plain.data())}, out{}, entropy{sizeof(key),key};
        if (!CryptProtectData(&in,L"Relay Transfers",&entropy,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&out)) return false;
        const std::unique_ptr<void,decltype(&LocalFree)> bytes(out.pbData,LocalFree);
        if (out.cbData>limit) return false;
        std::error_code ec;
        fs::create_directories(directory,ec);
        if (ec) return false;
        // Independent records allow two running instances to quit in either order.
        auto path=directory/(L"tasks-"+std::to_wstring(GetCurrentProcessId())+L"-"+
                             std::to_wstring(GetTickCount64())+L".bin");
        const fs::path tmp=path.wstring()+L".tmp";
        const auto handle=CreateFileW(tmp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
        if (handle==INVALID_HANDLE_VALUE) return false;
        DWORD n=0;
        const bool written=WriteFile(handle,out.pbData,out.cbData,&n,nullptr) && n==out.cbData && FlushFileBuffers(handle);
        CloseHandle(handle);
        if (written && MoveFileExW(tmp.c_str(),path.c_str(),MOVEFILE_WRITE_THROUGH)) return true;
        DeleteFileW(tmp.c_str());
        return false;
    }
    bool read(const fs::path& path,json& tasks) {
        // Only the instance which successfully claims the record may enqueue
        // it. Leave unreadable or unsupported files untouched.
        const auto handle=CreateFileW(path.c_str(),GENERIC_READ|DELETE,0,nullptr,OPEN_EXISTING,
                                      FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        if (handle==INVALID_HANDLE_VALUE) return false;
        const std::unique_ptr<void,decltype(&CloseHandle)> close(handle,CloseHandle);
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(handle,&info) || info.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)
            || info.nFileSizeHigh || !info.nFileSizeLow || info.nFileSizeLow>limit) return false;
        std::vector<BYTE> buffer(info.nFileSizeLow);
        DWORD n=0;
        if (!ReadFile(handle,buffer.data(),info.nFileSizeLow,&n,nullptr) || n!=buffer.size()) return false;
        DATA_BLOB in{n,buffer.data()},out{},entropy{sizeof(key),key};
        if (!CryptUnprotectData(&in,nullptr,&entropy,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&out)) return false;
        const std::unique_ptr<void,decltype(&LocalFree)> bytes(out.pbData,LocalFree);
        auto doc=json::parse(out.pbData,out.pbData+out.cbData,nullptr,false);
        if (!doc.is_object() || !doc["tasks"].is_array() ||
            (doc["version"]!=1 && doc["version"]!=2 && doc["version"]!=3 && doc["version"]!=4)) return false;
        FILE_DISPOSITION_INFO remove{TRUE};
        if (!SetFileInformationByHandle(handle,FileDispositionInfo,&remove,sizeof(remove))) return false;
        tasks=std::move(doc["tasks"]);
        return true;
    }
};
std::string utf8(const fs::path& path) {
    const auto u=fs::absolute(path).u8string();
    return {u.begin(),u.end()};
}
json stamp_record(const UploadStamp& s) {
    return {s.volume,s.index,s.size,s.created,s.written,s.changed};
}
bool read_stamp(const json& record,std::optional<UploadStamp>& out) {
    if (!record.is_array() || record.size()!=6 ||
        !std::all_of(record.begin(),record.end(),[](const json& v){ return v.is_number_integer(); })) return false;
    UploadStamp s{record[0].get<std::uint32_t>(),record[1].get<std::uint64_t>(),record[2].get<std::uint64_t>(),
                  record[3].get<std::int64_t>(),record[4].get<std::int64_t>(),record[5].get<std::int64_t>()};
    if (!s.size || stamp_record(s).dump()!=record.dump()) return false;
    out=s;
    return true;
}
// Keep older manifests readable. Only anonymous downloads require v4,
// distinguishing them from a publisher literally named "匿名用户".
json download_identity(const fs_api::FileEntry& f,int& version) {
    if (f.public_owner.empty()) return f.id;
    if (f.anonymous) {
        version=4;
        return {{"id",f.id},{"anonymous",true},{"published_at",f.published_at}};
    }
    version=std::max(version,3);
    return {{"id",f.id},{"owner",f.public_owner},{"published_at",f.published_at}};
}
bool read_identity(const json& key,fs_api::FileEntry& f) {
    if (key.is_string()) f.id=key.get<std::string>();
    else {
        if (!key.is_object() || !key.contains("id") || !key.at("id").is_string() ||
            !key.contains("published_at") || !key.at("published_at").is_number_integer()) return false;
        f.id=key.at("id").get<std::string>();
        if (key.contains("anonymous")) {
            if (key.at("anonymous")!=true || key.contains("owner")) return false;
            f.anonymous=true;
            f.public_owner=fs_api::anonymous_publisher;
        } else {
            if (!key.contains("owner") || !key.at("owner").is_string()) return false;
            f.public_owner=key.at("owner").get<std::string>();
        }
        f.published_at=key.at("published_at").get<long long>();
        if (f.public_owner.empty() || f.published_at<=0) return false;
        f.is_public=true;
    }
    return !f.id.empty() && f.id!="." && f.id!="..";
}
json tree_record(const TreeDownload& request,int& version) {
    const auto& root=request.root;
    json dirs=json::array(),files=json::array();
    for (const auto& d:request.tree.folders) dirs.push_back({d.parent,d.name});
    for (const auto& [parent,f]:request.tree.files)
        files.push_back({parent,download_identity(f,version),f.name,f.size_bytes,f.updated_at});
    return {{"target",{root.volume,root.index,root.created}},{"folders",std::move(dirs)},{"files",std::move(files)}};
}
std::shared_ptr<TreeDownload> read_tree(const json& src) try {
    auto result=std::make_shared<TreeDownload>();
    const auto& id=src.at("target");
    result->root={id.at(0).get<std::uint32_t>(),id.at(1).get<std::uint64_t>(),id.at(2).get<std::uint64_t>()};
    auto& tree=result->tree;
    if (!src.at("folders").is_array() || src.at("folders").empty() || !src.at("files").is_array()) return {};
    for (const auto& d:src.at("folders")) {
        const auto parent=d.at(0).get<std::size_t>();
        if (parent>tree.folders.size()) return {};
        tree.folders.push_back({parent,d.at(1).get<std::string>()});
    }
    for (const auto& item:src.at("files")) {
        const auto parent=item.at(0).get<std::size_t>();
        if (parent>tree.folders.size()) return {};
        fs_api::FileEntry file{"",item.at(2).get<std::string>()};
        if (!read_identity(item.at(1),file)) return {};
        file.size_bytes=item.at(3).get<long long>();
        file.updated_at=item.at(4).get<long long>();
        tree.files.push_back({parent,std::move(file)});
    }
    return result;
} catch (const json::exception&) {
    // An invalid directory entry must not prevent the next independent task
    // in the same encrypted record from being restored.
    return {};
}
} // namespace

bool TransferQueue::save_and_stop() {
    if (suspended) return true;
    auto& e=*entries;
    // Stop all workers first, then collect their results. A final response or
    // successful MoveFileEx can still win the race against cancellation.
    for (auto& t:e.active) t.job.cancel();
    while (!e.active.empty()) {
        auto t=take(e.active,std::prev(e.active.end()));
        const auto reply=t.job.result();
        if (!reply.failed || t.row.stopping()) {
            finish(std::move(t));
            continue;
        }
        t.row.percent=std::clamp(int(t.job.progress()*100),0,99);
        t.row.phase=Phase::waiting;
        t.job={};
        e.waiting(t.row.uploading).push_front(std::move(t));
    }
    if (!e.cleaning.empty() && e.cleaning.front().job.active()) {
        auto t=take(e.cleaning,e.cleaning.begin());
        auto reply=t.job.result();
        if (reply.failed) {
            t.job={};
            fail(std::move(t),std::move(reply.message));
        }
    }
    suspended=true;
    if (!rows.size()) { rows.reset(); return true; }
    try {
        Store store;
        json tasks=json::array();
        int version=1;
        std::map<const Preflight*,int> groups;
        for (const auto* list:{&e.paused,&e.cleaning,&e.failed,&e.uploads,&e.downloads}) {
            for (const auto& t:*list) {
                const auto& r=t.row;
                json j{{"order",r.id},{"upload",r.uploading},{"name",r.name},{"path",utf8(t.path)},
                       {"percent",r.percent},{"paused",r.paused()},{"error",r.error},{"cleanup",r.cleanup}};
                if (r.uploading) {
                    j["folder"]=t.folder;
                    j["retention"]=int(t.retention);
                    if (t.tag!=-1) j["tag"]=t.tag;
                    if (t.directory_import) j["directory_import"]=true;
                    if (t.import_stamp) j["import_stamp"]=stamp_record(*t.import_stamp);
                    if (t.tree) {
                        j["directories"]=t.tree->directories;
                        auto& pending=j["sources"]=json::array();
                        for (const auto& source:t.tree->files) {
                            json item{utf8(source.path),source.relative};
                            if (source.stamp) item.push_back(stamp_record(*source.stamp));
                            pending.push_back(std::move(item));
                        }
                    }
                    if (t.check) j["group"]=groups.try_emplace(t.check.get(),r.id).first->second;
                    for (const auto& path:t.rejected) j["rejected"].push_back(utf8(path));
                    if (t.upload) j["checkpoint"]=fs_api::transfer_checkpoint(*t.upload);
                } else if (t.local_tree) {
                    // Older versions must leave an unexpanded tree untouched.
                    version=std::max(version,2);
                    j["download_tree"]=tree_record(*t.local_tree,version);
                } else {
                    j["id"]=download_identity(t.remote,version);
                    if (t.remote.name!=r.name) j["filename"]=t.remote.name;
                    j["size"]=t.remote.size_bytes;
                    j["updated"]=t.remote.updated_at;
                    if (t.download) j["checkpoint"]=fs_api::transfer_checkpoint(*t.download);
                }
                if (t.unavailable) j["checkpoint"]=*t.unavailable;
                tasks.push_back(std::move(j));
            }
        }
        if (store.init(server,account) && store.write(json{{"version",version},{"tasks",std::move(tasks)}}.dump())) {
            for (auto* list:{&e.downloads,&e.paused,&e.failed})
                for (auto& t:*list) if (t.download) fs_api::retain_download(*t.download);
            rows.reset();
            return true;
        }
    } catch (const std::exception&) {}
    // Persistence failed. Keep the live queue usable so the user can retry.
    suspended=false;
    for (auto& gate:cooldown) gate={};
    rows.reset();
    fill_slots();
    return false;
}

bool TransferQueue::restore_session(const std::string& login) {
    if (!account.empty() || rows.size()!=0 || login.empty() || !fs_api::logged_in() ||
        login!=fs_api::current_user()) return false;
    account=login;
    server=fs_api::base_url();
    Store store;
    if (!store.init(server,account)) return false;
    bool ok=true;
    auto& e=*entries;
    try {
        if (!fs::exists(store.directory)) return true;
        for (const auto& file:fs::directory_iterator(store.directory)) {
            const auto& path=file.path();
            if (path.extension()!=L".bin" || !path.filename().native().starts_with(L"tasks-")) continue;
            json saved;
            if (!store.read(path,saved)) { ok=false; continue; }
            const auto base=next_id-1;
            std::map<int,std::pair<std::shared_ptr<Preflight>,std::vector<Path>>> batches;
            for (const auto& j:saved) {
                Task t{};
                const int order=j.at("order");
                if (order<1 || order>=INT_MAX-base) { ok=false; continue; }
                next_id=(std::max)(next_id,base+order+1);
                auto& r=t.row;
                r.id=base+order;
                r.uploading=j.at("upload");
                r.name=j.at("name").get<std::string>();
                t.path=fs::u8path(j.at("path").get<std::string>());
                if (!t.path.is_absolute()) { ok=false; continue; }
                r.percent=j.at("percent");
                r.error=j.at("error").get<std::string>();
                r.cleanup=j.at("cleanup");
                const auto checkpoint=j.value("checkpoint",std::string{});
                if (r.uploading) {
                    t.folder=j.at("folder").get<std::string>();
                    t.tag=j.value("tag",-1);
                    t.directory_import=j.value("directory_import",false);
                    if (j.contains("import_stamp") &&
                        (!t.directory_import || !read_stamp(j.at("import_stamp"),t.import_stamp))) {
                        ok=false; continue;
                    }
                    const int retention=j.at("retention");
                    if (!valid_retention(retention)) { ok=false; continue; }
                    t.retention=UploadRetention(retention);
                    if (j.contains("directories")) {
                        auto tree=std::make_shared<FolderBatch>();
                        j.at("directories").get_to(tree->directories);
                        if (tree->directories.empty() || !j.at("sources").is_array() ||
                            j.contains("group") || j.contains("rejected") || r.cleanup || !checkpoint.empty()) {
                            ok=false; continue;
                        }
                        bool valid=true;
                        for (const auto& source:j.at("sources")) {
                            // Legacy manifests contained only the two paths.
                            std::optional<UploadStamp> stamp;
                            if (!source.is_array() || (source.size()!=2 &&
                                (source.size()!=3 || !read_stamp(source.at(2),stamp)))) { valid=false; break; }
                            auto file=fs::u8path(source.at(0).get<std::string>());
                            auto relative=source.at(1).get<std::string>();
                            if (!file.is_absolute() || relative.empty() || relative.ends_with('/') ||
                                file.filename()!=fs::u8path(relative).filename()) { valid=false; break; }
                            tree->files.push_back({std::move(file),std::move(relative),stamp});
                        }
                        if (!valid) { ok=false; continue; }
                        t.tree=std::move(tree);
                        r.directory=true;
                    }
                    if (j.contains("rejected"))
                        for (const auto& p:j["rejected"]) t.rejected.push_back(fs::u8path(p.get<std::string>()));
                    if (j.contains("group")) {
                        auto& [check,paths]=batches[j["group"].get<int>()];
                        if (!check) check=std::make_shared<Preflight>();
                        t.check=check;
                        paths.push_back(t.path);
                    }
                } else if (j.contains("download_tree")) {
                    t.local_tree=read_tree(j.at("download_tree"));
                    if (!t.local_tree || !checkpoint.empty() || r.cleanup) { ok=false; continue; }
                    r.directory=true;
                } else {
                    if (!read_identity(j.at("id"),t.remote)) { ok=false; continue; }
                    t.remote.name=j.value("filename",r.name);
                    t.remote.size_bytes=j.at("size");
                    t.remote.updated_at=j.at("updated");
                    if (!destinations->claim(t.path.lexically_normal())) { ok=false; continue; }
                }
                if (!open_checkpoint(t,checkpoint)) {
                    t.unavailable=checkpoint;
                    if (!j.value("paused",false)) r.error=missing_checkpoint;
                }
                if (!r.error.empty()) {
                    r.phase=Phase::failed;
                    e.failed.push_back(std::move(t));
                } else if (r.cleanup) {
                    discard(std::move(t));
                } else if (j.value("paused",false)) {
                    r.phase=Phase::paused;
                    e.paused.push_back(std::move(t));
                } else {
                    e.waiting(r.uploading).push_back(std::move(t));
                }
            }
            for (auto& [id,batch]:batches)
                batch.first->result=std::async(std::launch::async,validate,std::move(batch.second)).share();
        }
    } catch (const std::exception&) { ok=false; }
    rows.reset();
    fill_slots();
    return ok;
}

} // namespace station
