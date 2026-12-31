// Included by catalog.h inside namespace lab. The public endpoint is a flat,
// read-only collection. Its slots never enter the private "present" index.
inline void install_public(Library& s,const std::vector<fs_api::FileEntry>& entries) {
    const auto now=std::time(nullptr);
    auto next=std::make_shared<Publishers>();
    for (const auto& [_,person]:s.publishers->users)
        for (int slot:person.files) remote.items[slot].published_now=false;
    for (const auto& entry:entries) {
        if ((!entry.anonymous && entry.public_owner.empty()) || entry.id.empty()) continue;
        // Named publishers always have a non-empty account. Keep the shared
        // anonymous group separate even from a real account called 匿名用户.
        const auto owner=entry.anonymous ? std::string{} : entry.public_owner;
        const auto [it,added]=remote.public_slots.try_emplace(std::pair{owner,entry.id},int(remote.items.size()));
        if (added) append_slot(s);
        const int id=it->second;
        auto& item=remote.items[id];
        if (item.published_now) continue;
        item.published_now=true;
        item.remote=entry;
        if (entry.anonymous) item.remote.public_owner=fs_api::anonymous_publisher;
        item.name=entry.name;
        item.size=entry.size_text;
        item.size_bytes=entry.size_bytes;
        item.content_type=entry.content_type;
        item.type=entry.type;
        item.time=local_date(entry.published_at);
        item.illustration=item.type.preview==station::ServerPreview::Image ? id : -1;
        s.remaining[id]=entry.expires_at ? int(std::clamp((entry.expires_at-now+86399)/86400,1LL,999999LL)) : 0;
        const int key=remote.publisher_keys.try_emplace(owner,int(remote.publisher_keys.size())+1).first->second;
        if (!next->users.contains(key)) {
            auto user=make_publisher(item.remote.public_owner,int(next->order.size()));
            user.anonymous=entry.anonymous;
            next->users.emplace(key,std::move(user));
            next->order.push_back(key);
        }
        next->users.at(key).files.push_back(id);
    }
    s.public_loading=s.public_failed=false;
    s.publishers=next;
    if (!next->users.contains(s.publisher)) {
        const bool lost_publisher=s.publisher!=0;
        s.publisher=next->order.empty() ? 0 : next->order.front();
        if (s.in_public) {
            s.set_multi(false);
            // Preserve a query entered while the very first page was loading.
            if (lost_publisher) s.query.clear();
            s.result_page=0;
            s.last_viewed=-1;
        } else {
            s.other_space=SpacePosition{};
        }
    }
    ++s.revision;
    if (!s.in_public) return;
    if (s.modal==details && !s.available(s.target)) s.modal=none;
    if (s.preview && !s.can_preview(s.selected)) {
        s.preview=s.revealed=s.immersive=s.closing=false;
        s.previous=-1;
        ++s.nav_request;
    }
    s.refresh();
}

enum class Publication { invalid, ask, named, anonymous, withdraw };

inline Publication plan_publication(const Library& s,int action,int id) {
    const bool choice=action==publish_named || action==publish_anonymously;
    if (s.modal==none) {
        if (choice || s.preview || !s.on_page(id) || s.drag_count(id)!=1) return Publication::invalid;
    } else if (s.in_public || s.target!=id || s.modal!=(choice ? confirm_publish : details)) {
        return Publication::invalid;
    }
    if (action==withdraw_public)
        return s.withdrawal_slot(id)>=0 ? Publication::withdraw : Publication::invalid;
    if (s.in_public || !s.matches(id,all_files) || s.public_files[id]) return Publication::invalid;
    if (choice) return action==publish_anonymously ? Publication::anonymous : Publication::named;
    if (action!=publish) return Publication::invalid;
    switch (s.prefs.publish_identity) {
    case 0: return Publication::anonymous;
    case 1: return Publication::named;
    default: return Publication::ask;
    }
}

inline void swap_space(Library& s) {
    auto& b=s.other_space;
    using std::swap;
    swap(s.area,b.area);
    swap(s.result_page,b.page);
    swap(s.query,b.query);
    swap(s.order,b.order);
    swap(s.reverse,b.reverse);
    swap(s.selected,b.selected);
    swap(s.last_viewed,b.last);
    swap(s.marks,b.marks);
    swap(s.mark_anchor,b.anchor);
    swap(s.marked_folders,b.folders);
    swap(s.multi_select,b.multi);
    s.in_public=!s.in_public;
    if (s.in_public) s.area=published;
    else if (subfolder(s.area) && !remote.folders.contains(s.area)) {
        s.area=all_files;
        s.trail.clear();
        s.query.clear();
        s.set_multi(false);
        s.result_page=0;
    }
    s.tag_aim=-1.f;
    s.target=0;
    s.quick_return=s.previous=-1;
    s.revealed=s.immersive=false;
    ++s.nav_request;
    s.refresh();
}

inline void choose_publisher(Library& s,int key) {
    if (!s.in_public || !s.publishers->users.contains(key) || s.preview ||
        (s.modal!=none && s.modal!=navigation)) return;
    s.modal=none;
    if (s.publisher==key) return;
    s.publisher=key;
    s.set_multi(false);
    s.result_page=0;
    s.query.clear();
    s.quick_return=s.last_viewed=s.previous=-1;
    s.target=0;
    ++s.nav_request;
    s.refresh();
}
