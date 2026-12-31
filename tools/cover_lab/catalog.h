#pragma once
#include "album_cover.h"
#include <saya_window/saya_window.h>
#include <array>
#include <string>

namespace covers {
using saya::jmn::ImageSource;
const album::Artwork& art(int index);
const ImageSource& light(int index);
const ImageSource& symbol(int mode,bool dark);

inline std::string title(int id) {
    return id == 0 ? "暮色航线" : id == 1 ? "青潮" : "星环漫游";
}
inline std::string style(int id) {
    static constexpr std::array labels{"悬浮","黑胶","立体","封面","同屏","歌词"};
    return labels.at(id);
}
inline std::string tip(int id,bool playing) {
    if (id == album::depth) return "移动鼠标，改变光影与倾角";
    if (!playing) return "点击封面继续动效";
    return id == album::vinyl ? "暂停，感受唱片的惯性" : "移入封面，轻轻托起";
}
inline float edge(float w, float h) {
    return std::clamp(std::min((w-64.f)/1.8f,(h-204.f)/1.24f),160.f,680.f);
}
inline bool reduced() { return saya::Window::system_reduced_motion(); }
} // namespace covers
