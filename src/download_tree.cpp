#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "download_tree.h"
#include "transfer_checkpoint.h"
#include <algorithm>
#include <map>

namespace station {
namespace fs=std::filesystem;
namespace {
using Path=fs::path;
using Handle=std::unique_ptr<void,decltype(&CloseHandle)>;

std::optional<DirectoryIdentity> identity(HANDLE handle) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (handle==INVALID_HANDLE_VALUE || !GetFileInformationByHandle(handle,&info) ||
        !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
        return {};
    return DirectoryIdentity{info.dwVolumeSerialNumber,
        (std::uint64_t(info.nFileIndexHigh)<<32)|info.nFileIndexLow,
        (std::uint64_t(info.ftCreationTime.dwHighDateTime)<<32)|info.ftCreationTime.dwLowDateTime};
}

Handle open_directory(const Path& path,DWORD access) {
    if (!fs_api::checkpoint::safe_path(path,true)) return {nullptr,CloseHandle};
    auto h=CreateFileW(path.c_str(),access,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,
                       FILE_FLAG_BACKUP_SEMANTICS|FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    return {h==INVALID_HANDLE_VALUE ? nullptr : h,CloseHandle};
}

// A component is a name, never a path. Keep Windows-reserved names and
// invalid characters on the local side of the download boundary.
Path leaf_name(const std::string& name,bool directory) {
    if (!fs_api::valid_folder_name(name)) return directory ? L"文件夹" : L"download.bin";
    auto leaf=fs::u8path(name);
    if (!fs_api::checkpoint::regular_name(leaf.native())) return directory ? L"文件夹" : L"download.bin";
    return leaf;
}
Path numbered(const Path& leaf,std::size_t copy,bool directory) {
    if (copy==1) return leaf;
    const auto ext=directory ? std::wstring{} : leaf.extension().native();
    auto base=directory ? leaf.native() : leaf.stem().native();
    auto suffix=L" ("+std::to_wstring(copy)+L")"+ext;
    if (suffix.size()>=255) return {};
    if (base.size()+suffix.size()>255) {
        base.resize(255-suffix.size());
        if (!base.empty() && base.back()>=0xd800 && base.back()<=0xdbff) base.pop_back();
    }
    return base+suffix;
}

std::string prepare(const TreeDownload& request,PreparedTree& result,const Path& root,std::stop_token stop) {
    const auto& tree=request.tree;
    const auto root_lock=open_directory(root,FILE_READ_ATTRIBUTES);
    if (!root_lock || identity(root_lock.get())!=request.root) return "保存位置已变更，请重新拖出";
    result.created.reserve(tree.folders.size());
    result.files.reserve(tree.files.size());
    std::map<Path,std::size_t,DownloadPaths::Less> folder_copies,file_copies;
    const auto& paths=result.reservations;
    const auto place=[&](std::size_t parent,const std::string& name,bool folder)->std::string {
        if (parent>result.created.size()) return "文件夹层级无效，请刷新后重试";
        const auto& base=parent ? result.created[parent-1].first : root;
        const auto& stamp=parent ? result.created[parent-1].second : request.root;
        // Keep the immediate parent open without FILE_SHARE_DELETE while
        // claiming a child, then use the usual per-file destination snapshot.
        auto lock=open_directory(base,FILE_READ_ATTRIBUTES);
        if (!lock || identity(lock.get())!=stamp) return "保存位置已变更，请重新拖出";
        const auto leaf=leaf_name(name,folder);
        auto& copy=(folder ? folder_copies : file_copies)[base/leaf];
        for (;;) {
            if (stop.stop_requested()) return "已取消";
            const auto part=numbered(leaf,++copy,folder);
            if (part.empty()) return "文件名过长，请缩短后重试";
            const auto path=base/part;
            if (!paths->claim(path)) continue;
            if (folder) {
                const auto made=CreateDirectoryW(path.c_str(),nullptr);
                const auto error=made ? ERROR_SUCCESS : GetLastError();
                paths->release(path);
                if (!made && (error==ERROR_ALREADY_EXISTS || error==ERROR_FILE_EXISTS)) continue;
                if (!made) return "无法创建文件夹，请检查路径长度和写入权限 · "+name;
                const auto child=directory_identity(path);
                if (!child) return "无法核对新建文件夹 · "+name;
                result.created.emplace_back(path,*child);
                return {};
            }
            auto snapshot=std::make_shared<fs_api::DownloadResume>();
            if (fs_api::snapshot_new_download(*snapshot,path)) {
                const auto bytes=path.lexically_relative(root).generic_u8string();
                result.files.push_back({path,{bytes.begin(),bytes.end()},std::move(snapshot)});
                return {};
            }
            paths->release(path);
            if (GetFileAttributesW(path.c_str())!=INVALID_FILE_ATTRIBUTES) continue;
            return "无法准备文件，请检查路径长度和写入权限 · "+name;
        }
    };
    for (const auto& d:tree.folders) {
        if (auto error=place(d.parent,d.name,true); !error.empty()) return error;
    }
    for (const auto& f:tree.files) {
        if (f.file.id.empty() || f.file.id=="." || f.file.id=="..") return "文件标识无效，请刷新后重试";
        if (auto error=place(f.parent,f.file.name,false); !error.empty()) return error;
    }
    return {};
}
} // namespace

bool DownloadPaths::Less::operator()(const Path& a,const Path& b) const {
    return CompareStringOrdinal(a.c_str(),-1,b.c_str(),-1,TRUE)==CSTR_LESS_THAN;
}

std::optional<DirectoryIdentity> directory_identity(const Path& path) {
    const auto lock=open_directory(path,FILE_READ_ATTRIBUTES);
    return lock ? identity(lock.get()) : std::nullopt;
}

PreparedTree::~PreparedTree() {
    if (!reservations) return;
    for (const auto& item:files) reservations->release(item.path);
    for (auto i=created.rbegin();i!=created.rend();++i) {
        auto handle=open_directory(i->first,FILE_READ_ATTRIBUTES|DELETE);
        if (!handle || identity(handle.get())!=i->second) continue;
        // The OS refuses to remove a non-empty directory. Never recurse.
        FILE_DISPOSITION_INFO remove{TRUE};
        SetFileInformationByHandle(handle.get(),FileDispositionInfo,&remove,sizeof(remove));
    }
}

Job prepare_download_tree(std::shared_ptr<TreeDownload> request,Path root,std::shared_ptr<DownloadPaths> paths) {
    Job job;
    job.cancellation=std::stop_source{};
    job.future=std::async(std::launch::async,
        [request,root=std::move(root),paths=std::move(paths),stop=job.cancellation.get_token()] {
            auto result=std::make_shared<PreparedTree>();
            result->reservations=paths;
            Reply reply;
            reply.message=prepare(*request,*result,root,stop);
            reply.failed=!reply.message.empty() || stop.stop_requested();
            if (!reply.failed) request->prepared=std::move(result);
            return reply;
        }).share();
    return job;
}
} // namespace station
