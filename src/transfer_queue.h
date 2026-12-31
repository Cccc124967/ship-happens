#pragma once

#include "station_jobs.h"
#include "download_tree.h"
#include "transfer_metrics.h"
#include <dsl/runtime/list_source.h>
#include <algorithm>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <span>
#include <utility>

namespace station {

enum class TransferPhase { waiting, limited, running, pausing, paused, canceling, failed };

struct TransferRow {
    int id;
    bool uploading;
    std::string name;
    int percent = -1;
    std::string error;
    TransferPhase phase = TransferPhase::waiting;
    double speed = 0;
    long long eta = -1;
    bool cleanup = false;
    bool directory = false;
    bool operator==(const TransferRow&) const = default;
    bool failed() const { return phase==TransferPhase::failed; }
    bool paused() const { return phase==TransferPhase::paused; }
    bool canceling() const { return phase==TransferPhase::canceling; }
    bool stopping() const { return canceling() || phase==TransferPhase::pausing; }
    std::string label() const {
        switch (phase) {
        case TransferPhase::waiting: return "排队中";
        case TransferPhase::limited: return "等待名额";
        case TransferPhase::pausing: return "暂停中";
        case TransferPhase::canceling: return "取消中";
        case TransferPhase::failed: return cleanup ? "取消失败" : "传输失败";
        case TransferPhase::running: if (directory) return "准备目录"; [[fallthrough]];
        default: return std::string(paused() ? "已暂停" : uploading ? "上传" : "下载") +
                        (percent<0 ? "" : "  "+std::to_string(percent)+"%");
        }
    }
    std::string detail(bool bits) const {
        switch (phase) {
        case TransferPhase::waiting: return "等待开始传输";
        case TransferPhase::limited: return "服务端并发已满，将自动重试";
        case TransferPhase::running: return directory ? "正在建立文件夹结构" : transfer_speed(speed,bits)+"  ·  "+transfer_eta(eta);
        case TransferPhase::pausing: return "正在保存进度…";
        case TransferPhase::paused: return "可随时继续";
        case TransferPhase::canceling: return "正在清理临时数据…";
        default: return error;
        }
    }
};
using TransferRows = ::jmn::dsl_runtime::ListSource<TransferRow>;

struct TransferCounts {
    int total, running, paused, errors;
    bool operator==(const TransferCounts&) const = default;
};

struct TransferResult {
    int uploaded = 0, downloaded = 0, failed = 0;
    std::string last_name;
    bool tag_failed = false;
    std::vector<fs_api::Folder> folders;
    int prepared_files = 0;
    int empty_downloads = 0;
    std::string summary() const {
        const int done = uploaded + downloaded;
        if (failed) return std::to_string(failed) + " 个任务失败，请查看通知";
        if (!done) return empty_downloads ? "文件夹下载完成 · "+last_name : std::string{};
        return std::string(!uploaded ? "下载完成" : !downloaded ? "上传完成" : "传输完成") +
               " · " + (done==1 ? last_name : std::to_string(done)+" 个文件");
    }
};

// Retain the exact selection from the confirmation sheet. Restarting a
// preparation must never rescan and pick up files added since confirmation.
struct FolderBatch {
    struct Source {
        std::filesystem::path path;
        std::string relative;
        std::optional<UploadStamp> stamp;
    };
    std::vector<std::string> directories;
    std::vector<Source> files;
};

// Only the window thread edits the lists. A worker exclusively owns its
// resume state until ready(), including while stopping a WinHTTP request.
class TransferQueue {
    using Path = std::filesystem::path;
    using Clock = std::chrono::steady_clock;
    using Phase = TransferPhase;
    struct Preflight {
        std::shared_future<std::string> result;
    };
    struct Task {
        TransferRow row;
        Path path;
        std::string folder;
        UploadRetention retention = UploadRetention::Month;
        int tag = -1;
        bool directory_import = false;
        std::optional<UploadStamp> import_stamp;
        fs_api::FileEntry remote;
        Job job;
        TransferMeter meter;
        std::shared_ptr<fs_api::UploadResume> upload;
        std::shared_ptr<fs_api::DownloadResume> download;
        std::shared_ptr<Preflight> check;
        std::shared_ptr<const FolderBatch> tree;
        std::shared_ptr<TreeDownload> local_tree;
        std::vector<Path> rejected;
        // An unplugged drive must not silently turn a resume into a fresh
        // transfer, or lose the checkpoint on the next orderly shutdown.
        std::optional<std::string> unavailable;
    };
    using Tasks = std::deque<Task>;
    // Split the two directions so a server quota in one never blocks the
    // other. Only the running prefix and both queue heads need polling.
    struct Entries {
        Tasks active, uploads, downloads, paused, cleaning, failed;
        Tasks& waiting(bool sending) { return sending ? uploads : downloads; }
        bool uploads_first() const {
            return downloads.empty() || (!uploads.empty() && uploads.front().row.id<downloads.front().row.id);
        }
        std::size_t insertion(bool sending) const {
            const auto end=count()+failed.size();
            return sending==uploads_first() ? end-(sending ? downloads : uploads).size() : end;
        }
        std::size_t count() const {
            return active.size()+uploads.size()+downloads.size()+paused.size()+cleaning.size();
        }
        TransferRow read(std::size_t i) const {
            const bool up=uploads_first();
            // Actionable rows should stay reachable even with a very large drop.
            for (auto list : {&active,&paused,&cleaning,&failed,up ? &uploads : &downloads}) {
                if (i<list->size()) return list->at(i).row;
                i-=list->size();
            }
            return (up ? downloads : uploads).at(i).row;
        }
    };
    struct Cooldown {
        Clock::time_point until{};
        int delay = 1, probe = 0;
        bool ready(Clock::time_point now) const { return !probe && now>=until; }
        void limited() {
            // Coalesce simultaneous rejections. Once the wait expires let
            // just one request test the slot before admitting another batch.
            const auto now=Clock::now();
            if (now<until) return;
            until=now+std::chrono::seconds(delay);
            delay=(std::min)(30,delay*2);
        }
    } cooldown[2];
    std::shared_ptr<DownloadPaths> destinations=std::make_shared<DownloadPaths>();
    std::shared_ptr<Entries> entries = std::make_shared<Entries>();
    std::shared_ptr<TransferRates> rates = std::make_shared<TransferRates>();
    int next_id = 1, parallel = 3;
    std::string server, account;
    bool suspended = false;
    TransferResult completed;

    static std::string filename(const Path& path) {
        const auto name = path.filename().u8string();
        return {name.begin(),name.end()};
    }
    static std::string validate(const std::vector<Path>& paths) {
        for (const auto& path : paths) {
            std::error_code ec;
            if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path,ec)))
                return "无法上传文件夹、链接或无法读取的文件 · "+filename(path);
            if (!std::filesystem::file_size(path,ec) || ec)
                return "文件为空或不可读 · "+filename(path);
        }
        return {};
    }
    static auto find(Tasks& list,int id) {
        return std::find_if(list.begin(),list.end(),[id](const Task& t){return t.row.id==id;});
    }
    static Task take(Tasks& list,Tasks::iterator at) {
        auto task=std::move(*at);
        list.erase(at);
        return task;
    }
    void fail(Task task,std::string error,int n=1) {
        task.row.phase=Phase::failed;
        task.row.error=error.empty() ? "传输失败" : std::move(error);
        entries->failed.push_front(std::move(task));
        completed.failed+=n;
    }
    void release(const Task& task) {
        if (!task.row.uploading && !task.local_tree) destinations->release(task.path.lexically_normal());
    }
    void discard(Task task) {
        release(task);
        if (!task.upload || !fs_api::upload_pending(*task.upload)) return;
        task.row.cleanup=true;
        task.row.phase=Phase::canceling;
        task.row.error.clear();
        entries->cleaning.push_back(std::move(task));
    }
    void poll_cleanup() {
        auto& list=entries->cleaning;
        if (list.empty()) return;
        // At most one outstanding DELETE, even for "clear failures".
        if (list.front().job.ready()) {
            auto t=take(list,list.begin());
            auto reply=t.job.result();
            t.job={};
            if (reply.failed) fail(std::move(t),std::move(reply.message));
            else cooldown[true].until={};
            rows.reset();
        }
        if (!list.empty() && !list.front().job.active())
            list.front().job=discard_transfer(list.front().upload);
    }
    bool upload_ready(bool notify) {
        auto& list=entries->uploads;
        while (!list.empty() && list.front().check) {
            auto check=list.front().check;
            if (check->result.wait_for(std::chrono::seconds(0))!=std::future_status::ready) return false;
            const auto& error=check->result.get();
            if (error.empty()) { list.front().check.reset(); break; }
            auto t=take(list,list.begin());
            t.check.reset();
            t.rejected.push_back(t.path);
            while (!list.empty() && list.front().check==check) {
                t.rejected.push_back(std::move(list.front().path));
                list.pop_front();
            }
            const int n=int(t.rejected.size());
            t.row.name=std::to_string(n)+" 个文件未上传";
            fail(std::move(t),error,n);
            if (notify) rows.reset();
        }
        return !list.empty();
    }
    void fill_slots(bool notify=true) {
        if (suspended) return;
        auto& e=*entries;
        while (active_count()<parallel) {
            const auto now=Clock::now();
            const bool up=cooldown[true].ready(now) && upload_ready(notify);
            const bool down=cooldown[false].ready(now) && !e.downloads.empty();
            if (!up && !down) break;
            const bool sending=up && (!down || e.uploads_first());
            const bool mixed=!e.uploads.empty() && !e.downloads.empty();
            auto& list=e.waiting(sending);
            auto t=take(list,list.begin());
            if (cooldown[sending].delay>1) cooldown[sending].probe=t.row.id;
            t.meter={};
            if (t.tree) {
                t.job=prepare_folders(t.folder,t.tree->directories);
            } else if (t.local_tree) {
                t.job=prepare_download_tree(t.local_tree,t.path,destinations);
            } else if (sending) {
                if (!t.upload) t.upload=std::make_shared<fs_api::UploadResume>();
                t.upload->directory_import=t.directory_import;
                t.upload->import_stamp=t.import_stamp;
                t.job=transfer_upload(t.path,t.folder,t.retention,rates,t.upload);
            } else {
                if (!t.download) t.download=std::make_shared<fs_api::DownloadResume>();
                t.job=transfer_download(t.remote,t.path,rates,t.download);
            }
            t.row.phase=Phase::running;
            t.row.speed=0;
            t.row.eta=-1;
            t.row.percent=(std::max)(0,t.row.percent);
            e.active.push_back(std::move(t));
            if (!notify) continue;
            if (mixed || !e.paused.empty() || !e.cleaning.empty() || !e.failed.empty()) rows.reset();
            else rows.changed(active_count()-1);
        }
    }
    // Resolve every parent before publishing a single file task. A missing
    // or invalid mapping must never silently flatten the tree into the root.
    void finish_folders(Task t, Reply reply) {
        if (t.row.canceling()) return;
        if (t.row.phase==Phase::pausing) {
            t.row.phase=Phase::paused;
            entries->paused.push_front(std::move(t));
            return;
        }
        if (reply.failed) {
            fail(std::move(t),std::move(reply.message));
            return;
        }
        std::vector<std::string> parents;
        parents.reserve(t.tree->files.size());
        for (const auto& source:t.tree->files) {
            const auto slash=source.relative.rfind('/');
            if (slash==std::string::npos) { parents.push_back(t.folder); continue; }
            const auto found=reply.folder_ids.find(source.relative.substr(0,slash));
            if (found==reply.folder_ids.end() || found->second.empty() || found->second=="root") {
                fail(std::move(t),"无法确认文件所在目录，请重试");
                return;
            }
            parents.push_back(found->second);
        }
        for (std::size_t i=0;i<parents.size();++i) {
            const auto& source=t.tree->files[i];
            auto& f=entries->uploads.emplace_back();
            f.row={next_id++,true,source.relative};
            f.path=source.path;
            f.folder=std::move(parents[i]);
            f.retention=t.retention;
            f.tag=t.tag;
            f.directory_import=true;
            f.import_stamp=source.stamp;
        }
        for (auto& f:reply.created_folders) completed.folders.push_back(std::move(f));
        completed.prepared_files+=int(parents.size());
        if (parents.empty() && on_success) on_success(true,t.row.name);
    }
    void finish_local_tree(Task t,Reply reply) {
        auto& tree=*t.local_tree;
        // Synchronization via Job::result has completed. A late pause or
        // cancel rolls back this attempt before any file worker can start.
        auto batch=std::move(tree.prepared);
        if (t.row.canceling()) return;
        if (t.row.phase==Phase::pausing) {
            t.row.phase=Phase::paused;
            entries->paused.push_front(std::move(t));
            return;
        }
        if (reply.failed || !batch || batch->files.size()!=tree.tree.files.size()) {
            fail(std::move(t),std::move(reply.message));
            return;
        }
        batch->reservations.reset(); // Ownership passes to the individual tasks.
        for (std::size_t i=0;i<batch->files.size();++i) {
            auto& target=batch->files[i];
            auto& f=entries->downloads.emplace_back();
            f.row={next_id++,false,std::move(target.label)};
            f.path=std::move(target.path);
            f.remote=std::move(tree.tree.files[i].file);
            f.download=std::move(target.snapshot);
        }
        if (batch->files.empty()) {
            if (!completed.uploaded && !completed.downloaded) completed.last_name=t.row.name;
            ++completed.empty_downloads;
            if (on_success) on_success(false,t.row.name);
        }
    }
    void finish(Task t) {
        auto reply=t.job.result();
        t.row.percent=std::clamp(int(t.job.progress()*100),0,99);
        t.job={};
        const bool sending=t.row.uploading;
        auto& gate=cooldown[sending];
        if (gate.probe==t.row.id) gate.probe=0;
        if (t.tree) { finish_folders(std::move(t),std::move(reply)); return; }
        if (t.local_tree) { finish_local_tree(std::move(t),std::move(reply)); return; }
        if (!reply.failed) {
            // Publication won the race against a late click on pause/cancel.
            release(t);
            gate.until={};
            gate.delay=gate.probe ? 2 : 1;
            ++(sending ? completed.uploaded : completed.downloaded);
            completed.last_name=t.row.name;
            // This runs on the UI thread after the worker has released its
            // resume state. A local tag error must not retry a committed upload.
            if (sending && t.tag!=-1) {
                const auto id=fs_api::completed_upload_id(*t.upload);
                if (id.empty() || !on_uploaded_tag || !on_uploaded_tag(t.tag,id))
                    completed.tag_failed=true;
            }
            if (on_success) on_success(sending,t.row.name);
        } else if (t.row.canceling()) {
            discard(std::move(t));
        } else if (t.row.phase==Phase::pausing) {
            t.row.phase=Phase::paused;
            entries->paused.push_front(std::move(t));
        } else if (sending ? t.upload->capacity_limited : t.download->capacity_limited) {
            gate.limited();
            t.row.phase=Phase::limited;
            entries->waiting(sending).push_front(std::move(t));
        } else {
            fail(std::move(t),std::move(reply.message));
        }
    }
    bool stop(int id,bool pause) {
        auto& e=*entries;
        for (auto list : {&e.active,&e.uploads,&e.downloads,&e.paused,&e.failed}) {
            auto at=find(*list,id);
            if (at==list->end()) continue;
            if (pause && (at->row.paused() || at->row.failed() || at->row.stopping())) return false;
            if (list==&e.active) {
                if (at->row.canceling()) return false;
                at->row.phase=pause ? Phase::pausing : Phase::canceling;
                at->job.cancel();
                rows.changed(at-list->begin());
            } else {
                auto task=take(*list,at);
                if (pause) {
                    task.row.phase=Phase::paused;
                    e.paused.push_front(std::move(task));
                } else if (!task.row.cleanup) {
                    discard(std::move(task));
                }
                rows.reset();
                poll_cleanup();
                fill_slots();
            }
            return true;
        }
        return false;
    }
    static constexpr auto missing_checkpoint="无法核对传输断点，请检查文件和目录后重试";
    static bool open_checkpoint(Task& t,const std::string& data) {
        if (t.local_tree) return data.empty();
        if (t.row.uploading) {
            if (data.empty()) return true;
            auto resume=std::make_shared<fs_api::UploadResume>();
            if (!fs_api::restore_upload(*resume,data,t.path,t.folder,t.retention)) return false;
            t.upload=std::move(resume);
        } else {
            auto resume=std::make_shared<fs_api::DownloadResume>();
            if (data.empty() ? !fs_api::snapshot_new_download(*resume,t.path)
                             : !fs_api::restore_download(*resume,data,t.path,t.remote)) return false;
            t.download=std::move(resume);
        }
        return true;
    }
    bool restart(int id,Tasks& list) {
        const auto at=find(list,id);
        if (at==list.end()) return false;
        auto t=take(list,at);
        if (t.unavailable && !open_checkpoint(t,*t.unavailable)) {
            fail(std::move(t),missing_checkpoint);
            rows.reset();
            return true;
        }
        t.unavailable.reset();
        t.row.error.clear();
        if (t.row.cleanup) {
            discard(std::move(t));
            poll_cleanup();
        } else if (!t.rejected.empty()) {
            add_uploads(std::move(t.rejected),t.folder,t.retention,id,t.tag);
        } else {
            // Resume an existing server session even if creating a new one
            // was throttled. An idle paused upload may hold the last slot.
            const bool sending=t.row.uploading;
            if (sending && t.upload && fs_api::upload_pending(*t.upload)) cooldown[true]={};
            t.row.phase=Phase::waiting;
            entries->waiting(sending).push_front(std::move(t));
        }
        rows.reset();
        fill_slots();
        return true;
    }
    void add_uploads(std::vector<Path> paths,const std::string& folder,UploadRetention retention,int original,int tag) {
        std::shared_ptr<Preflight> check;
        if (paths.size()>1) {
            check=std::make_shared<Preflight>();
            check->result=std::async(std::launch::async,validate,paths).share();
        }
        for (auto& path : paths) {
            auto& t=entries->uploads.emplace_back();
            t.row={original ? std::exchange(original,0) : next_id++,true,filename(path)};
            t.path=std::move(path);
            t.folder=folder;
            t.retention=retention;
            t.tag=tag;
            t.check=check;
        }
    }
    bool add_download(const fs_api::FileEntry& file,const Path& path,
                      std::shared_ptr<fs_api::DownloadResume> snapshot) {
        if (!destinations->claim(path.lexically_normal())) return false;
        auto& task=entries->downloads.emplace_back();
        task.row={next_id++,false,file.name};
        task.path=path;
        task.remote=file;
        task.download=std::move(snapshot);
        return true;
    }
    std::size_t download_batch(std::span<const fs_api::FileEntry> files,const Path& directory) {
        std::error_code ec;
        if (suspended || files.empty() || !directory.is_absolute() ||
            !std::filesystem::is_directory(directory,ec)) return 0;
        const auto parent=directory.lexically_normal();
        const auto first=entries->insertion(false);
        // A large selection may contain thousands of identical leaf names.
        // Probe each suffix only once per leaf, including pre-existing files.
        std::map<Path,std::size_t,DownloadPaths::Less> copies;
        std::size_t added=0;
        for (const auto& file:files) {
            if (file.id.empty() || file.id=="." || file.id=="..") continue;
            const auto leaf=download_name(file);
            auto& copy=copies[leaf];
            for (;;) {
                ++copy;
                const auto path=parent/(copy==1 ? leaf : Path(leaf.stem().native()+L" ("+
                    std::to_wstring(copy)+L")"+leaf.extension().native()));
                if (std::filesystem::exists(path,ec)) continue;
                if (ec) break;
                auto snapshot=std::make_shared<fs_api::DownloadResume>();
                if (!fs_api::snapshot_new_download(*snapshot,path)) {
                    // Another process may have claimed it between the probes.
                    if (std::filesystem::exists(path,ec)) continue;
                    break;
                }
                if (add_download(file,path,std::move(snapshot))) { ++added; break; }
            }
        }
        if (!added) return 0;
        // Fill only once, then publish the final order as a single change.
        // Starting a task ahead of paused or failed rows can reorder the list.
        const bool contiguous=std::size_t(active_count())+added==rows.size() || active_count()>=parallel;
        fill_slots(false);
        if (contiguous) rows.inserted(first,added);
        else rows.reset();
        return added;
    }
public:
    // Only explicit exit/sign-out seals a queue. Hiding the window does not.
    bool restore_session(const std::string& login);
    bool save_and_stop();
    const TransferRows rows{
        [p=entries] { return p->count()+p->failed.size(); },
        [p=entries](std::size_t i) { return p->read(i); }};
    std::function<void(bool,const std::string&)> on_success;
    std::function<bool(int,const std::string&)> on_uploaded_tag;
    TransferQueue() = default;
    TransferQueue(const TransferQueue&) = delete;
    TransferQueue& operator=(const TransferQueue&) = delete;
    ~TransferQueue() {
        for (auto& t:entries->active) t.job.cancel();
        *entries={};
    }
    int count() const { return int(entries->count()); }
    int active_count() const { return int(entries->active.size()); }
    int paused_count() const { return int(entries->paused.size()); }
    int failures() const { return int(entries->failed.size()); }
    bool work_pending() const { return count()>paused_count(); }
    TransferCounts counts() const { return {count(),active_count(),paused_count(),failures()}; }
    bool pause(int id) { return stop(id,true); }
    bool cancel(int id) { return stop(id,false); }
    bool resume(int id) { return restart(id,entries->paused); }
    bool retry(int id) { return restart(id,entries->failed); }
    void clear_failures() {
        for (auto& t:entries->failed) if (!t.row.cleanup) discard(std::move(t));
        entries->failed.clear();
        rows.reset();
        poll_cleanup();
    }
    void configure(int upload_kib,int download_kib,int slots) {
        rates->set(upload_kib,download_kib);
        parallel=std::clamp(slots,1,10);
        fill_slots();
    }
    void enqueue_tree(const Path& root,FolderBatch batch,const std::string& folder,UploadRetention retention,int tag=-1) {
        if (suspended || batch.directories.empty()) return;
        auto& t=entries->uploads.emplace_back();
        t.path=root;
        t.row={next_id++,true,batch.directories.front()};
        t.row.directory=true;
        t.folder=folder;
        t.retention=retention;
        t.tag=tag;
        t.tree=std::make_shared<const FolderBatch>(std::move(batch));
        fill_slots(false);
        rows.reset();
    }
    void enqueue_upload(std::vector<Path> paths,const std::string& folder,UploadRetention retention,int tag=-1) {
        if (paths.empty()) return;
        const auto first=entries->insertion(true);
        const auto n=paths.size();
        add_uploads(std::move(paths),folder,retention,0,tag);
        rows.inserted(first,n);
        fill_slots();
    }
    bool enqueue_download(const fs_api::FileEntry& file,const Path& path,
                          std::shared_ptr<fs_api::DownloadResume> snapshot = {}) {
        const auto first=entries->insertion(false);
        if (!add_download(file,path,std::move(snapshot))) return false;
        rows.inserted(first);
        fill_slots();
        return true;
    }
    static Path download_name(const fs_api::FileEntry& file) {
        const auto name=std::filesystem::u8path(file.name).filename();
        const auto& raw=name.native();
        if (raw.empty() || raw.back()==L'.' || raw.back()==L' ' ||
            raw.find_first_of(L"<>:\"/\\|?*")!=raw.npos ||
            std::any_of(raw.begin(),raw.end(),[](wchar_t ch){ return ch<32; })) return L"download.bin";
        auto stem=raw.substr(0,raw.find_first_of(L". "));
        for (auto& c:stem) if (c>=L'a' && c<=L'z') c-=32;
        if (stem==L"CON" || stem==L"AUX" || stem==L"NUL" || stem==L"PRN" ||
            stem==L"CONIN$" || stem==L"CONOUT$" ||
            (stem.size()==4 && (stem.starts_with(L"COM") || stem.starts_with(L"LPT")) &&
             std::wstring_view(L"0123456789¹²³").find(stem.back())!=raw.npos)) return L"download.bin";
        return name;
    }
    // Both drag-out and one-click download require a new destination. A
    // replacement is only authorized via the native Save As prompt.
    bool download_into(const fs_api::FileEntry& file,const Path& directory) {
        return download_batch({&file,1},directory)!=0;
    }
    bool download_tree(DownloadTree&& tree,const Path& directory) {
        if (suspended || tree.folders.empty() || !directory.is_absolute()) return false;
        auto target=directory.lexically_normal();
        if (!target.has_filename() && target!=target.root_path()) target=target.parent_path();
        const auto root=directory_identity(target);
        if (!root) return false;
        auto& task=entries->downloads.emplace_back();
        task.path=std::move(target);
        task.row={next_id++,false,tree.folders.front().name};
        task.row.directory=true;
        task.local_tree=std::make_shared<TreeDownload>();
        task.local_tree->tree=std::move(tree);
        task.local_tree->root=*root;
        fill_slots(false);
        rows.reset();
        return true;
    }
    std::size_t download_many_into(const std::vector<fs_api::FileEntry>& files,const Path& directory) {
        return download_batch(files,directory);
    }
    bool poll() {
        if (suspended) return false;
        auto& list=entries->active;
        for (int i=0;i<active_count();) {
            auto& t=list[i];
            if (t.job.ready()) {
                finish(take(list,list.begin()+i));
                rows.reset();
                continue;
            }
            if (t.row.directory) { ++i; continue; }
            const int percent=std::clamp(int(t.job.progress()*100),0,99);
            auto& gate=cooldown[t.row.uploading];
            if (gate.probe==t.row.id && t.job.counters->transferred.load(std::memory_order_relaxed)>0)
                gate={};
            const bool sampled=t.meter.sample(*t.job.counters);
            if (t.row.percent!=percent || (sampled && (t.row.speed!=t.meter.speed || t.row.eta!=t.meter.eta))) {
                t.row.percent=percent;
                t.row.speed=t.meter.speed;
                t.row.eta=t.meter.eta;
                rows.changed(i);
            }
            ++i;
        }
        poll_cleanup();
        fill_slots();
        return work_pending();
    }
    bool folders_ready() const { return !completed.folders.empty() || completed.empty_downloads!=0; }
    TransferResult take_result() { return std::exchange(completed,{}); }
};
using TransferHandle = std::shared_ptr<TransferQueue>;

// The application-level close callback outlives the account-scoped view.
inline std::weak_ptr<TransferQueue> workspace_transfers;
inline bool save_workspace_transfers() {
    const auto queue=workspace_transfers.lock();
    return !queue || queue->save_and_stop();
}

} // namespace station
