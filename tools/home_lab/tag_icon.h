#pragma once
#include "svg_icon.h"

namespace org {
#define RELAY_TAG_IMAGE(stroke,path) station::icons::from_svg( \
    "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24' fill='none' stroke='" stroke "' " \
    "stroke-width='1.6' stroke-linecap='round' stroke-linejoin='round'>" path "</svg>")
#define RELAY_TAG_ICON(name,path) \
    inline const station::SvgIcon& name(bool day) { \
        static const station::SvgIcon dark{{},RELAY_TAG_IMAGE("#11162B",path)}; \
        static const station::SvgIcon light{{},RELAY_TAG_IMAGE("#E5E9FF",path)}; \
        return day ? dark : light; \
    }
RELAY_TAG_ICON(tag_icon,
    "<path d='M4 3.5h7a2 2 0 0 1 1.4.6l8.2 8.2a1.7 1.7 0 0 1 0 2.4l-5.9 5.9a1.7 1.7 0 0 1-2.4 0l-8.2-8.2A2 2 0 0 1 3.5 11V4a.5.5 0 0 1 .5-.5Z'/><circle cx='8.2' cy='8.2' r='1.4'/>")
RELAY_TAG_ICON(add_tag_icon,"<path d='M12 4v16M4 12h16'/>")
RELAY_TAG_ICON(edit_tag_icon,"<path d='m15.5 4.5 4 4M3 21l1-5L16.5 3.5a2.8 2.8 0 0 1 4 4L8 20Z'/>")
RELAY_TAG_ICON(tag_folder,
    "<path d='M2.5 7a2.5 2.5 0 0 1 2.5-2.5h5l2.5 3H19A2.5 2.5 0 0 1 21.5 10v7A2.5 2.5 0 0 1 19 19.5H5A2.5 2.5 0 0 1 2.5 17ZM3 10h18'/>")
RELAY_TAG_ICON(tag_text,
    "<path d='M14 2.5H6.5a2 2 0 0 0-2 2v15a2 2 0 0 0 2 2h11a2 2 0 0 0 2-2V8L14 2.5ZM14 3v5h5M8 12h8m-8 4h6'/>")
RELAY_TAG_ICON(tag_music,
    "<path d='M8.5 17.8V6l11-2.7V15M8.5 9.8l11-2.7'/>"
    "<ellipse cx='5.6' cy='18.1' rx='2.9' ry='2.4'/><ellipse cx='16.6' cy='15.4' rx='2.9' ry='2.4'/>")
RELAY_TAG_ICON(tag_video,
    "<rect x='2.5' y='4.5' width='19' height='15' rx='3'/><path d='m10 8.5 5.6 3.5-5.6 3.5Z'/>")
RELAY_TAG_ICON(tag_pdf,
    "<path d='M5 10V4.5a2 2 0 0 1 2-2h7.5L20 8v2m-5.5-7v5h5M5 20a2 2 0 0 0 2 1.5h11a2 2 0 0 0 2-1.5'/>"
    "<path stroke-width='1.45' d='M3.5 17.5V12h2.2a1.6 1.6 0 0 1 0 3.2H3.5m6.4-3.2h1.4a2.75 2.75 0 0 1 0 5.5H9.9Zm7 5.5V12h3.6m-3.6 2.8h2.8'/>")
RELAY_TAG_ICON(tag_picture,
    "<rect x='2.5' y='3.5' width='19' height='17' rx='3'/><circle cx='8' cy='9' r='1.8'/>"
    "<path d='m3 17 4.2-3.9 3.3 3.1 5.8-6.3 5 5.6'/>")
RELAY_TAG_ICON(tag_model,
    "<path d='m12 2 9 5v10l-9 5-9-5V7Zm0 20V12m-9-5 9 5 9-5M7.5 4.5l9 5'/>")
#undef RELAY_TAG_ICON
#undef RELAY_TAG_IMAGE

inline const station::SvgIcon& tag_symbol(int icon,bool day) {
    switch (icon) {
    case 0: return tag_folder(day);
    case 1: return tag_text(day);
    case 2: return tag_music(day);
    case 3: return tag_video(day);
    case 4: return tag_pdf(day);
    case 5: return tag_picture(day);
    case 6: return tag_model(day);
    default: return tag_icon(day);
    }
}
inline const char* tag_symbol_label(int icon) {
    static constexpr const char* labels[]{"文件夹","文本","音乐","视频","PDF","图片","模型"};
    return icon>=0 && icon<7 ? labels[icon] : "默认标签";
}
} // namespace org
