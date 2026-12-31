#pragma once

#include "catalog.h"

namespace lab {

// A move only changes manual labels on this device. Capture both the
// selection and the stable IDs so a refresh can't repurpose a slot.
struct MovePlan {
    std::vector<int> selection, tags;
    std::vector<std::string> files;
    std::string title, account;
    int source=all_files;
};

inline const MovePlan& move_plan(const Library& s) {
    static const MovePlan empty;
    return s.move_plan ? *s.move_plan : empty;
}

inline std::shared_ptr<const MovePlan> plan_move(const Library& s,int target) {
    if (s.in_public || s.preview || s.loading || s.list_failed || (s.area<0 && !orgcat::contains(s.area))) return {};
    auto plan=std::make_shared<MovePlan>();
    plan->selection=s.drag_ids(target);
    if (plan->selection.empty()) return {};
    plan->account=s.prefs.account;
    plan->source=s.area;
    const bool from_tag=orgcat::manual(s.area);
    for (int id:plan->selection) {
        if (!s.matches(id,all_files) || file(id).remote.id.empty() || (from_tag && !s.matches(id,s.area))) return {};
        plan->files.push_back(file(id).remote.id);
    }
    plan->title=plan->selection.size()==1 ? file(target).name :
        "已选 "+std::to_string(plan->selection.size())+" 个文件";
    if (from_tag) plan->tags.push_back(all_files);
    for (int id:orgcat::catalog.order)
        if (id!=s.area && orgcat::manual(id)) plan->tags.push_back(id);
    return plan;
}

inline void move_selection(Library& s,int destination) {
    auto plan=std::move(s.move_plan);
    s.modal=none;
    const auto now=plan_move(s,s.target);
    if (!plan || !now || plan->source!=now->source || plan->account!=now->account ||
        plan->selection!=now->selection || plan->files!=now->files ||
        std::find(plan->tags.begin(),plan->tags.end(),destination)==plan->tags.end() ||
        std::find(now->tags.begin(),now->tags.end(),destination)==now->tags.end()) {
        s.announce("标签或所选文件已变化，请重新选择",true);
        return;
    }
    const bool from_tag=orgcat::manual(plan->source);
    if (!orgcat::move_files(from_tag ? plan->source : all_files,destination,plan->files)) {
        s.announce("无法保存标签，文件分类未改变",true);
        return;
    }
    s.set_multi(false);
    s.recount_tags();
    if (from_tag) s.refresh();
    const auto count=std::to_string(plan->files.size())+" 个文件已";
    s.announce(destination==all_files ? count+"移出「"+orgcat::title(plan->source)+"」" :
        count+(from_tag ? "移至「" : "加入「")+orgcat::title(destination)+"」");
}

inline std::string folder_contents(const Library& s,int slot) {
    int folders=0,files=0;
    for (int id=1;id<int(s.present.size());++id) {
        if (s.present[id] && file(id).folder==file(slot).directory) {
            if (is_directory(id)) ++folders;
            else ++files;
        }
    }
    return std::to_string(folders)+" 个文件夹，"+std::to_string(files)+" 个文件";
}

} // namespace lab

