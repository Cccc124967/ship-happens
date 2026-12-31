#include "drag_cursor.h"
#include "relay_drag_icons.h"
#include <lunasvg.h>
#include <algorithm>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace station::home_drag {
namespace {
void add_count(lunasvg::Document& doc,int count) {
    // Leave both arrows unchanged. The file moves down to clear the upper
    // right corner. Keep the pill centered as it expands by one slot per digit.
    const std::string label=count>99 ? "99+" : std::to_string(count);
    const int width=17+8*(int(label.size())-1);
    doc.getElementById("file").setAttribute("transform","translate(1 14) scale(1.75)");
    auto badge=doc.getElementById("count");
    badge.setAttribute("display","inline");
    badge.setAttribute("transform","translate("+std::to_string(37-width/2)+" 1)");
    doc.getElementById("pill").setAttribute("width",std::to_string(width));
    for (size_t i=0;i<label.size();++i) {
        const auto glyph=doc.getElementById(label[i]=='+' ? "plus" : std::string("digit")+label[i]);
        doc.getElementById("slot"+std::to_string(i)).setAttribute("d",glyph.getAttribute("d"));
    }
}

HCURSOR create_cursor(const char* svg,int size,int count) {
    auto doc=lunasvg::Document::loadFromData(svg);
    if (!doc) return nullptr;
    if (count>1) add_count(*doc,count);
    const auto pixels=doc->renderToBitmap(size,size);
    if (pixels.isNull()) return nullptr;

    // Windows and LunaSVG both use premultiplied BGRA in little-endian
    // memory. A top-down DIB also preserves the exact SVG hotspot.
    BITMAPINFO format{};
    auto& header=format.bmiHeader;
    header.biSize=sizeof(header);
    header.biWidth=size;
    header.biHeight=-size;
    header.biPlanes=1;
    header.biBitCount=32;
    header.biCompression=BI_RGB;
    void* data=nullptr;
    std::vector<BYTE> mask(((size+15)/16)*2*size);
    ICONINFO icon{};
    icon.xHotspot=icon.yHotspot=MulDiv(2,size,56);
    icon.hbmColor=CreateDIBSection(nullptr,&format,DIB_RGB_COLORS,&data,nullptr,0);
    if (!icon.hbmColor) return nullptr;
    for (int row=0;row<size;++row)
        std::memcpy(static_cast<BYTE*>(data)+row*size*4,pixels.data()+row*pixels.stride(),size*4);
    icon.hbmMask=CreateBitmap(size,size,1,1,mask.data());
    auto cursor=icon.hbmMask ? reinterpret_cast<HCURSOR>(CreateIconIndirect(&icon)) : nullptr;
    DeleteObject(icon.hbmColor);
    if (icon.hbmMask) DeleteObject(icon.hbmMask);
    return cursor;
}

struct CachedCursor {
    int size=0;
    int count=1;
    HCURSOR handle=nullptr;
    ~CachedCursor() { if (handle) DestroyCursor(handle); }
};
} // namespace

HCURSOR file_cursor(FileKind kind,UINT dpi,int count,bool directory) {
    static thread_local std::map<FileKind,CachedCursor> cache;
    static thread_local CachedCursor folder;
    const auto svg=directory ? file_icons::folder_cursor : file_icons::cursor_svg(kind);
    if (!svg) return nullptr;
    const int size=std::clamp(MulDiv(56,dpi,96),40,224);
    count=std::clamp(count,1,100);
    auto& saved=directory ? folder : cache[kind];
    if (saved.size!=size || saved.count!=count) {
        auto cursor=create_cursor(svg,size,count);
        if (!cursor) return nullptr;
        if (saved.handle) {
            if (GetCursor()==saved.handle) SetCursor(cursor);
            DestroyCursor(saved.handle);
        }
        saved.handle=cursor;
        saved.size=size;
        saved.count=count;
    }
    return saved.handle;
}

} // namespace station::home_drag
