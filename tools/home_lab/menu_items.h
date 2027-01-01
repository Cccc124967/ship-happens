#pragma once

#include "catalog.h"
#include "tag_icon.h"

namespace lab {

// A fresh subtree owns the timers for one opening, even at the same anchor.
inline std::vector<int> menu_visits(bool visible, int serial) {
    return visible ? std::vector<int>{serial} : std::vector<int>{};
}

struct MenuItem {
    int action;
    std::string label;
    station::SvgIcon icon;
    bool enabled = true;
    float lift = 0;
    float tilt = 0;
    float grow = 1.17f;
    std::string shortcut;
    bool danger = false;
    bool operator==(const MenuItem&) const = default;
};
using MenuItems = std::vector<MenuItem>;

inline MenuItems tag_commands(bool daylight) {
    return {{rename_tag, "重命名", org::edit_tag_icon(daylight), true, -1, -12},
            {ask_delete_tag, "删除标签", glyph_trash(daylight), true, 0, 15, 1.17f, "", true}};
}

inline constexpr int folder_space=-2;
inline MenuItems file_commands(const Library& data, const MenuTarget& menu, bool daylight) {
    const bool busy=data.busy() || data.reading();
    if (data.in_public) {
        if (!data.on_page(menu.id)) return {};
        if (data.drag_count(menu.id)>1)
            return {{download,"下载所选",glyph_down(daylight),!busy,3}};
        MenuItems commands{{download,"下载文件",glyph_down(daylight),!busy,3}};
        if (image_source(menu.id))
            commands.push_back({copy_image,"复制图片",glyph_copy(daylight),!busy,-2,10,1.17f});
        if (data.withdrawal_slot(menu.id)>=0)
            commands.push_back({withdraw_public,"收回公开",glyph_back(daylight),!busy && !data.syncing});
        commands.push_back({info,"文件详情",glyph_details(daylight),true,0,0,1.24f});
        return commands;
    }
    const bool saved=menu.saved, tagged=orgcat::manual(data.area);
    const bool ready=!busy && !data.syncing;
    if (menu.id==folder_space) {
        return {{ask_upload,"上传文件",glyph_up(daylight),ready,-3},
                {panel,"新建文件夹",glyph_folder(daylight),ready,-1},
                {refresh_list,"刷新",glyph_reset(daylight),ready,0,-30}};
    }
    const auto move=MenuItem{ask_move,"移动至",glyph_folder(daylight),ready,-1};
    if (production && data.drag_count(menu.id)>1) {
        MenuItems group{{download,"下载所选",glyph_down(daylight),!busy,3}};
        if (!data.drag_has_folder(menu.id)) {
            group.push_back(move);
            if (tagged) group.push_back({untag,"移出标签",glyph_back(daylight),!busy});
        }
        return group;
    }
    if (is_directory(menu.id)) {
        return {{browse_folder,"进入文件夹",glyph_forward(daylight),true,-1},
                {download,"下载文件夹",glyph_down(daylight),!busy,3},
                {folder_details,"文件夹详情",glyph_details(daylight),true,0,0,1.24f}};
    }
    MenuItems commands{
        {download, "下载文件", glyph_down(daylight), !busy, 3},
        {share, "分享", glyph_link(daylight), !busy, 0, -20},
        {star, saved ? "取消收藏" : "收藏", saved ? glyph_saved(daylight) : glyph_star(daylight), true, -1, 22},
        {info, "文件详情", glyph_details(daylight), true, 0, 0, 1.24f},
        {ask_remove, "删除文件", glyph_trash(daylight), !busy, 0, 15, 1.17f, "", true}
    };
    if (production) {
        commands.insert(commands.begin()+1,move);
        if (data.matches(menu.id,all_files))
            commands.insert(commands.begin()+3,data.public_files[menu.id] ?
                MenuItem{withdraw_public,"收回公开",glyph_back(daylight),ready} :
                MenuItem{publish,"公开发布",glyph_world(daylight),ready,0,-18});
    }
    if (tagged) commands.insert(commands.end()-1,MenuItem{untag,"移出标签",glyph_back(daylight),!busy});
    if (image_source(menu.id))
        commands.insert(commands.begin()+1,MenuItem{copy_image,"复制图片",glyph_copy(daylight),!busy,-2,10,1.17f});
    return commands;
}

} // namespace lab
