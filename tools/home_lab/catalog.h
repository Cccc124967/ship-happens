#pragma once

#include "glyphs.h"
#include "preferences.h"
#include "cleanup_status.h"
#include "../../src/relay_update.h"
#include "../../src/relay_motion.h"
#include "file_type.h"
#include "categories.h"
#include "public_space.h"
#if RELAY_PRODUCTION
#include "station_jobs.h"
#include "transfer_queue.h"
#include <map>
#include <ctime>
#include <unordered_map>
#include <unordered_set>
#else
#include "lab_covers.h"
#endif
#include "music_source.h"
#include <include/ui_p2p.h>
#include <lunasvg.h>
#include <algorithm>
#include <array>
#include <format>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace lab {
using saya::jmn::ImageSource;

enum Area { all_files, favorites, expiring, root_dir, photos, projects, links, published, clips=orgcat::clips };
enum Panel { none, navigation, preferences, notices, upload_options, confirm_upload, sharing, details, confirm_delete, confirm_publish, new_folder, quick_view, tag_editor, move_picker, folder_info, tag_rename, tag_delete, confirm_clip };
enum Layout { list_view, icon_view, cover_view };
inline constexpr const char* view_title(int page) {
    return page == cover_view ? "大图标" : page == icon_view ? "中图标" : "清单";
}

struct MenuTarget {
    int id = -1;
    float x = 0, y = 0;
    int visit = 0;
    bool saved = false;
    bool operator==(const MenuTarget&) const = default;
};
enum Action { mode, turn_page, open, star, upload, download, share, erase, reset, clear,
              next, finish, back, returned, sort, go, panel, settings_tab, reveal, refresh_list,
              retain, publish, create_link, revoke, read_all, ask_upload, send_drop, ask_remove, info, cancel_transfer, play_movie, play_music, read_pdf, logout, local_audio, local_pdf, make_folder, toggle_photo,
              quick_open, quick_step, quick_page, quick_focused, clear_failures,
              pause_transfer, resume_transfer, retry_transfer, drag_download, toggle_multi, toggle_file,
              selection_anchor, ctrl_select, range_select, add_range, toggle_page_selection,
              scan_cleanup, run_cleanup, stop_cleanup, leave_cleanup, edit_tag, tag_saved, tag_order, tag_scrolled, untag,
              ask_move, move_here, browse_folder, folder_details,
              enter_folder, folder_up, choose_retention, rename_tag, ask_delete_tag, switch_space, select_publisher,
              publish_anonymously, publish_named, withdraw_public, send_clip, copy_image };

inline Panel tag_panel(int action) {
    switch (action) {
    case edit_tag: return tag_editor;
    case rename_tag: return tag_rename;
    case ask_delete_tag: return tag_delete;
    default: return none;
    }
}
inline bool tag_dialog(int panel) {
    return panel==tag_editor || panel==tag_rename || panel==tag_delete;
}
inline std::string tag_title(int panel,int id) {
    if (panel==tag_rename) return "重命名标签";
    if (panel==tag_delete) return "删除标签？";
    return id==0 ? "新建标签" : "编辑标签";
}

// A modified press can still turn into a drag. Defer changing selection until
// JMN confirms a click, then consume the modifier before any keyboard action.
struct SelectionPress {
    int command = -1;
    void observe(const auto& event) {
        using Phase=decltype(event.phase);
        using Button=decltype(event.button);
        using Mods=decltype(event.modifiers);
        if (event.phase==Phase::Cancel) command=-1;
        if (event.phase!=Phase::Down) return;
        command=-1;
        if (event.button!=Button::Left) return;
        if (event.modifiers==Mods::Control) command=ctrl_select;
        else if (event.modifiers==Mods::Shift) command=range_select;
        else if (event.modifiers==(Mods::Control|Mods::Shift)) command=add_range;
    }
    int take(int fallback) {
        const int result=command<0 ? fallback : command;
        command=-1;
        return result;
    }
};

#if RELAY_PRODUCTION
inline constexpr bool production=true;
#include "live_files.inc"
#else
inline constexpr bool production=false;
inline bool is_directory(int) { return false; }
inline int parent_area(int) { return root_dir; }
#include "sample_files.inc"
inline std::string directory_path(int area) { return area_title(area); }
#endif
inline bool public_item(int id) {
#if RELAY_PRODUCTION
    return !file(id).remote.public_owner.empty();
#else
    return false;
#endif
}
inline auto image_source(int id) {
#if RELAY_PRODUCTION && !defined(RELAY_ORGANIZER_DEMO)
    const auto& item=file(id);
    return item.type.kind==station::FileKind::Image && item.remote.risk.empty() ? &item.remote : nullptr;
#else
    return nullptr;
#endif
}
inline bool preview_allowed(int id) {
#if RELAY_PRODUCTION
    return file(id).remote.risk.empty();
#else
    return true;
#endif
}
inline bool is_pdf(int id) { return has_player(id) && open_action(id)==read_pdf; }
inline bool is_music(int id) { return has_player(id) && open_action(id)==play_music; }
inline bool subfolder(int area) { return area==photos || area==projects || area>clips; }
enum Order { by_time, by_type, by_size, by_name };
inline std::string folded(std::string s) {
    for (auto& c:s) if(c>='A' && c<='Z') c += 'a'-'A';
    return s;
}

// Preview is a detail of the current results. Keep the underlying view mounted
// until its thumbnail has received the cover on the return flight.
struct MovePlan;
struct Library {
    int page = list_view;
    // The three layouts share one page of the same sorted result set.
    static constexpr int page_size = 24;
    int result_page = 0;
    int area = all_files;
    bool in_public=false, public_loading=false, public_failed=false;
    int publisher=0;
    std::shared_ptr<const Publishers> publishers=std::make_shared<const Publishers>();
    SpacePosition other_space;
    std::string heading() const {
        if (!in_public) return area==all_files ? "我的文件" : std::string(area_title(area));
        const auto& name=publishers->at(publisher).name;
        return name.empty() ? "公开区" : name;
    }
    bool reading() const { return in_public ? public_loading : loading; }
    bool read_failed() const { return in_public ? public_failed : list_failed; }
    bool refreshing() const { return in_public ? public_loading : syncing; }
    int modal = none;
    int clip_answer = -1, clip_revision = 0;
    int settings_page = 0;
    int tag_revision=0, tag_id=0, drop_tag_id=-1;
    float tag_aim=-1.f;
    int target = 0;
    int quick_previous = -1, quick_direction = 0, quick_visit = 0;
    int quick_slot = -1; // Preferred row, even when the final page is shorter.
    int quick_return = -1; // One-shot focus request for a virtual row.
    int upload_folder = root_dir;
    bool unread = !production;
    relay_update::Notice update_notice;
    int quota_epoch = 0;
    bool loading = false, syncing = false, list_failed = false;
    int transfer_count = 0, transfer_running = 0, transfer_paused = 0, transfer_errors = 0;
    std::vector<int> places{all_files,favorites,expiring,root_dir,photos,projects,links,published,clips};
    Preferences prefs;
    CleanupStatus cleanup;
    int destination = root_dir;
#if RELAY_PRODUCTION
    int revision = 0;
    std::shared_ptr<const MovePlan> move_plan;
    station::TransferRows transfer_rows;
    station::TransferCounts transfer_counts() const {
        return {transfer_count,transfer_running,transfer_paused,transfer_errors};
    }
    std::string drop_label,drop_summary,drop_warning,drop_error;
    bool scanning=false, only_folders=false, folders_pending=false, folders_failed=false;
    struct Location {
        int area, page, slot;
        std::string query;
        bool operator==(const Location&) const = default;
    };
    std::vector<Location> trail;
    std::vector<bool> shared{false}, public_files{false}, saved{false}, present{false};
    std::vector<int> remaining{0};
    std::vector<int> offsets;
#else
    int upload_days = 30;
    std::array<bool,std::size(files)> shared{true,true};
    std::array<bool,std::size(files)> public_files{true,false,false,false,false,false,true};
    std::array<int,std::size(files)> remaining{};
    std::array<bool,std::size(files)> saved{true,false,false,true};
    std::array<bool,std::size(files)> present{};
#endif
    int selected = 0;
    int previous = -1;
    int direction = 1;
    int last_viewed = -1;
    int nav_request = 0;
    int order = by_time;
    bool reverse = false;
    bool preview = false;
    bool revealed = false;
    bool immersive = false;
    bool closing = false;
    std::string query;
    std::vector<int> ids;
    // Stable file slots survive sorting, pagination and virtual row recycling.
    // Share the immutable selection with mounted views until a mark changes.
    bool multi_select = false;
    int mark_anchor = -1;
    std::shared_ptr<const std::vector<int>> marks;
    int marked_folders = 0;
    int transfer = -1;
    bool sending = false;
    std::string notice;
    int serial = 0;
    bool notice_failed = false;
    // Keep the drop acknowledgement visible even if a small file finishes immediately.
    int drag_download_serial = 0;
    int drag_download_count = 0;
    Library() {
#if RELAY_PRODUCTION
        places={all_files,favorites,expiring,root_dir,links,published,clips};
#else
        for (int i=0;i<int(std::size(files));++i) remaining[i]=files[i].days;
        present.fill(true);
        present[upload_id]=false;
        refresh();
#endif
    }
    bool operator==(const Library&) const = default;

    bool available(int id) const {
        if (id<0 || id>=int(present.size())) return false;
#if RELAY_PRODUCTION
        if (in_public) {
            const auto& user=publishers->at(publisher);
            const auto& item=file(id);
            return item.published_now && item.remote.anonymous==user.anonymous && item.remote.public_owner==user.name;
        }
#endif
        return present[id];
    }
    bool can_preview(int id) const { return available(id) && !is_directory(id) && preview_allowed(id); }
    int count() const { return static_cast<int>(ids.size()); }
    int at(int index) const { return index>=0 && index<count() ? ids[index] : -1; }
    bool is_saved(int id) const { return id>=0 && id<int(saved.size()) && saved[id]; }
    bool busy() const { return transfer>=0; }
    bool movie_focused() const { return preview && !closing && has_player(selected) && open_action(selected)==play_movie; }
    bool music_focused() const { return preview && !closing && is_music(selected); }
    bool photo_visible() const {
        return preview && !closing && file(selected).type.kind==station::FileKind::Image &&
               (revealed || automatic_art(selected,prefs));
    }
    std::string total() const {
        return std::to_string(count())+(production && (is_folder() || (count() && is_directory(ids.front()))) ? " 项" : " 个文件");
    }
    int index(int id) const {
#if RELAY_PRODUCTION
        return id>=0 && id<int(offsets.size()) ? offsets[id] : count();
#else
        return int(std::find(ids.begin(),ids.end(),id)-ids.begin());
#endif
    }
    int page_count() const { return (count()+page_size-1)/page_size; }
    int page_start() const { return result_page*page_size; }
    int page_length() const { return std::min(page_size,count()-page_start()); }
    int page_offset(int offset) const { return page_start()+std::min(offset,page_length()); }
    int local_index(int id) const { return index(id)-page_start(); }
    bool on_page(int id) const { return local_index(id)>=0 && local_index(id)<page_length(); }
    int marked_count() const { return marks ? int(marks->size()) : 0; }
    std::string selection_label() const { return "已选 "+std::to_string(marked_count())+" 项"; }
    bool marked(int id) const {
        // A single row or Ctrl-click is visible before the multi-select toolbar opens.
        return marks && std::binary_search(marks->begin(),marks->end(),id);
    }
    bool page_selected() const {
        if (page_length()<=0 || marked_count()<page_length()) return false;
        return std::all_of(ids.begin()+page_start(),ids.begin()+page_offset(page_size),
                           [&](int id){ return marked(id); });
    }
    void replace_marks(std::vector<int> next) {
        if (next.size()>1) multi_select=true;
        marked_folders=int(std::count_if(next.begin(),next.end(),is_directory));
        marks=next.empty() ? nullptr : std::make_shared<const std::vector<int>>(std::move(next));
    }
    void set_multi(bool active) {
        multi_select=active;
        if (!active) {
            mark_anchor=-1;
            replace_marks({});
        }
    }
    void select_items(int action,int id) {
        if (preview || modal!=none || area==clips) return;
        if (action==toggle_page_selection) {
            if (id!=result_page || page_length()<=0) return;
        } else if (!on_page(id) || !available(id)) return;

        if (action==selection_anchor) {
            if (!multi_select) {
                replace_marks({id});
                mark_anchor=id;
            }
            return;
        }
        if (action==ctrl_select || action==toggle_file) {
            if (!multi_select && action==toggle_file) return;
            std::vector<int> next;
            if (marks) next=*marks;
            const auto it=std::lower_bound(next.begin(),next.end(),id);
            if (it!=next.end() && *it==id) next.erase(it);
            else next.insert(it,id);
            mark_anchor=next.empty() ? -1 : id;
            replace_marks(std::move(next));
            return;
        }
        // Resolve the anchor against the current display order. Only the
        // resulting immutable selection is sorted by stable slot for lookup.
        const bool page_action=action==toggle_page_selection;
        const bool remove=page_action && page_selected();
        int first=page_start(), end=page_offset(page_size);
        if (page_action) {
            multi_select=true;
            if (!remove) mark_anchor=at(first);
            else if (on_page(mark_anchor)) mark_anchor=-1;
        } else {
            if (index(mark_anchor)>=count()) mark_anchor=id;
            first=std::min(index(mark_anchor),index(id));
            end=std::max(index(mark_anchor),index(id))+1;
        }
        std::vector<int> range(ids.begin()+first,ids.begin()+end);
        std::sort(range.begin(),range.end());
        if (!marks || action==range_select) {
            replace_marks(std::move(range));
            return;
        }
        std::vector<int> next;
        next.reserve(marks->size()+(remove ? 0 : range.size()));
        if (remove)
            std::set_difference(marks->begin(),marks->end(),range.begin(),range.end(),std::back_inserter(next));
        else
            std::set_union(marks->begin(),marks->end(),range.begin(),range.end(),std::back_inserter(next));
        replace_marks(std::move(next));
    }
    int drag_count(int id) const { return !preview && marked(id) ? marked_count() : 1; }
    bool drag_has_folder(int id) const { return is_directory(id) || (!preview && marked_folders && marked(id)); }
    std::vector<int> drag_ids(int id) const {
        if (!on_page(id) || !available(id)) return {};
        if (drag_count(id)==1) return {id};
        auto result=*marks;
        // Keep the queue and same-name suffixes in the current display order,
        // regardless of which selected file was grabbed.
        std::sort(result.begin(),result.end(),[&](int a,int b){ return index(a)<index(b); });
        return result;
    }
    int anchor_row(int columns = 1) const {
        const int id=preview ? selected : modal==quick_view ? target : quick_return>=0 ? quick_return : last_viewed;
        return on_page(id) ? local_index(id)/columns : -1;
    }
    int quick_destination(int action,int delta) const {
        if (modal!=quick_view || preview || page!=list_view || area==clips ||
            (delta!=-1 && delta!=1) || !on_page(target) || !can_preview(target)) return -1;
        int id=-1;
        if (action==quick_step) {
            int pos=index(target)+delta;
            while (pos>=0 && pos<count() && !can_preview(at(pos))) pos+=delta;
            id=at(pos);
        } else if (action==quick_page && file(target).type.kind!=station::FileKind::Pdf) {
            const int dest=result_page+delta;
            if (dest<0 || dest>=page_count()) return -1;
            const int slot=quick_slot>=0 ? quick_slot : local_index(target);
            int pos=std::min(count()-1,dest*page_size+slot);
            while (pos<count() && !can_preview(at(pos))) ++pos;
            if (pos>=(dest+1)*page_size) return -1;
            id=at(pos);
        }
        return can_preview(id) ? id : -1;
    }
    std::string position() const { return std::to_string(index(selected)+1)+"  /  "+std::to_string(count()); }
    int folder(int id) const { return !production && id==upload_id ? upload_folder : file(id).folder; }
    bool is_folder() const { return area==root_dir || subfolder(area); }
#if RELAY_PRODUCTION
    void recount_tags() {
        orgcat::clear_counts();
        std::map<int,int> children;
        int roots=0;
        for(int i=1;i<int(present.size());++i) if(present[i]) {
            ++children[file(i).folder];
            if (root_item(i)) ++roots;
            if (!is_directory(i)) orgcat::count_file(file(i).type,is_saved(i),matches(i,expiring));
        }
        orgcat::counts.areas[all_files]=roots;
        for (const auto& [area,slot]:remote.directory_slots) if (present[slot]) {
            auto& f=remote.items[slot];
            f.size=std::to_string(children[area])+" 项";
            f.size_bytes=children[area];
        }
        for(const auto& [id,rule]:orgcat::catalog.rules) if(orgcat::manual(id)) {
            auto& n=orgcat::counts.areas[id];
            for (const auto& file_id:rule.files) {
                const auto it=remote.slots.find(file_id);
                if(it!=remote.slots.end() && matches(it->second,all_files)) ++n;
            }
        }
        ++tag_revision;
    }
    bool root_item(int id) const {
        const int parent=file(id).folder;
        // Don't briefly flatten a large tree while folder metadata is loading.
        // Once loading ends, an orphan remains discoverable even on a failed read.
        return parent==root_dir || (!folders_pending && !remote.folders.contains(parent));
    }
#endif
    bool matches(int id, int scope) const {
        if (id<0 || id>=int(present.size()) || !present[id]) return false;
#if RELAY_PRODUCTION
        // File-only commands, tags and quick preview use this predicate.
        if (is_directory(id)) return false;
        if(scope<0) return orgcat::matches(scope,file(id).type,file(id).remote.id,false,false);
#endif
        switch (scope) {
        case all_files: return true;
        case favorites: return saved[id];
        case expiring: return remaining[id]>0 && remaining[id]<=3;
        case links: return shared[id];
        case published: return public_files[id];
        default: return folder(id)==scope;
        }
    }
    // A public row is read-only. Resolve a withdrawal to the signed-in
    // account's own private record, never to a display name or public slot.
    int withdrawal_slot(int id) const {
#if RELAY_PRODUCTION
        if (!in_public) return matches(id,published) ? id : -1;
        if (!available(id) || !on_page(id) || !publishers->at(publisher).owns(prefs.account)) return -1;
        const auto it=remote.slots.find(file(id).remote.id);
        if (it!=remote.slots.end() && matches(it->second,published) && !file(it->second).remote.anonymous)
            return it->second;
#endif
        return -1;
    }
    int amount(int scope) const {
        int result=0;
#if RELAY_PRODUCTION
        if (scope==all_files || scope==root_dir || subfolder(scope)) {
            for (int i=1;i<int(present.size());++i)
                if (present[i] && (scope==all_files ? root_item(i) : file(i).folder==scope)) ++result;
            return result;
        }
#endif
        for (int i=0;i<int(present.size());++i) if(matches(i,scope)) ++result;
        return result;
    }
    std::string lifetime(int id) const {
        return remaining[id] ? std::to_string(remaining[id])+" 天后到期" : "长期保留";
    }
    std::string meta(int id) const {
        if(area==links) return "取件链接  ·  "+std::string(file(id).size);
        if(area==published) return "已公开  ·  "+std::string(file(id).size);
        return std::string(file(id).type.label())+"  ·  "+file(id).size;
    }
#if RELAY_PRODUCTION
    const NoticeSnapshot& notices_list() const { return remote.inbox; }
    const std::vector<ShareRow>& share_rows(int id) const {
        static const std::vector<ShareRow> empty;
        if (!matches(id,all_files)) return empty;
        const auto it=remote.shares.by_file.find(file(id).remote.id);
        return it==remote.shares.by_file.end() ? empty : it->second;
    }
    long long revoke_id(int slot) const {
        if (modal!=sharing) return 0;
        for (const auto& row:share_rows(target))
            if (row.slot==slot) return row.id;
        return 0;
    }
    void update_shares(const station::Reply& reply) {
        if (reply.shares) remote.shares.replace(*reply.shares);
        if (reply.revoked_share_id) remote.shares.remove(reply.revoked_share_id);
        shared.assign(present.size(),false);
        for (const auto& [file_id,rows]:remote.shares.by_file) {
            const auto it=remote.slots.find(file_id);
            if (it!=remote.slots.end() && matches(it->second,all_files)) shared[it->second]=true;
        }
    }
#else
    std::string link(int id) const { return "relay.test/s/demo-" + std::to_string(id+1); }
#endif
    void refresh() {
        const int old=index(selected);
        ids.clear();
        const auto q=folded(query);
#if RELAY_PRODUCTION
        if (in_public) {
            for (int i:publishers->at(publisher).files)
                if (q.empty() || folded(file(i).name).find(q)!=std::string::npos) ids.push_back(i);
        } else for (int i=1;i<int(present.size());++i) {
            if (!present[i]) continue;
            const bool visible=area==all_files ? (!q.empty() || root_item(i)) :
                               is_folder() ? file(i).folder==area : matches(i,area);
            if (visible && (q.empty() || folded(file(i).name).find(q)!=std::string::npos)) ids.push_back(i);
        }
        const auto& files=remote.items;
        if (order==by_time) std::stable_sort(ids.begin(),ids.end(),[&](int a,int b){return file(a).remote.created_at>file(b).remote.created_at;});
#else
        // Newest first. These IDs stay stable across all three presentations.
        for (int i : {upload_id,0,6,1,4,2,3,5,8,9,10,11,12}) {
            if (!matches(i,area)) continue;
            if (folded(files[i].name).find(q)==std::string::npos) continue;
            ids.push_back(i);
        }
#endif
        if (order==by_type) std::stable_sort(ids.begin(),ids.end(),[&](int a,int b){return std::string_view(files[a].content_type)<files[b].content_type;});
        if (order==by_size) std::stable_sort(ids.begin(),ids.end(),[&](int a,int b){return files[a].size_bytes>files[b].size_bytes;});
        if (order==by_name) std::sort(ids.begin(),ids.end(),[&](int a,int b){return std::string_view(files[a].name)<files[b].name;});
        if (reverse) std::reverse(ids.begin(),ids.end());
#if RELAY_PRODUCTION
        if (!remote.directory_slots.empty()) std::stable_partition(ids.begin(),ids.end(),is_directory);
        offsets.assign(present.size(),count());
        for (int i=0;i<count();++i) offsets[ids[i]]=i;
#endif
        if (index(mark_anchor)>=count()) mark_anchor=-1;
        if (marks) {
            const auto missing=[&](int id){ return index(id)>=count(); };
            if (std::any_of(marks->begin(),marks->end(),missing)) {
                auto kept=*marks;
                std::erase_if(kept,missing);
                replace_marks(std::move(kept));
            }
        }
        if (ids.empty()) {
            preview=closing=revealed=immersive=false;
            last_viewed=-1;
        } else if (index(selected)==count()) {
            revealed=immersive=false;
            selected=preview ? ids[std::min(old,count()-1)] : ids.front();
        }
        if (immersive && !photo_visible()) immersive=false;
        // Only a live preview follows its file across page boundaries. A
        // background refresh must not drag the browser back to an old selection.
        if (preview) result_page=index(selected)/page_size;
        else if (modal==quick_view && index(target)<count()) result_page=index(target)/page_size;
        else result_page=std::min(result_page,std::max(0,page_count()-1));
        if (!on_page(quick_return)) quick_return=-1;
        if (!on_page(last_viewed)) last_viewed=-1;
    }
    void announce(std::string value,bool failed=false) {
        notice=std::move(value);
        notice_failed=failed;
        ++serial;
    }
};

// Two distinct gap keys keep the visible numbers stable in JMN's keyed row.
inline std::vector<int> page_links(int page,int pages) {
    std::vector<int> links;
    const int last=pages-1;
    if (pages<=7) {
        for (int i=0;i<pages;++i) links.push_back(i);
    } else if (page<4) links={0,1,2,3,4,-2,last};
    else if (page>last-4) links={0,-1,last-4,last-3,last-2,last-1,last};
    else links={0,-1,page-1,page,page+1,-2,last};
    return links;
}

#if RELAY_PRODUCTION
inline void append_slot(Library& s) {
    remote.items.emplace_back();
    s.present.push_back(false);
    s.saved.push_back(false);
    s.remaining.push_back(0);
    s.public_files.push_back(false);
    s.shared.push_back(false);
}

inline std::string local_date(long long value) {
    if (value<=0) return "—";
    std::time_t stamp=value;
    std::tm local{};
    char result[32]{};
    if (localtime_s(&local,&stamp) || !std::strftime(result,sizeof(result),"%m-%d  %H:%M",&local)) return "—";
    return result;
}

#include "public_catalog.inc"

// Slot IDs never change during a login. A refresh can move a row without
// changing its P2P anchor, and a retiring preview still has a valid record.
inline void install_files(Library& s,const std::vector<fs_api::FileEntry>& entries) {
    const auto now=std::time(nullptr);
    for (const auto& [key,slot]:remote.slots) s.present[slot]=false;
    for (const auto& entry:entries) {
        if (entry.id.empty()) continue;
        const auto [it,added]=remote.slots.try_emplace(entry.id,int(remote.items.size()));
        if (added) append_slot(s);
        const int id=it->second;
        auto& f=remote.items[id];
        f.remote=entry;
        f.name=entry.name;
        f.size=entry.size_text;
        f.size_bytes=entry.size_bytes;
        f.content_type=entry.content_type;
        f.time=local_date(entry.created_at);
        f.type=entry.type;
        f.folder=folder_index(entry.folder_id);
        f.illustration=f.type.thumbnail || f.type.preview==station::ServerPreview::Image ? id : -1;
        s.present[id]=true;
        s.saved[id]=remote.favorites.contains(entry.id);
        s.remaining[id]=entry.persistent || !entry.expires_at ? 0 :
            int(std::clamp((entry.expires_at-now+86399)/86400,1LL,999999LL));
        s.public_files[id]=entry.is_public;
    }
    if (!s.in_public && !s.matches(s.target,all_files) && (s.modal==details || s.modal==sharing ||
        s.modal==confirm_delete || s.modal==confirm_publish)) s.modal=none;
    s.recount_tags();
    s.list_failed=false;
}

inline void install_folders(Library& s,const std::vector<fs_api::Folder>& entries,bool replace=true) {
    if (replace) {
        s.folders_pending=s.folders_failed=false;
        for (const auto& [area,slot]:remote.directory_slots) s.present[slot]=false;
        remote.folders.clear();
    }
    for (const auto& entry:entries) {
        if (entry.id.empty() || entry.id=="root") continue;
        const int area=folder_index(entry.id);
        const auto [it,added]=remote.directory_slots.try_emplace(area,int(remote.items.size()));
        if (added) append_slot(s);
        remote.folders[area]=entry;
        auto& row=remote.items[it->second];
        row.directory=area;
        row.folder=entry.parent_id=="root" ? root_dir : folder_index(entry.parent_id);
        row.name=entry.name;
        row.content_type="文件夹";
        row.remote.created_at=entry.created_at;
        row.time=local_date(entry.created_at);
        s.present[it->second]=true;
    }
    s.places={all_files,favorites,expiring,root_dir};
    for (const auto& [area,item]:remote.folders) s.places.push_back(area);
    s.places.insert(s.places.end(),{links,published,clips});
    if (subfolder(s.area) && !remote.folders.contains(s.area)) {
        s.area=root_dir;
        s.trail.clear();
        s.query.clear();
        s.set_multi(false);
    }
    s.recount_tags();
}
// Freeze the full catalog at release, before the Shell picker or a refresh can
// change the displayed page. A search may select a parent and its descendants.
inline station::DownloadTree download_selection(const Library& s,const std::vector<int>& selection) {
    if (s.folders_pending || s.folders_failed || s.loading || s.list_failed) return {};
    std::unordered_set<int> chosen;
    for (const int id:selection) {
        if (id<=0 || id>=int(s.present.size()) || !s.present[id]) return {};
        if (is_directory(id)) chosen.insert(file(id).directory);
    }
    if (chosen.empty()) return {};
    std::unordered_map<int,std::vector<int>> children;
    for (int i=1;i<int(s.present.size());++i)
        if (s.present[i] && file(i).folder!=root_dir) children[file(i).folder].push_back(i);

    station::DownloadTree tree;
    std::vector<int> areas;
    std::unordered_set<int> seen;
    auto add=[&](int id,std::size_t parent) {
        const auto& f=file(id);
        if (!seen.insert(id).second) return false;
        if (is_directory(id)) {
            if (!remote.folders.contains(f.directory)) return false;
            areas.push_back(f.directory);
            tree.folders.push_back({parent,f.name});
        } else {
            if (f.remote.id.empty()) return false;
            tree.files.push_back({parent,f.remote});
        }
        return true;
    };
    for (const int id:selection) {
        int parent=file(id).folder;
        for (int depth=0;parent!=root_dir && !chosen.contains(parent);++depth) {
            if (depth>=64 || !remote.folders.contains(parent)) return {};
            parent=parent_area(parent);
        }
        if (parent==root_dir && !add(id,0)) return {};
    }
    for (std::size_t i=0;i<areas.size();++i) {
        const auto found=children.find(areas[i]);
        if (found==children.end()) continue;
        for (int id:found->second) if (!add(id,i+1)) return {};
    }
    return tree;
}
#endif

inline Library start_lab() {
    Library s;
    s.prefs = load_preferences();
    motion_mode = s.prefs.motion;
    return s;
}
inline Library search(Library s, const std::string& value) {
    s.quick_return=-1;
    s.last_viewed=-1;
    s.query=value;
    s.result_page=0;
    s.refresh();
    return s;
}
inline Library change(Library s, int action, int id) {
    if(s.closing && action!=returned && action!=finish && action!=reset) return s;
#if RELAY_PRODUCTION
    if (action==switch_space) {
        if ((id==0 || id==1) && s.in_public!=(id==1) && !s.preview && s.modal==none) swap_space(s);
        return s;
    }
    if (action==select_publisher) { choose_publisher(s,id); return s; }
    if (s.in_public) {
        if (action==go) swap_space(s);
        else if (action==ask_upload || action==ask_remove || action==share || action==star ||
                 action==enter_folder || action==folder_up || action==erase || action==publish ||
                 action==retain || action==ask_move || action==create_link) return s;
    }
    if ((action==open || action==quick_open) && !preview_allowed(id)) {
        if (s.on_page(id)) s.announce("此文件存在风险，已禁用预览",true);
        return s;
    }
    if (action==quick_open && is_directory(id)) {
        if (s.preview || s.multi_select || s.modal!=none || !s.on_page(id)) return s;
        action=open;
    }
    if (action==enter_folder) {
        if (!s.on_page(id) || !is_directory(id) || !remote.folders.contains(file(id).directory) ||
            s.multi_select || s.modal!=none || (s.preview && s.selected!=id)) return s;
        s.trail.push_back({s.area,s.result_page,id,s.query});
        id=file(id).directory;
        action=go;
    } else if (action==folder_up) {
        if (!s.is_folder() || s.preview || s.modal!=none) return s;
        if (!s.trail.empty()) {
            auto from=std::move(s.trail.back());
            s.trail.pop_back();
            if (!subfolder(from.area) || remote.folders.contains(from.area)) {
                s.area=from.area;
                s.query=std::move(from.query);
                s.result_page=from.page;
                s.last_viewed=from.slot;
                s.quick_return=-1;
                s.set_multi(false);
                s.refresh();
                ++s.nav_request;
                return s;
            }
            s.trail.clear();
        }
        action=go;
        id=subfolder(s.area) ? parent_area(s.area) : all_files;
    } else if (action==go || action==clear) s.trail.clear();
#endif
    if (action==quick_focused) {
        if (id==s.quick_return) s.quick_return=-1;
        return s;
    }
    if (action==go || action==mode || action==turn_page || action==sort || action==clear ||
        action==open || action==quick_open || action==settings_tab || action==panel) s.quick_return=-1;
    // Toggling the viewport keeps the current file, cache key and one-time
    // permission intact. Esc first undoes this step, then exits the preview.
    if (action==toggle_photo || (action==back && s.immersive)) {
        if (s.modal==none && (action==back || (id==s.selected && s.photo_visible()))) {
            s.immersive=!s.immersive;
            ++s.nav_request;
        }
        return s;
    }
    if (action==next && s.count()<2) return s;
    const int before=s.selected;
    const bool was_open=s.preview;
    if (action == open || action == next || action == back || action == panel ||
        action == settings_tab || action == share || action == info || action == go) {
        s.revealed = false;
        if (action!=next) s.immersive=false;
    }
    switch(action) {
    case toggle_multi:
        if (!s.preview && s.modal==none && s.area!=clips) s.set_multi(!s.multi_select);
        return s;
    case toggle_file: case ctrl_select: case selection_anchor:
    case range_select: case add_range: case toggle_page_selection:
        s.select_items(action,id);
        return s;
    case quick_open:
        // A row may have left the current virtual page before its input is
        // handled. Keep the full preview's selection and scroll anchor intact.
        if (!s.preview && s.page==list_view && s.area!=clips && s.modal==none &&
            s.on_page(id) && s.can_preview(id)) {
            s.target=id;
            s.quick_previous=-1;
            s.quick_direction=0;
            s.quick_slot=s.local_index(id);
            s.modal=quick_view;
        }
        return s;
    case quick_step:
    case quick_page: {
        const int dest=s.quick_destination(action,id);
        if (dest<0) return s;
        s.quick_previous=s.target;
        s.quick_direction=action==quick_page ? id*2 : id;
        s.target=dest;
        s.result_page=s.index(dest)/s.page_size;
        if (action==quick_step) s.quick_slot=s.local_index(dest);
        s.last_viewed=-1;
        ++s.quick_visit;
        ++s.nav_request;
        return s;
    }
    case reveal:
        if (s.preview && s.modal == none && id == s.selected) {
            s.revealed = !s.revealed;
            if (!s.revealed) s.immersive=false;
            ++s.nav_request;
        }
        return s;
    case mode: if(!s.preview) s.page=id; return s;
    case turn_page:
        if (!s.preview && s.modal==none && id>=0 && id<s.page_count() && id!=s.result_page) {
            s.result_page=id;
            s.last_viewed=-1;
            ++s.nav_request;
        }
        return s;
    case sort:
        s.reverse=s.order==id && !s.reverse;
        s.order=id;
        break;
    case go:
        s.set_multi(false);
        s.preview=false; s.area=id; s.modal=none; s.query.clear(); s.last_viewed=-1;
        break;
    case settings_tab: s.settings_page=id; s.modal=preferences; return s;
    case panel:
        if (id==confirm_clip) {
            if (s.area!=clips || s.preview || s.modal!=none || !s.prefs.ask_retention) return s;
            s.clip_answer=-1;
        }
        if (s.modal==quick_view && id==none && s.on_page(s.target) && s.can_preview(s.target)) {
            s.quick_return=s.target;
            ++s.nav_request;
        }
        s.modal=id;
        if(s.preview && id==none) ++s.nav_request;
        return s;
    case send_clip:
        if (s.modal==confirm_clip && s.area==clips && station::valid_retention(id)) {
            s.clip_answer=id;
            ++s.clip_revision;
            s.modal=none;
        }
        return s;
    case choose_retention:
        if (s.modal==none && !s.preview && id!=s.prefs.retention_choice() && !set_retention_choice(s.prefs,id))
            s.announce("保存时间更新失败，请检查本机写入权限");
        return s;
#if !RELAY_PRODUCTION
    case read_all: s.unread=false; s.modal=none; if(s.preview) ++s.nav_request; return s;
    case refresh_list: if (!s.busy()) s.announce("已刷新离线示例"); break;
#endif
    case ask_upload: s.modal=upload_options; return s;
    case ask_remove: s.modal=confirm_delete; s.target=id; return s;
    case info:
        if (s.available(id)) { s.modal=details; s.target=id; }
        return s;
#if !RELAY_PRODUCTION
    case retain:
        s.remaining[id]=s.remaining[id] ? 0 : 30;
        s.modal=none; s.announce(s.lifetime(id)); break;
    case publish:
        s.public_files[id]=!s.public_files[id];
        s.modal=none; s.announce(s.public_files[id] ? "已在演示中公开" : "已撤下公开文件"); break;
    case cancel_transfer: s.transfer=-1; s.announce("已取消传输"); break;
#endif
    case open:
        if (s.index(id)==s.count()) return s;
        s.selected=id;
        s.preview=true;
        break;
    case back:
        if (s.preview) s.closing=true;
        break;
    case returned:
        if (s.closing) {
            s.preview=s.closing=false;
            s.last_viewed=s.selected;
        }
        break;
    case next:
        if (s.count()) {
            const int i=s.index(s.selected);
            for (int n=1;n<=s.count();++n) {
                const int next=s.at((i+(id>0 ? n : -n)+s.count())%s.count());
                if (preview_allowed(next)) { s.selected=next; break; }
            }
        }
        break;
    case share: s.target=id; s.modal=sharing; return s;
#if RELAY_PRODUCTION
    case star:
        if (!s.matches(id,all_files)) return s;
        s.saved[id]=!s.saved[id];
        if (!tag_files(s.prefs.account,favorites,{file(id).remote.id},s.saved[id])) {
            s.saved[id]=!s.saved[id];
            s.announce("无法保存收藏，请检查本机权限");
        } else s.recount_tags();
        break;
#else
    case star: s.saved[id]=!s.saved[id]; break;
    case upload:
    case download:
        if(s.busy()) return s;
        s.modal=none;
        s.sending=action==upload;
        if(s.sending) {
            s.upload_days=station::retention_days(s.prefs.upload_retention(id));
            s.destination=s.is_folder() ? s.area : root_dir;
        }
        s.transfer=s.sending ? upload_id : id;
        s.announce(s.sending ? "正在模拟上传" : "正在模拟下载");
        break;
    case finish:
        if(!s.busy()) return s;
        if (s.sending) {
            s.announce(s.present[upload_id] ? "演示文件已更新" : "已添加几何海报.svg");
            if(!s.present[upload_id]) s.saved[upload_id]=s.shared[upload_id]=s.public_files[upload_id]=false;
            s.present[upload_id]=true;
            s.upload_folder=s.destination;
            s.remaining[upload_id]=s.upload_days;
            if(!s.preview) {
                if(s.area!=all_files) s.area=s.upload_folder;
                s.query.clear();
                s.selected=s.last_viewed=upload_id;
            }
        } else {
            s.announce("模拟下载完成");
        }
        s.transfer=-1;
        break;
    case create_link: s.shared[id]=true; break;
    case revoke: s.shared[id]=false; s.modal=none; s.announce("已撤销演示链接"); break;
    case erase:
        s.modal=none;
        if(s.busy()) return s;
        s.present[id]=s.shared[id]=s.public_files[id]=s.saved[id]=false;
        s.announce(std::string("已移除  ")+files[id].name);
        break;
    case reset: {
        Library fresh;
        fresh.prefs = s.prefs;
        return fresh;
    }
#endif
    case clear: s.set_multi(false); s.area=all_files; s.query.clear(); s.last_viewed=-1; break;
    }
    if (action==sort || action==go || action==clear) {
        s.result_page=0;
        s.last_viewed=-1;
    }
    s.refresh();
    if (!s.preview || s.selected != before) s.revealed = false;
    if (!s.preview && (action==sort || action==go || action==clear)) ++s.nav_request;
    if (s.preview && action!=finish) {
        ++s.nav_request;
        if (!was_open) s.previous=-1;
        else if (before!=s.selected) {
            s.previous=before;
            s.direction=action==next ? id : s.index(before)>s.index(s.selected) ? -1 : 1;
        }
    }
    return s;
}
#if RELAY_PRODUCTION
// Both list and grid drags use the same selection rules as Shell downloads.
// Keep the remote identities, never transient slots, in the membership file.
inline void assign_selection(Library& s,int tag,int slot,bool add=true) {
    if (!orgcat::accepts(tag) || s.preview || s.modal!=none || s.drag_has_folder(slot)) return;
    const auto selected=s.drag_ids(slot);
    std::vector<std::string> ids;
    for (int i:selected) {
        if (s.matches(i,all_files) && s.matches(i,tag)!=add) ids.push_back(file(i).remote.id);
    }
    if (ids.empty()) {
        if (!selected.empty() && add) s.announce("文件已在「"+orgcat::title(tag)+"」中");
        return;
    }
    if (!tag_files(s.prefs.account,tag,ids,add)) {
        s.announce("无法保存标签，请检查本机写入权限");
        return;
    }
    if (tag==favorites) for (int i:selected) s.saved[i]=add;
    s.set_multi(false);
    s.recount_tags();
    if (s.area==tag) s.refresh();
    s.announce(std::to_string(ids.size())+" 个文件已"+(add ? "加入「" : "移出「")+orgcat::title(tag)+"」");
}
inline void tags_changed(Library& s,int tag) {
    s.modal=none;
    s.recount_tags();
    if (s.area!=tag) return;
    if (!orgcat::contains(tag)) s=change(std::move(s),go,all_files);
    else s.refresh();
}
#endif
inline int columns(float w, bool large) {
    if (large) return w>=1160 ? 4 : w>=780 ? 3 : 2;
    return w>=1120 ? 5 : w>=838 ? 4 : w>=626 ? 3 : 2;
}
inline std::vector<int> rows(int count,int cols) {
    std::vector<int> result;
    for(int i=0;i<count;i+=cols)result.push_back(i);
    return result;
}
} // namespace lab
