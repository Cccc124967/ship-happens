#include "reader.h"
#include <plutovg.h>
#include <array>
namespace relaypdf {
#define PDF_ICON(c,d) station::icons::from_svg("<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24' fill='none' stroke='" c "' stroke-width='1.85' stroke-linejoin='round' stroke-linecap='round'><path d='" d "'/></svg>")
#define PDF_PAIR(d) std::array{PDF_ICON("#fbfcff",d), PDF_ICON("#0e1328",d)}
const Image& glyph(int id,bool dark){
    static const std::array paths{
        PDF_PAIR("M5 12V6a1.6 1.6 0 0 1 3.2 0v5V3.8a1.6 1.6 0 0 1 3.2 0V11 4.7a1.6 1.6 0 0 1 3.2 0V11 7a1.6 1.6 0 0 1 3.2 0v8a7 7 0 0 1-13 3L2 13q0-3 3-1l2 2"),
        PDF_PAIR("M5 5h14q2 0 2 2v10q0 2-2 2H5q-2 0-2-2V7q0-2 2-2Z"),
        PDF_PAIR("M21 12a9 7 0 1 1-18 0 9 7 0 1 1 18 0Z"),
        PDF_PAIR("M5 19 19 5M8 5h11v11"),
        PDF_PAIR("M4 8V5h16v3m-8-3v14m-4 0h8"),
        PDF_PAIR("M9 5l-6 6 6 6M4 11h10q7 0 7 8"),
        PDF_PAIR("M5 15l7-7 7 7"),
        PDF_PAIR("M5 9l7 7 7-7"),
        PDF_PAIR("M5 12h14"),
        PDF_PAIR("M5 12h14M12 5v14"),
        PDF_PAIR("M3 5v14M21 5v14M6 12h12M9 9l-3 3 3 3M15 9l3 3-3 3"),
        PDF_PAIR("M3 18V6q0-2 2-2h5l3 3h6q2 0 2 2M3 19l3-8h16l-3 8H3Z"),
        PDF_PAIR("M5 3h11l5 5v11q0 2-2 2H5q-2 0-2-2V5q0-2 2-2ZM8 3v6h8V3M8 21v-8h8v8"),
        PDF_PAIR("M4 5q0-2 2-2h9l5 5v3M8 3v5h7V3M4 5v14q0 2 2 2h4M12 20l1-4 6-6 3 3-6 6Z"),
        PDF_PAIR("M14 5l-7 7 7 7"),
        PDF_PAIR("M4 9V4h5m6 0h5v5M4 15v5h5m6 0h5v-5"),
        PDF_PAIR("M4 9h5V4m6 0v5h5M4 15h5v5m6 0v-5h5"),
        PDF_PAIR("M5 12h14"),
        PDF_PAIR("M5 5l14 14M19 5 5 19")
    };
    static_assert(paths.size()==close+1);
    return paths.at(id).at(dark?1:0);
}
#undef PDF_PAIR
#undef PDF_ICON

Bounds Reader::preview() const {
    if(tool!=arrow)return {drag.left(),drag.top(),drag.width(),drag.height()};
    const auto line=arrow_path(drag.x,drag.y,drag.dx,drag.dy,stroke());
    float l=drag.x,t=drag.y,r=l,b=t;
    for(const auto& p:line){
        l=std::min(l,p.x);r=std::max(r,p.x);
        t=std::min(t,p.y);b=std::max(b,p.y);
    }
    // Include both wings and the round line caps even on a horizontal arrow.
    const float pad=stroke()*.5f+1;
    return {l-pad,t-pad,r-l+2*pad,b-t+2*pad};
}

// A drag preview lives in its own clipped bitmap. The committed annotation
// is drawn by PDFium so it has the same appearance as the saved document.
Image outline(const Reader& reader) {
    const auto bounds=reader.preview();
    const float w=bounds.w,h=bounds.h,stroke=reader.stroke();
    if(w<1 || h<1)return {};
    const auto scale=std::min(1.5f,1500.f/std::max(w,h));
    int x=std::max(1,int(w*scale)),y=std::max(1,int(h*scale));
    auto* surface=plutovg_surface_create(x,y);
    if(!surface)return {};
    auto* ctx=plutovg_canvas_create(surface);
    if(!ctx){plutovg_surface_destroy(surface);return {};}
    float pen=std::min(stroke*scale,float(std::min(x,y)));
    // The native buffer is BGRA, ImageSource expects RGBA.
    const auto ink=ink_color(reader.ink);
    plutovg_canvas_set_rgba(ctx,ink.b/255.f,ink.g/255.f,ink.r/255.f,1);
    plutovg_canvas_set_line_width(ctx,pen);
    if(reader.tool==arrow){
        const auto& d=reader.drag;
        const auto line=arrow_path(d.x,d.y,d.dx,d.dy,stroke);
        plutovg_canvas_set_line_cap(ctx,PLUTOVG_LINE_CAP_ROUND);
        plutovg_canvas_set_line_join(ctx,PLUTOVG_LINE_JOIN_ROUND);
        auto point=[&](int i,bool move){
            const auto p=line[i];
            const float px=(p.x-bounds.x)*x/w,py=(p.y-bounds.y)*y/h;
            if(move)plutovg_canvas_move_to(ctx,px,py);
            else plutovg_canvas_line_to(ctx,px,py);
        };
        point(0,true);point(1,false);
        point(2,true);point(1,false);point(3,false);
    }else if(reader.tool==oval)plutovg_canvas_ellipse(ctx,x*.5f,y*.5f,(x-pen)*.5f,(y-pen)*.5f);
    else plutovg_canvas_rect(ctx,pen*.5f,pen*.5f,x-pen,y-pen);
    plutovg_canvas_stroke(ctx);
    auto ptr=plutovg_surface_get_data(surface);
    const auto src=Image::rgba8(x,y,std::vector<unsigned char>(ptr,ptr+x*y*4));
    plutovg_canvas_destroy(ctx);
    plutovg_surface_destroy(surface);
    return src;
}
} // namespace relaypdf
