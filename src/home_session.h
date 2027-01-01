#pragma once
#include "relay_update.h"
#include "update_reminder.h"

#include "catalog.h"
#include "reader.h"
#include "pdf_dialogs.h"
#include "lyric_input.h"
#include "feedback.h"
#include "desktop_tray.h"
#include "home_drag.h"
#include "image_cache.h"
#include "tag_drop.h"
#include "tag_session.h"
#include "home_cleanup.h"
#include "home_move.h"
#include "folder_batch.h"
#include "http_client.h"
#include <dsl/runtime/window_ref.h>
#include <optional>
#include <utility>

namespace lab {
inline void reset_catalog() {
    station::home_drag::reset_images();
    orgcat::end_session();
    remote=RemoteCatalog{};
    usage=0;
    motion_mode=0;
    movie_id=-1;
}

inline station::Job restore_session() {
    http::set_follow_system_proxy(load_proxy_preference());
    return station::restore();
}

inline void apply_reply(Library& s,const station::Reply& reply) {
    const auto old_area=s.area;
    if (reply.files) install_files(s,*reply.files);
    if (reply.list_failed) s.list_failed=true;
    if (reply.folders) install_folders(s,*reply.folders);
    if (reply.quota) {
        ++s.quota_epoch;
        remote.quota=reply.quota;
        const auto& q=*reply.quota;
        usage=q.quota_bytes<=0 ? 0.f : std::clamp(float(100.0*q.used_bytes/q.quota_bytes),0.f,100.f);
        s.unread=q.unread_notices>0;
    }
    if (reply.notices) {
        const auto& visible=*reply.notices;
        if (*remote.inbox!=visible)
            remote.inbox=std::make_shared<const std::vector<fs_api::Notice>>(visible);
        s.unread=std::any_of(remote.inbox->begin(),remote.inbox->end(),[](const auto& n){return !n.read_at;});
    }
    const bool shares_changed=reply.shares.has_value() || reply.revoked_share_id!=0;
    if (reply.files || shares_changed) s.update_shares(reply);
    // Folder names and link badges arrive separately. Only refilter when
    // the membership of the current file view can actually have changed.
    if (reply.files || reply.folders || old_area!=s.area || (shares_changed && s.area==links)) {
        const int before=s.selected;
        s.refresh();
        if (s.selected!=before || !s.preview) s.revealed=false;
        if (before!=s.selected && s.preview) { s.previous=before; ++s.nav_request; }
    }
    ++s.revision;
}

struct HomeJobs {
    std::shared_ptr<CleanupWork> cleanup=std::make_shared<CleanupWork>();
    station::Job operation, public_request, inbox_refresh;
    bool ignore_refresh=false;
    std::vector<station::Job> reads;
    station::TransferHandle transfers = std::make_shared<station::TransferQueue>();
    ::jmn::dsl_runtime::WindowRef owner;
    bool refresh_due=false;
    std::chrono::steady_clock::time_point next_refresh{};
    relaypdf::PickRequest picker;
    // The list may refresh while Windows is choosing a save location.
    std::vector<fs_api::FileEntry> pending_downloads;
    station::DownloadTree pending_tree;
    bool music_picker=false;
    int action=-1, target=0, started_at=0;
    int upload_tag=-1;
    std::string folder;
    station::UploadRetention retention=station::UploadRetention::Month;
    // A silent folder scan may outlive navigation, a picker or a change of defaults.
    std::string drop_folder;
    std::optional<station::UploadRetention> auto_drop;
    std::vector<std::filesystem::path> staged;
    station::organizer::Scan scan;
    station::organizer::UploadPlan plan;
    std::vector<fs_api::Folder> pending_folders;
    bool active() const { return inbox_refresh.active() || public_request.active() || operation.active() || !reads.empty() || music_picker || refresh_due || cleanup->busy() || scan.active(); }
    bool blocked() const { return operation.active() || picker.active() || music_picker || cleanup->busy(); }

    void configure(const Preferences& prefs) {
        http::set_follow_system_proxy(prefs.follow_system_proxy);
        transfers->configure(prefs.upload_kib,prefs.download_kib,prefs.parallel);
        transfers->on_uploaded_tag=[login=prefs.account,server=fs_api::base_url()](int tag,const std::string& id) {
            return !id.empty() && server==fs_api::base_url() && orgcat::is_session(login) &&
                   orgcat::accepts(tag) && tag_files(login,tag,{id});
        };
        transfers->on_success=[sound=prefs.sound,notify=prefs.tray_notifications](bool uploading,const std::string& name) {
            play_feedback(sound);
            if (notify) station::tray_notify(uploading ? "上传完成" : "下载完成",name);
        };
        if (!prefs.tray_notifications) station::clear_tray_notifications();
    }
    void publish_folders(Library& s) {
        if (s.folders_pending || (operation.active() && action==make_folder) || pending_folders.empty()) return;
        install_folders(s,pending_folders,false);
        pending_folders.clear();
        s.refresh();
        ++s.revision;
    }
    void sync_transfers(Library& s) {
        s.transfer_count=transfers->count();
        s.transfer_running=transfers->active_count();
        s.transfer_paused=transfers->paused_count();
        s.transfer_errors=transfers->failures();
        auto result=transfers->take_result();
        if (!result.folders.empty()) {
            // A previously requested folder snapshot can still be in flight.
            if (pending_folders.empty()) pending_folders=std::move(result.folders);
            else std::move(result.folders.begin(),result.folders.end(),std::back_inserter(pending_folders));
            publish_folders(s);
            if (!s.busy()) s.announce(result.prepared_files ? "目录已就绪，正在上传 "+std::to_string(result.prepared_files)+" 个文件" : "文件夹上传完成");
        }
        if (result.uploaded) refresh_due=true;
        if (result.tag_failed) s.announce("上传已完成，部分文件未能加入标签，请在全部文件中查看");
        else if (!s.busy() && (result.uploaded || result.downloaded || result.failed || result.empty_downloads)) s.announce(result.summary());
    }
    void queued(Library& s,bool dismiss=true) {
        if (dismiss) s.modal=none;
        sync_transfers(s);
        station::set_tray_poll(owner,[weak=std::weak_ptr(transfers)] {
            const auto queue=weak.lock();
            return queue && queue->poll();
        });
    }
    void download_queued(Library& s,int count=1) {
        if (action==drag_download) {
            s.drag_download_count=count;
            ++s.drag_download_serial;
        }
        queued(s);
    }
    bool queue_directory(Library& s,const std::vector<fs_api::FileEntry>& files,const std::filesystem::path& directory) {
        const auto added=transfers->download_many_into(files,directory);
        if (!added) return false;
        download_queued(s,int(added));
        if (added!=files.size()) s.announce("有 "+std::to_string(files.size()-added)+" 个文件未能加入下载队列");
        return true;
    }
    bool queue_tree(Library& s,station::DownloadTree& tree,const std::filesystem::path& directory) {
        const auto top=[](const auto& item) { return item.parent==0; };
        const int count=int(std::count_if(tree.folders.begin(),tree.folders.end(),top)
                          + std::count_if(tree.files.begin(),tree.files.end(),top));
        if (!transfers->download_tree(std::move(tree),directory)) return false;
        download_queued(s,count);
        return true;
    }
    void request_download(Library& s,int id) {
        // A context-menu command on a checked row uses the same snapshot
        // as a drag. Preview controls and unchecked rows act on one item.
        const auto ids=s.drag_ids(id);
        if (ids.empty()) return;
        const auto directory=action==drag_download ? station::home_drag::destination() :
            std::filesystem::u8path(s.prefs.download_directory);
        if (s.drag_has_folder(id)) {
            auto tree=download_selection(s,ids);
            if (tree.folders.empty()) {
                s.announce(s.folders_pending ? "正在读取目录，请稍后再下载" : "目录信息不完整，请刷新后再下载");
                return;
            }
            if (!directory.empty()) {
                if (queue_tree(s,tree,directory)) return;
                s.announce("下载目录不可用，请重新选择保存位置");
            }
            pending_tree=std::move(tree);
            picker=relaypdf::pick_folder(s.prefs.download_directory);
            return;
        }
        std::vector<fs_api::FileEntry> files;
        files.reserve(ids.size());
        for (int slot:ids) files.push_back(file(slot).remote);
        if (!directory.empty()) {
            if (queue_directory(s,files,directory)) return;
            s.announce("下载目录不可用，请重新选择保存位置");
        }
        // A virtual or ambiguous Shell destination gets one folder prompt
        // for the whole batch. Keep Save As for single files.
        if (files.size()>1) picker=relaypdf::pick_folder(s.prefs.download_directory);
        else picker={relaypdf::PickKind::Save,station::TransferQueue::download_name(files.front()),false};
        pending_downloads=std::move(files);
    }
    void restore_transfers(Library& s,const std::string& login) {
        transfers=std::make_shared<station::TransferQueue>();
        station::workspace_transfers=transfers;
        s.transfer_rows=transfers->rows;
        configure(s.prefs);
        const bool restored=transfers->restore_session(login);
        queued(s,false);
        if (!restored) s.announce("部分传输记录无法读取，请检查本地存储");
        else if (s.transfer_count) s.announce("已恢复 "+std::to_string(s.transfer_count)+" 个传输任务");
    }
    bool save_transfers(Library& s) {
        if (transfers->save_and_stop()) return true;
        queued(s,false);
        s.announce("无法保存传输队列，请检查本地存储后重试");
        return false;
    }
    bool accepts_drop(const Library& s) const {
        return !blocked() && !scan.active() && !s.syncing && !s.loading && !s.preview && !s.in_public && s.area!=clips && s.modal==none;
    }
    void dropped(Library& s,std::vector<std::filesystem::path> files,int tag=-1,bool needs_scan=false) {
        if (files.empty() || !accepts_drop(s)) return;
        if (tag!=-1 && !orgcat::accepts(tag)) return;
        s.drop_tag_id=tag!=-1 ? tag : orgcat::manual(s.area) ? s.area : -1;
        const auto first=files.front().filename().u8string();
        s.drop_label=files.size()==1 ? "" : std::to_string(files.size())+" 个文件  ·  ";
        s.drop_label.append(first.begin(),first.end());
        if (files.size()>1) s.drop_label+=" 等";
        staged=std::move(files);
        drop_folder=directory_id(s.area);
        if (s.prefs.ask_retention) s.modal=confirm_upload;
        else auto_drop=static_cast<station::UploadRetention>(s.prefs.retention);
        if (needs_scan) {
            s.scanning=true;
            s.drop_label="正在扫描文件夹…";
            scan=station::organizer::scan_upload(staged,directory_depth(s.area));
            if (auto_drop) s.announce(s.drop_label);
        } else if (auto_drop) finish_auto_drop(s);
    }
    void scanned(Library& s) {
        plan=scan.result();
        scan={};
        s.scanning=false;
        s.drop_label=plan.label.empty() ? "无法上传所选项目" : plan.label;
        s.drop_error=plan.error;
        if (!plan.error.empty()) return;
        const auto files=plan.files-plan.empty_files;
        if (!plan.preview || (!plan.folders && !files)) {
            s.drop_error="没有可上传的项目，服务端不支持空文件";
            return;
        }
        s.only_folders=!files;
        s.drop_summary=std::to_string(plan.folders)+" 个文件夹 · "+std::to_string(files)+" 个文件 · "+human_size(plan.bytes);
        if (plan.folders) s.drop_warning="保留目录结构，同名文件夹将合并。";
        if (plan.empty_files) s.drop_warning+="跳过 "+std::to_string(plan.empty_files)+" 个空文件。";
        if (plan.skipped) s.drop_warning+="跳过 "+std::to_string(plan.skipped)+" 个链接。";
    }
    void clear_drop(Library& s) {
        scan.cancel();
        scan={};
        plan={};
        staged.clear();
        drop_folder.clear();
        auto_drop.reset();
        s.scanning=s.only_folders=false;
        s.drop_error.clear();
        s.drop_warning.clear();
        s.drop_summary.clear();
        s.drop_tag_id=-1;
        s.drop_label.clear();
    }
    void finish_auto_drop(Library& s) {
        if (!s.drop_error.empty()) s.announce(s.drop_error);
        else {
            submit_drop(s,*auto_drop);
            std::string note="已加入上传队列";
            if (plan.empty_files) note+=" · 跳过 "+std::to_string(plan.empty_files)+" 个空文件";
            if (plan.skipped) note+=" · 跳过 "+std::to_string(plan.skipped)+" 个链接";
            s.announce(std::move(note));
            // Keep a sheet opened during the scan, and let any queue error take precedence.
            queued(s,false);
        }
        clear_drop(s);
    }
    void submit_drop(const Library& s,station::UploadRetention keep) {
        if (plan.folders) {
            const auto root=std::find_if(plan.preview->begin(),plan.preview->end(),[](const auto& item) { return item.directory; });
            transfers->enqueue_tree(staged.at(root->source),station::folder_batch(plan),drop_folder,keep,s.drop_tag_id);
        } else {
            if (plan.preview) {
                staged.clear();
                for (const auto& item:*plan.preview) if (item.size) staged.push_back(item.local);
            }
            transfers->enqueue_upload(std::move(staged),drop_folder,keep,s.drop_tag_id);
        }
    }
    void load_public(Library& s) {
        if (public_request.active()) return;
        s.public_loading=true;
        s.public_failed=false;
        public_request=station::list_public_files();
    }
    void refresh_inbox() {
        if (!active() && !blocked()) {
            ignore_refresh=false;
            inbox_refresh=station::list_notices();
        }
    }
    void reload(Library& s) {
        if (s.in_public) { if (!blocked()) load_public(s); return; }
        if (blocked() || !reads.empty() || refresh_due || scan.active()) return;
        s.folders_pending=s.loading=s.syncing=true;
        ignore_refresh=true;
        reads={station::list_files(),station::quota(),station::list_folders(),station::list_shares(),station::list_notices()};
    }
    Library begin(const std::string& login,const ::jmn::dsl_runtime::WindowRef& window) {
        reset_catalog();
        pending_folders.clear();
        owner=window;
        Library s;
        s.prefs=load_preferences(login);
        motion_mode=s.prefs.motion;
        remote.favorites=load_favorites(login);
        const bool loaded=orgcat::begin_session(login);
        restore_transfers(s,login);
        if (!loaded) s.announce("本机标签读取失败，原有标签文件已保留");
        else if (auto message=relay_update::startup_message(); !message.empty()) s.announce(std::move(message));
        reload(s);
        return s;
    }
    void start(Library& s,station::Job job,int a,int id,std::string message) {
        action=a; target=id; started_at=s.nav_request; operation=std::move(job);
        s.transfer=id;
        s.modal=none;
        s.announce(std::move(message));
    }
    void picked(Library& s,relaypdf::PickResult result) {
        picker={};
        auto files=std::exchange(pending_downloads,{});
        auto tree=std::exchange(pending_tree,{});
        if (result.failed) { s.announce("文件选择失败，请重试"); return; }
        if ((action==download || action==drag_download) && !tree.folders.empty()) {
            if (!result.file.empty() && !queue_tree(s,tree,result.file)) s.announce("所选目录不可用，未加入下载队列");
        } else if (action==upload && !result.uploads.empty()) {
            transfers->enqueue_upload(std::move(result.uploads),folder,retention,upload_tag);
            queued(s);
        } else if ((action==download || action==drag_download) && !result.file.empty() && !files.empty()) {
            if (files.size()>1) {
                if (!queue_directory(s,files,result.file)) s.announce("所选目录不可用，未加入下载队列");
                return;
            }
            auto snapshot=std::make_shared<fs_api::DownloadResume>();
            fs_api::snapshot_download(*snapshot,result.file);
            if (transfers->enqueue_download(files.front(),result.file,std::move(snapshot))) download_queued(s);
            else s.announce("此位置已有下载任务，请选择其他文件名");
        }
    }
    void create(Library& s,const std::string& name) {
        if (!s.in_public && !blocked() && !s.syncing && !name.empty())
            start(s,station::create_folder(name,directory_id(s.area)),make_folder,0,"正在创建文件夹…");
    }
    void change_publication(Library& s,int a,int i) {
        if (blocked() || s.syncing || s.loading || s.reading()) return;
        const auto plan=plan_publication(s,a,i);
        if (plan==Publication::invalid) return;
        if (plan==Publication::ask) {
            s.target=i;
            s.modal=confirm_publish;
            return;
        }
        const bool enable=plan!=Publication::withdraw, anonymous=plan==Publication::anonymous;
        const int slot=enable ? i : s.withdrawal_slot(i);
        start(s,station::set_public(file(slot).remote,enable,anonymous),a,slot,
              enable ? "正在公开发布…" : "正在收回公开…");
    }
    void handle(Library& s,int a,int i,int stage) {
        if (a==copy_image) {
            if (!blocked() && s.on_page(i) && s.drag_count(i)==1)
                if (const auto* source=image_source(i)) station::home_drag::copy_image(owner,*source);
            return;
        }
        if (a==publish || a==publish_anonymously || a==publish_named || a==withdraw_public) {
            change_publication(s,a,i);
            return;
        }
        if (a==switch_space) {
            if (blocked() || scan.active() || s.preview || s.modal!=none || (i!=0 && i!=1) || s.in_public==(i==1)) return;
            s=change(std::move(s),a,i);
            if (s.in_public) load_public(s);
            return;
        }
        if (s.in_public && (a==ask_upload || a==upload || a==send_drop || a==make_folder ||
            a==star || a==ask_move || a==move_here || a==untag || a==share ||
            a==create_link || a==revoke || a==erase || a==ask_remove || a==retain ||
            a==edit_tag || a==ask_delete_tag || a==rename_tag || a==tag_saved)) return;
        if (a==drag_download) {
            if (const auto tag=station::tag_drop::take()) {
                if (s.in_public) return;
                s.tag_aim=tag->released ? -1.f : tag->y;
                if (tag->released && tag->id!=-1 && accepts_drop(s)) assign_selection(s,tag->id,i);
                return;
            }
            s.tag_aim=-1.f;
        }
        if (a==tag_order || a==tag_scrolled) {
            ++s.tag_revision;
            if (a==tag_order && orgcat::write_failed) s.announce("标签顺序保存失败，已恢复原顺序");
            return;
        }
        if (const auto dialog=tag_panel(a); dialog!=none) {
            const bool from_editor=s.modal==tag_editor && s.tag_id==i && dialog==tag_delete;
            const bool create=dialog==tag_editor && i==0;
            if ((s.modal==none || s.modal==navigation || from_editor) && (create || orgcat::index(i)>=orgcat::fixed)) {
                s.tag_id=i;
                s.modal=dialog;
            }
            return;
        }
        if (a==tag_saved) {
            if (tag_dialog(s.modal) && (s.tag_id==i || (s.modal==tag_editor && !s.tag_id))) {
                if (s.modal==tag_rename) {
                    ++s.tag_revision;
                    s.modal=none;
                } else tags_changed(s,i);
            }
            return;
        }
        if (a==untag) {
            if (orgcat::manual(s.area)) assign_selection(s,s.area,i,false);
            return;
        }
        if (a==scan_cleanup || a==run_cleanup || a==stop_cleanup || a==leave_cleanup) {
            if (s.modal!=preferences) return;
            if (a==stop_cleanup) cleanup->stop(s.cleanup);
            else if (!blocked()) {
                if (a==scan_cleanup) cleanup->begin(s.cleanup);
                else if (a==run_cleanup) cleanup->submit(s.cleanup,i);
                else { cleanup=std::make_shared<CleanupWork>(); s.cleanup={}; }
            }
            return;
        }
        if (cleanup->busy()) return;
        if (s.modal==confirm_upload) {
            if (a==send_drop && !blocked() && !s.syncing && !staged.empty() && !s.scanning && s.drop_error.empty()) {
                if (!station::valid_retention(i)) return;
                submit_drop(s,s.prefs.upload_retention(i));
                queued(s);
            } else if (a==panel && i==none) s.modal=none;
            else return;
            clear_drop(s);
            return;
        }
        if (a==send_drop) return;
        if (s.modal==move_picker) {
            if (a==panel && i==none) {
                s.move_plan.reset();
                s.modal=none;
            } else if (a==move_here) move_selection(s,i);
            return;
        }
        if (a==move_here) return;
        if (a==ask_move) {
            if (s.modal!=none || s.preview || blocked() || s.syncing) return;
            auto plan=plan_move(s,i);
            if (!plan) { s.announce("请选择可加入标签的文件",true); return; }
            s.target=i;
            s.move_plan=std::move(plan);
            s.modal=move_picker;
            return;
        }
        if (a==browse_folder || a==folder_details) {
            if (s.modal!=none || s.preview || !s.on_page(i) || !is_directory(i)) return;
            if (a==browse_folder) {
                s.set_multi(false);
                s=change(std::move(s),enter_folder,i);
            } else {
                s.target=i;
                s.modal=folder_info;
            }
            return;
        }
        if (a==clear_failures || a==pause_transfer || a==resume_transfer || a==retry_transfer || a==cancel_transfer) {
            if (s.modal!=notices) return;
            if (a==pause_transfer) transfers->pause(i);
            else if (a==resume_transfer) transfers->resume(i);
            else if (a==retry_transfer) transfers->retry(i);
            else if (a==cancel_transfer) transfers->cancel(i);
            else transfers->clear_failures();
            queued(s,false);
            return;
        }
        if (a==refresh_list) { reload(s); return; }
        const bool media=a==play_movie || a==read_pdf || a==play_music;
        if (media && (!s.preview || s.closing || s.selected!=i || s.modal!=none || open_action(i)!=a)) return;
        if ((media || a==local_pdf || a==local_audio) && stage!=0) {
            s.announce("请先收回并关闭正在播放的视频"); return;
        }
        if (a==upload || a==local_pdf || a==local_audio || a==download || a==drag_download || media) {
            if (blocked() || s.reading() || (a==upload && s.syncing)) return;
            s.modal=none; s.revealed=false;
            action=a;
            target=i;
            if (a==upload) {
                folder=directory_id(s.area); retention=s.prefs.upload_retention(i);
                upload_tag=orgcat::manual(s.area) ? s.area : -1;
                picker={relaypdf::PickKind::Open,{},false};
            } else if (a==local_pdf) picker=relaypdf::pick_open();
            else if (a==local_audio) { rehearsal::pick_lyrics(); music_picker=true; }
            else if (a==drag_download || a==download) request_download(s,i);
            else if (s.can_preview(i)) {
                const auto& f=file(i).remote;
                if (a==read_pdf) start(s,station::preview_pdf(f),a,i,"正在打开 PDF…");
                else if (a==play_movie) start(s,station::preview_video(f),a,i,"正在准备视频…");
                else start(s,station::preview_music(f),a,i,"正在准备音乐…");
            }
            return;
        }
        if (a==read_all || a==revoke || a==retain || a==create_link || a==erase) {
            if (blocked() || s.syncing) return;
            if (a==read_all) {
                ignore_refresh=true;
                start(s,station::read_notice(),a,0,"正在标记已读…");
            }
            else if (a==revoke) {
                if (const auto id=s.revoke_id(i))
                    start(s,station::revoke_share(id),a,s.target,"正在撤销链接…");
            } else if (s.matches(i,all_files) && i==s.target) {
                const auto& f=file(i).remote;
                if (a==erase && s.modal==confirm_delete) start(s,station::remove(f),a,i,"正在删除…");
                if (a==retain) start(s,station::set_retention(f,!f.persistent),a,i,"正在更新保留时间…");
                if (a==create_link) start(s,station::share(f),a,i,"正在生成链接…");
            }
            return;
        }
        s=change(std::move(s),a,i);
    }
    station::Reply poll(Library& s) {
        if (inbox_refresh.ready()) {
            const auto result=inbox_refresh.result();
            inbox_refresh={};
            if (!ignore_refresh && result.notices && *remote.inbox!=*result.notices)
                apply_reply(s,result);
        }
        if (public_request.ready()) {
            auto result=public_request.result();
            public_request={};
            if (result.public_files && !result.failed) install_public(s,*result.public_files);
            else {
                install_public(s,{});
                s.public_failed=true;
                if (s.in_public) s.announce(result.message.empty() ? "公开区读取失败，请刷新重试" : result.message,true);
            }
        }
        if (scan.ready()) {
            scanned(s);
            if (auto_drop) finish_auto_drop(s);
        }
        if (auto result=cleanup->poll(s.cleanup)) {
            // Reflect confirmed removals even if a later refresh fails.
            for (const auto& id:result->removed) {
                auto it=remote.slots.find(id);
                if (it!=remote.slots.end() && it->second<int(s.present.size())) s.present[it->second]=false;
            }
            s.recount_tags();
            s.refresh();
            refresh_due=false;
            reads={station::list_files(),station::quota(),station::list_shares()};
        }
        // Coalesce completions without racing another file snapshot or
        // publishing an older quota after a later operation.
        if (refresh_due && reads.empty() && !blocked() && s.modal!=confirm_upload && s.modal!=move_picker && s.cleanup.phase!=CleanupStatus::ready &&
            (!s.transfer_count || std::chrono::steady_clock::now()>=next_refresh)) {
            refresh_due=false;
            next_refresh=std::chrono::steady_clock::now()+std::chrono::seconds(2);
            reads={station::list_files(),station::quota()};
        }
        for (auto it=reads.begin();it!=reads.end();) {
            if (!it->ready()) { ++it; continue; }
            auto result=it->result();
            it=reads.erase(it);
            if (result.files || result.list_failed) s.loading=false;
            apply_reply(s,result);
            if (result.failed) {
                s.announce(result.message,true);
            }
        }
        s.syncing=!reads.empty();
        if (!s.syncing && s.folders_pending) {
            s.folders_pending=false;
            s.folders_failed=true;
            s.recount_tags();
            s.refresh();
            ++s.revision;
        }
        publish_folders(s);
        if (!s.syncing) s.loading=false;
        if (!operation.ready()) return {};
        auto reply=operation.result();
        operation={};
        s.transfer=-1;
        apply_reply(s,reply);
        // list_failed means the write succeeded but its subsequent GET failed.
        // Avoid offering another publish (possibly under a different identity).
        if (reply.list_failed && (action==publish || action==publish_named ||
            action==publish_anonymously || action==withdraw_public) && s.matches(target,all_files)) {
            s.public_files[target]=action!=withdraw_public;
            if (!s.in_public && s.area==published) s.refresh();
            refresh_due=true;
        }
        if (action==withdraw_public && (!reply.failed || reply.list_failed) && s.in_public)
            load_public(s);
        publish_folders(s);
        if (!reply.failed) {
            if (action==erase) reads.push_back(station::quota());
            if (action==create_link || action==erase) reads.push_back(station::list_shares());
        }
        s.syncing=!reads.empty();
        s.announce(reply.message,reply.failed);
        return reply;
    }
};
} // namespace lab
