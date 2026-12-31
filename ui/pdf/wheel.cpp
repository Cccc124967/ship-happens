#include "wheel.h"
#include <dsl/runtime/window_ref.h>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <utility>

namespace relaypdf {
namespace {
saya::CursorImage cross_cursor() {
    // Three source pixels per DIP keep both the black stroke and its white
    // outline one DIP wide. Saya scales the hotspot with the bitmap.
    constexpr int side=23*3, center=side/2;
    static const auto pixels=[] {
        std::array<std::uint8_t,side*side*4> rgba{};
        for(int y=0;y<side;++y)for(int x=0;x<side;++x) {
            const int dx=std::abs(x-center),dy=std::abs(y-center);
            if(dx>4 && dy>4)continue;
            const bool black=(dx<=1 && dy<=center-3) || (dy<=1 && dx<=center-3);
            const auto i=(y*side+x)*4;
            rgba[i]=rgba[i+1]=rgba[i+2]=black ? 0 : 255;
            rgba[i+3]=255;
        }
        return rgba;
    }();
    return {pixels.data(),pixels.size(),side,side,{center,center},23.f,23.f};
}
} // namespace

// Subscribe only for the lifetime of the active PDF canvas. The native
// wheel event preserves the actual modifiers, pointer and signed delta.
struct WheelInput {
    jmn::dsl_runtime::WindowRef window;
    std::function<void(Wheel)> deliver;
    saya::WindowEventSubscription subscription;
    bool owns_cross=false;

    ~WheelInput() { set_cross(false); }

    void set_cross(bool enabled) {
        if(!enabled && !owns_cross)return;
        auto* native=station::native_window(window);
        if(!native) {
            owns_cross=false;
            return;
        }
        // Custom cursors take precedence over JMN's node styles. Leave a
        // cursor installed by another view alone, including on teardown.
        if(enabled) {
            if(!native->has_custom_cursor())
                owns_cross=native->set_custom_cursor(cross_cursor());
        } else if(native->clear_custom_cursor()) {
            owns_cross=false;
        }
    }

    void scroll(const saya::WindowWheelScrolledEvent& e) {
        using Phase=saya::WindowScrollPhase;
        if(!std::isfinite(e.delta_y) || !e.delta_y ||
           e.phase==Phase::Cancel || e.phase==Phase::Momentum ||
           e.phase==Phase::MomentumBegin || e.phase==Phase::MomentumEnd)return;
        auto* native=station::native_window(window);
        if(!native || station::window_moving(window))return;
        const auto dpi=native->dpi_scale();
        if(dpi<=0)return;
        // This native event is outside JMN's pointer callbacks. A stationary
        // mouse must wake an idle reader even when no scroll widget handled it.
        station::request_frame(window);
        auto fn=deliver;
        fn({e.position.x/dpi-side_inset,e.position.y/dpi-top_inset,e.delta_y,
            saya::any(e.modifiers,saya::Modifiers::Control),e.precise,Clock::now()});
    }
};
WheelLink listen(const jmn::dsl_runtime::WindowRef& ref,std::function<void(Wheel)> deliver) {
    auto input=std::make_shared<WheelInput>();
    input->window=ref;
    input->deliver=std::move(deliver);
    if(auto* native=station::native_window(ref))
        input->subscription=native->subscribe(input.get(),&WheelInput::scroll);
    return input;
}
void set_cross(const WheelLink& input,bool enabled) {
    if(input)input->set_cross(enabled);
}
} // namespace relaypdf
