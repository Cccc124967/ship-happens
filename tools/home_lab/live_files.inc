// Included by catalog.h inside namespace lab. One signed-in workspace owns
// this UI-thread store. Jobs receive value copies of remote descriptors.
struct File {
    fs_api::FileEntry remote;
    std::string name, size, time, content_type;
    long long size_bytes = 0;
    int illustration = -1, folder = root_dir;
    bool published_now = false;
    int directory = 0; // Nonzero only for a folder row. 'folder' remains the parent.
    station::FileType type;
    saya::jmn::P2PAnchor anchor;
};
// JMN events carry 32-bit Int, while server share IDs are 64-bit. Keep a
// stable, non-recycled key across refreshes, independent of the row order.
struct ShareRow {
    int slot = 0;
    long long id = 0;
    std::string url;
    bool operator==(const ShareRow&) const = default;
};
struct ShareIndex {
    struct Key { int slot; std::string file_id; };
    int next_slot = 1;
    std::map<long long,Key> keys;
    std::map<std::string,std::vector<ShareRow>> by_file;

    void replace(const std::vector<fs_api::Share>& shares) {
        std::map<long long,Key> previous;
        previous.swap(keys);
        by_file.clear();
        for (const auto& share:shares) {
            if (share.id<=0 || share.file_id.empty() || keys.contains(share.id)) continue;
            const auto it=previous.find(share.id);
            const int slot=it!=previous.end() && it->second.file_id==share.file_id
                ? it->second.slot : next_slot++;
            keys.emplace(share.id,Key{slot,share.file_id});
            by_file[share.file_id].push_back({slot,share.id,share.url});
        }
    }
    void remove(long long id) {
        const auto it=keys.find(id);
        if (it==keys.end()) return;
        const auto group=by_file.find(it->second.file_id);
        std::erase_if(group->second,[id](const auto& row) { return row.id==id; });
        if (group->second.empty()) by_file.erase(group);
        keys.erase(it);
    }
};
using NoticeSnapshot = std::shared_ptr<const std::vector<fs_api::Notice>>;
struct RemoteCatalog {
    std::vector<File> items{File{}}; // Slot 0 is the empty selection.
    std::map<std::string,int> slots, directories;
    // The public resource and the owner's private resource may share a file ID.
    std::map<std::pair<std::string,std::string>,int> public_slots;
    std::map<std::string,int> publisher_keys;
    std::map<int,fs_api::Folder> folders;
    std::map<int,int> directory_slots;
    ShareIndex shares;
    NoticeSnapshot inbox = std::make_shared<const std::vector<fs_api::Notice>>();
    std::optional<fs_api::Quota> quota;
    FavoriteIds favorites;
};
inline thread_local RemoteCatalog remote;
inline thread_local float usage = 0;
inline thread_local int movie_id = -1;
inline constexpr int upload_id = -1;
inline constexpr int music_illustration=-2, movie_illustration=-3;
inline constexpr bool local_music=false;
inline const File& file(int id) { return remote.items[id>0 && id<int(remote.items.size()) ? id : 0]; }
inline bool is_directory(int id) { return file(id).directory!=0; }
struct Thumbs {
    saya::jmn::P2PAnchor at(int id) const { return file(id).anchor; }
    bool operator==(const Thumbs&) const = default;
};
inline std::string area_title(int area) {
    if (area<0) return orgcat::title(area);
    static constexpr const char* names[]={"全部文件","我的收藏","即将到期","根目录","","","取件链接","我的公开","共享剪切板"};
    if (area>=0 && area<=clips) return names[area];
    auto i=remote.folders.find(area);
    return i==remote.folders.end() ? "文件夹" : i->second.name;
}
inline int folder_index(const std::string& id) {
    if (id.empty()) return root_dir;
    return remote.directories.try_emplace(id,int(remote.directories.size())+clips+1).first->second;
}
inline int parent_area(int area) {
    auto i=remote.folders.find(area);
    if (i==remote.folders.end()) return root_dir;
    auto it=remote.directories.find(i->second.parent_id);
    return it==remote.directories.end() ? root_dir : it->second;
}
inline std::string directory_path(int area) {
    if (area<=clips) return area_title(area);
    auto path=area_title(area);
    for (int depth=1;depth<64 && (area=parent_area(area))>clips;++depth)
        path=area_title(area)+" / "+path;
    return path;
}
inline int directory_depth(int area) {
    int depth=0;
    while (area>clips && depth<64) { ++depth; area=parent_area(area); }
    return depth;
}
inline std::string directory_id(int area) {
    auto i=remote.folders.find(area);
    return i==remote.folders.end() ? "" : i->second.id;
}
inline std::string human_size(long long bytes) {
    if (bytes<1024) return std::to_string(bytes)+" B";
    double size=double(bytes)/1024;
    for (auto unit:{"KB","MB","GB","TB"}) {
        if (size<1024 || std::string_view(unit)=="TB") return std::format("{:.1f} {}",size,unit);
        size/=1024;
    }
    return {};
}
inline std::string usage_text(float percent) {
    if (!remote.quota) return "空间用量暂不可用";
    const auto& q=*remote.quota;
    return human_size(percent==usage ? q.used_bytes : static_cast<long long>(percent/100.0*q.quota_bytes))
         + " / " + (q.quota_bytes>0 ? human_size(q.quota_bytes) : "不限");
}
inline std::string quota_details() { return usage_text(usage); }
inline std::string usage_percent(float percent) {
    return !remote.quota && percent==usage ? "—" : std::format("{:.1f}%",percent);
}
inline std::string demo_account_error(bool,const std::string&,const std::string&,const std::string&) { return {}; }
inline int open_action(int id) {
    if (is_directory(id)) return enter_folder;
    const auto& item=file(id);
    if (!item.remote.risk.empty()) return -1;
    const bool own=item.remote.public_owner.empty();
    switch(item.type.kind) {
    case station::FileKind::Pdf: return own || item.type.preview==station::ServerPreview::Pdf ? read_pdf : -1;
    case station::FileKind::Audio: return play_music;
    case station::FileKind::Video: return own || item.type.preview==station::ServerPreview::Video ? play_movie : -1;
    default: return -1;
    }
}
inline bool has_player(int id) { return !is_directory(id) && open_action(id)>=0; }
inline bool has_sample(int) { return false; }
inline bool automatic_art(int id,const Preferences& p) {
    const auto& item=file(id);
    if (!item.remote.risk.empty()) return false;
    if (item.type.kind==station::FileKind::Image && item.type.preview==station::ServerPreview::Image) return p.images;
    return remote.quota && remote.quota->thumbnails && item.type.thumbnail &&
        (item.type.kind==station::FileKind::Video ? p.video_frames : p.images);
}
inline bool tag_files(const std::string& account,int tag,const std::vector<std::string>& ids,bool add=true) {
    if (tag!=favorites) return orgcat::assign(tag,ids,add);
    auto next=remote.favorites;
    for (const auto& id:ids) {
        if (add) next.insert(id);
        else next.erase(id);
    }
    if (!save_favorites(account,next)) return false;
    remote.favorites=std::move(next);
    return true;
}
inline ImageSource cover(int) { return {}; }
inline ImageSource thumbnail(int) { return {}; }
