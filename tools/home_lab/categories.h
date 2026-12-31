#pragma once

#include "file_type.h"
#include "tag_store.h"
#include "virtual_list.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace orgcat {
enum Area { all=0, favorites=1, expiring=2 };
inline constexpr int clips=8;
inline constexpr std::array<int,4> fixed_rows{all,favorites,expiring,clips};
inline constexpr int fixed=int(fixed_rows.size());
inline constexpr float pitch=45.f, gap=3.f, fixed_height=fixed*pitch;
inline constexpr std::array<const char*,10> types{
    "文档","图片","视频","音乐","压缩包","代码","模型","字体","应用","其他"
};
inline int group(station::FileKind kind) {
    using K=station::FileKind;
    switch (kind) {
    case K::Pdf: case K::Document: case K::Text: return 0;
    case K::Image: return 1;
    case K::Video: return 2;
    case K::Audio: return 3;
    case K::Archive: return 4;
    case K::Code: return 5;
    case K::Model: return 6;
    case K::Font: return 7;
    case K::Executable: return 8;
    default: return 9;
    }
}

// The fixed entries never enter the sortable viewport. All other IDs are
// stable across renames, reorderings and logins.
struct Category {
    std::string name;
    int index=-1, mask=0;
    std::vector<std::string> extensions;
    int icon=-1;
    std::set<std::string> files;
};
struct Catalog {
    std::vector<int> order{fixed_rows.begin(),fixed_rows.end()};
    std::unordered_map<int,Category> rules{
        {all,{"全部文件",0}},{favorites,{"我的收藏",1}},{expiring,{"即将到期",2}},{clips,{"剪切板",3}}
    };
    int next=-2;
    void reindex(int first) {
        for (int i=first;i<int(order.size());++i) rules.at(order[i]).index=i;
    }
};
inline thread_local Catalog catalog;
// Only the signed-in desktop installs a writer. Offline fixtures never
// acquire a storage key or access another account's labels.
inline thread_local std::function<bool(const Catalog&)> writer;
inline thread_local bool write_failed=false;
inline bool persist() {
    try { write_failed=writer && !writer(catalog); }
    catch (const std::exception&) { write_failed=true; }
    return !write_failed;
}
inline int index(int id) {
    const auto it=catalog.rules.find(id);
    return it==catalog.rules.end() ? -1 : it->second.index;
}
// Observe the workspace revision in JMN expressions.
inline const std::vector<int>& rows(int) { return catalog.order; }
inline bool contains(int id) { return catalog.rules.contains(id); }
inline int icon(int id,int=0) { return contains(id) ? catalog.rules.at(id).icon : -1; }
inline bool manual(int id) {
    const auto it=catalog.rules.find(id);
    return id < -1 && it!=catalog.rules.end() && !it->second.mask && it->second.extensions.empty();
}
inline std::string title(int id,int=0) {
    const auto it=catalog.rules.find(id);
    return it==catalog.rules.end() ? "" : it->second.name;
}
inline bool accepts(int id) { return id==favorites || manual(id); }
inline int hit(float y);
inline int target_at(float y,int /*revision*/=0) {
    const int id=hit(y);
    return accepts(id) ? id : -1;
}
inline bool matches(int id,const station::FileType& type,const std::string& file_id,bool favorite,bool soon) {
    if (id==all) return true;
    if (id==favorites) return favorite;
    if (id==expiring) return soon;
    if (id==clips) return false;
    const auto it=catalog.rules.find(id);
    if (it==catalog.rules.end()) return false;
    const auto& rule=it->second;
    if (rule.mask) return (rule.mask & (1<<group(type.kind)))!=0;
    if (rule.extensions.empty()) return rule.files.contains(file_id);
    return std::binary_search(rule.extensions.begin(),rule.extensions.end(),type.extension);
}
inline bool matches(int id,const std::string& name,bool favorite,bool soon) {
    return matches(id,station::classify_file(name),{},favorite,soon);
}
inline bool assign(int id,const std::vector<std::string>& files,bool add=true) {
    if (!manual(id)) return false;
    auto& members=catalog.rules.at(id).files;
    std::vector<std::string> edits;
    for (const auto& file:files) {
        if (file.empty()) continue;
        if (add ? members.insert(file).second : members.erase(file)!=0) edits.push_back(file);
    }
    if (edits.empty() || persist()) return true;
    for (const auto& file:edits) {
        if (add) members.erase(file);
        else members.insert(file);
    }
    return false;
}

// "All files" has no stored membership. Publish both membership edits in
// one profile write, including when a file is already in the destination.
inline bool move_files(int from,int to,const std::vector<std::string>& files) {
    if (from==to || (from!=all && !manual(from)) || (to!=all && !manual(to))) return false;
    auto* source=from==all ? nullptr : &catalog.rules.at(from).files;
    auto* dest=to==all ? nullptr : &catalog.rules.at(to).files;
    std::set<std::string> before_source, before_dest;
    if (source) before_source=*source;
    if (dest) before_dest=*dest;
    bool changed=false;
    for (const auto& file:files) {
        if (file.empty()) continue;
        if (source && source->erase(file)) changed=true;
        if (dest && dest->insert(file).second) changed=true;
    }
    if (!changed || persist()) return true;
    if (source) source->swap(before_source);
    if (dest) dest->swap(before_dest);
    return false;
}

// Count files once, independently of the number of automatic labels.
struct Counts {
    std::unordered_map<int,int> areas;
    std::array<int,types.size()> groups{};
    std::unordered_map<std::string,int> extensions;
};
inline thread_local Counts counts;
inline void clear_counts() { counts={}; }
inline void count_file(const station::FileType& type,bool favorite,bool soon) {
    ++counts.areas[all];
    if (favorite) ++counts.areas[favorites];
    if (soon) ++counts.areas[expiring];
    ++counts.groups[group(type.kind)];
    if (!type.extension.empty()) ++counts.extensions[type.extension];
}
inline void count_file(const std::string& name,bool favorite,bool soon) {
    count_file(station::classify_file(name),favorite,soon);
}
inline int count(int id,int=0) {
    if (id==clips || !contains(id)) return 0;
    const auto& rule=catalog.rules.at(id);
    if (!rule.mask && rule.extensions.empty()) {
        const auto it=counts.areas.find(id);
        return it==counts.areas.end() ? 0 : it->second;
    }
    int n=0;
    if (rule.mask) {
        for (int i=0;i<int(types.size());++i) if (rule.mask&(1<<i)) n+=counts.groups[i];
    } else for (const auto& ext:rule.extensions) {
        const auto it=counts.extensions.find(ext);
        if (it!=counts.extensions.end()) n+=it->second;
    }
    return n;
}
inline bool remove(int id) {
    const int from=index(id);
    if (from<fixed) return false;
    catalog.order.erase(catalog.order.begin()+from);
    auto old=catalog.rules.extract(id);
    catalog.reindex(from);
    if (!persist()) {
        catalog.rules.insert(std::move(old));
        catalog.order.insert(catalog.order.begin()+from,id);
        catalog.reindex(from);
        return false;
    }
    counts.areas.erase(id);
    return true;
}
inline bool move(int id,int target) {
    const int from=index(id);
    if (from<fixed || target<fixed || target>=int(catalog.order.size()) || from==target) return false;
    auto& order=catalog.order;
    order.erase(order.begin()+from);
    order.insert(order.begin()+target,id);
    catalog.reindex(std::min(from,target));
    if (!persist()) {
        order.erase(order.begin()+target);
        order.insert(order.begin()+from,id);
        catalog.reindex(std::min(from,target));
        return false;
    }
    return true;
}
inline std::string extension_text(int id) {
    std::string result;
    if (contains(id)) for (const auto& ext:catalog.rules.at(id).extensions) {
        if (!result.empty()) result+=", ";
        result+=ext;
    }
    return result;
}
inline int type_mask(int id) { return contains(id) ? catalog.rules.at(id).mask : 0; }
inline std::string hint(int id,int revision) {
    auto detail=extension_text(id);
    const auto mask=type_mask(id);
    for (int i=0;i<int(types.size());++i) if (mask&(1<<i)) {
        if (!detail.empty()) detail+="、";
        detail+=types[i];
    }
    return detail.empty() ? title(id,revision) : title(id)+" · "+detail;
}
inline std::string prepare_name(int id,std::string& name) {
    if (id!=0 && index(id)<fixed) return "无法编辑此标签";
    for (auto pos=name.find("　");pos!=name.npos;pos=name.find("　",pos+1)) name.replace(pos,3," ");
    name.erase(0,name.find_first_not_of(" \t\r\n"));
    name.erase(name.find_last_not_of(" \t\r\n")+1);
    if (name.empty()) return "请填写标签名称";
    if (!tag_text::valid_name(name)) return "标签名称最多 "+std::to_string(name_limit)+" 个字符，不能包含控制字符";
    // A label created before the clipboard shortcut may already have its name.
    // Keep its ID and let the owner edit its rules or choose a different name.
    if (id && name==catalog.rules.at(id).name) return {};
    const auto key=lower(name);
    for (const auto& [other,rule]:catalog.rules)
        if ((!id || other!=id) && lower(rule.name)==key) return "已有同名标签，请换一个名称";
    return {};
}
inline std::string rename(int id,const std::string& name) {
    if (index(id)<fixed) return "无法重命名此标签";
    auto next=name;
    if (auto error=prepare_name(id,next); !error.empty()) return error;
    auto& current=catalog.rules.at(id).name;
    if (current==next) return {};
    current.swap(next);
    if (!persist()) {
        current.swap(next);
        return "标签保存失败，请检查本机存储";
    }
    return {};
}
inline std::string save(int id,std::string name,std::string input,int mask=0,int symbol=-1) {
    if (symbol < -1 || symbol > 6) return "请选择有效的标签图标";
    if (auto error=prepare_name(id,name); !error.empty()) return error;
    if (mask<0 || mask>=(1<<types.size()) || (mask && !input.empty())) return "请选择一种筛选方式";
    if (tag_text::characters(input)>tag_text::extensions_limit) return "扩展名列表最多 512 个字符";
    for (const std::string_view sep:{"，","；","、","　"}) {
        size_t pos=0;
        while ((pos=input.find(sep,pos))!=input.npos) input.replace(pos++,sep.size()," ");
    }
    constexpr std::string_view delimiters=",; \t\n\r";
    std::vector<std::string> exts;
    for (auto i=input.find_first_not_of(delimiters);i!=input.npos;) {
        const auto end=input.find_first_of(delimiters,i);
        auto ext=lower(input.substr(i,end-i));
        if (ext.starts_with('.')) ext.erase(0,1);
        if (!tag_text::valid_extension(ext))
            return "请用单个扩展名，例如 pdf、png、zip";
        exts.push_back(std::move(ext));
        i=input.find_first_not_of(delimiters,end);
    }
    if (!input.empty() && exts.empty()) return "请至少填写一个扩展名";
    std::sort(exts.begin(),exts.end());
    exts.erase(std::unique(exts.begin(),exts.end()),exts.end());
    if (!tag_text::fits_editor(exts)) return "扩展名列表含分隔符最多 512 个字符";
    const bool adding=id==0;
    if (adding) {
        if(catalog.next<=-100000000) return "标签数量已达上限";
        id=catalog.next--;
        catalog.rules[id].index=int(catalog.order.size());
        catalog.order.push_back(id);
    }
    auto& rule=catalog.rules.at(id);
    const int old_icon=rule.icon, old_mask=rule.mask;
    auto old_name=std::move(rule.name);
    auto old_exts=std::move(rule.extensions);
    rule.name=std::move(name);
    rule.extensions=std::move(exts);
    rule.mask=mask;
    rule.icon=symbol;
    if (!persist()) {
        if (adding) {
            catalog.order.pop_back();
            catalog.rules.erase(id);
            ++catalog.next;
        } else {
            rule.name=std::move(old_name);
            rule.extensions=std::move(old_exts);
            rule.mask=old_mask;
            rule.icon=old_icon;
        }
        return "标签保存失败，请检查本机存储";
    }
    return {};
}

// OLE and internal file drags share the same fixed rows and scroll geometry.
inline thread_local float offset_y=0, view_height=0;
inline bool viewport(float y,float height) {
    const bool changed=y!=offset_y || height!=view_height;
    offset_y=y;
    view_height=height;
    return changed;
}
// The compact sheet and the sidebar have independent scroll offsets.
// Resolve a custom row in viewport coordinates, excluding gaps and the + slot.
inline int custom_hit(float y,float offset) {
    if (y<0) return -1;
    const auto pos=y+offset;
    const int row=int(pos/pitch);
    if (pos<0 || pos-row*pitch>=pitch-gap || row+fixed>=int(catalog.order.size())) return -1;
    return catalog.order[row+fixed];
}
inline int hit(float y) {
    if (y<0 || (view_height>0 && y>=fixed_height+view_height)) return -1;
    if (y>=fixed_height) return custom_hit(y-fixed_height,offset_y);
    const int row=int(y/pitch);
    return y-row*pitch>=pitch-gap ? -1 : fixed_rows[row];
}
inline float auto_scroll(float offset,float y,float height) {
    const float delta=y<24.f ? -7.f : y>height-24.f ? 7.f : 0.f;
    const float extent=(int(catalog.order.size())-fixed+1)*pitch;
    return std::clamp(offset+delta,0.f,std::max(0.f,extent-height));
}

// Capture the viewport, not the source row. The source may be recycled while
// the pointer is stationary at the edge of a long user list.
struct Drag {
    int id=-1, source=-1;
    float start=0, cursor=0, grab=0;
    bool moving=false;
    bool operator==(const Drag&) const = default;
    void begin(float y,float offset) {
        *this={};
        id=custom_hit(y,offset);
        if (id==-1) return;
        source=index(id);
        grab=y+offset-(source-fixed)*pitch;
        cursor=start=y;
    }
    void update(float y) {
        if (source<0) return;
        cursor=y;
        moving=moving || std::abs(start-y)>5;
    }
    float top(float offset,float height) const {
        // The plus slot and the empty space below it are not sort positions.
        const float end=(int(catalog.order.size())-fixed)*pitch-offset;
        return std::clamp(cursor-grab,0.f,std::max(0.f,std::min(end,height)-pitch));
    }
    int target(float offset,float height) const {
        if (!moving || index(id)<fixed) return source;
        return std::clamp(fixed+int(std::round((offset+top(offset,height))/pitch)),fixed,int(catalog.order.size())-1);
    }
    float shift(int row_id,int to) const {
        const int pos=index(row_id);
        if (pos>source && pos<=to) return -pitch;
        if (pos<source && pos>=to) return pitch;
        return 0.f;
    }
    float scroll(float offset,float height,float aim) const {
        if (moving) return auto_scroll(offset,cursor,height);
        if (aim<fixed_height || aim>=fixed_height+height) return offset;
        const float y=aim-fixed_height;
        if (y+offset>=(int(catalog.order.size())-fixed)*pitch) return offset;
        return auto_scroll(offset,y,height);
    }
};
inline relay::ListBand band(int revision,float y,float height) {
    auto b=relay::list_band(int(rows(revision).size())-fixed,pitch,0,0,{},y,height);
    b.first+=fixed;
    b.end+=fixed;
    b.extent+=pitch; // One empty plus slot after the last user tag.
    return b;
}
inline float reveal(int id,float height,float offset) {
    const int i=index(id)-fixed;
    if (i<0) return offset;
    const float top=i*pitch;
    return std::clamp(offset,std::min(top,std::max(0.f,top+pitch-height)),top);
}
} // namespace orgcat
