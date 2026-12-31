#include "catalog.h"
#include "tide.h"
#include "svg_icon.h"
#include "public_platform.h"
#include <lunasvg.h>
#include <plutovg.h>
#include <fstream>
#include <iterator>

namespace covers {
namespace {
using Pixels = std::vector<std::uint8_t>;

std::vector<char> bytes(const wchar_t* name) {
    std::ifstream input(ship_platform::executable_dir()/name, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), {}};
}

// Preserve both the sail and the setting sun in the square crop.
album::Artwork illustration(int index) {
    if (index == 1) return {768,tide(768)};
    lunasvg::Bitmap bitmap;
    if (index == 0) {
        const auto png = bytes(L"dusk-poster.png");
        if (!png.empty())
            bitmap = lunasvg::Bitmap(plutovg_surface_load_from_image_data(png.data(),int(png.size())));
    } else {
        const auto svg = bytes(L"orbit.svg");
        if (!svg.empty())
            if (auto doc = lunasvg::Document::loadFromData(svg.data(),svg.size()))
                bitmap = doc->renderToBitmap(768,768);
    }
    if (bitmap.isNull()) return {768,tide(768)};
    bitmap.convertToRGBA();
    const int side = std::min(bitmap.width(),bitmap.height());
    const int offset = (bitmap.width()-side)*62/100;
    Pixels result(4*side*side);
    for (int y=0;y<side;y++)
        std::copy_n(bitmap.data()+y*bitmap.stride()+4*offset,4*side,result.data()+4*y*side);
    return {side,std::move(result)};
}

ImageSource ambient(int index) {
    // A dim diffuse reflection, tinted independently on the two sides.
    static constexpr int tones[3][2][3] = {
        {{145,64,66},{41,53,127}}, {{9,99,97},{42,77,107}}, {{108,32,134},{152,60,42}}};
    constexpr int width=540,height=400;
    Pixels pixels(4*width*height);
    unsigned seed=37;
    for (int y=0;y<height;y++) for (int x=0;x<width;x++) {
        const float u=x/float(width), v=y/float(height);
        const auto glow = [=](float cx,float cy) {
            return std::exp(-((u-cx)*(u-cx)*7.f+(v-cy)*(v-cy)*6.f));
        };
        const float left=.88f*glow(.34f,.31f), right=.8f*glow(.68f,.55f);
        const int base[] = {12,16,35};
        const int p=4*(y*width+x);
        seed=seed*1664525u+1013904223u;
        for (int c=0;c<3;c++)
            pixels[p+c]=std::uint8_t(base[c]+left*tones[index][0][c]+right*tones[index][1][c]+int(seed>>30)-1);
        pixels[p+3]=255;
    }
    return ImageSource::rgba8(width,height,pixels);
}
} // namespace

const album::Artwork& art(int index) {
    static const std::array items{illustration(0), illustration(1), illustration(2)};
    return items.at(index);
}

const ImageSource& light(int index) {
    static const std::array items{ambient(0),ambient(1),ambient(2)};
    return items.at(index);
}

#define COVER_ICON(color,path) station::icons::from_svg(\
    "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24' fill='none' stroke='" color \
    "' stroke-width='1.7' stroke-linecap='round' stroke-linejoin='round'>" path "</svg>")
#define COVER_SET(color) std::array{ \
    COVER_ICON(color, "<rect x='5' y='2.8' width='14' height='13' rx='3'/><path d='M5 18.4C-.4 21.9 24.4 21.9 19 18.4'/>"), \
    COVER_ICON(color, "<circle cx='12' cy='12' r='9.5'/><circle cx='12' cy='12' r='3.1'/><path d='M5.6 11A6.3 6.3 0 0 1 11 5.6M18.4 13A6.3 6.3 0 0 1 13 18.4'/>"), \
    COVER_ICON(color, "<path d='M11 2.7a2 2 0 0 1 2 0l7.6 4.4v9.8L13 21.3a2 2 0 0 1-2 0l-7.6-4.4V7.1ZM3.4 7.1l8.6 5 8.6-5M12 12.1v9.3'/>"), \
    COVER_ICON(color, "<rect x='3' y='3' width='18' height='18' rx='4'/><circle cx='9' cy='8.5' r='1.6'/><path d='m3.5 17 4-4 3 3 5.5-6 5 5.5'/>"), \
    COVER_ICON(color, "<rect x='2' y='4' width='20' height='16' rx='3'/><path d='M11 4v16m3-10h5m-5 4h3'/>"), \
    COVER_ICON(color, "<path d='M4 6h16M4 11h9m-9 5h5m10-6v7m0-7 2 1.5'/><ellipse cx='16.3' cy='17.4' rx='2.7' ry='2.2'/>") }
const ImageSource& symbol(int mode,bool dark) {
    static const auto paper = COVER_SET("#F6F7FF");
    static const auto ink = COVER_SET("#11162B");
    return (dark ? ink : paper).at(mode);
}
#undef COVER_SET
#undef COVER_ICON
} // namespace covers
