#pragma once
#include "page_motion.h"
#include "window_chrome.h"
#include <functional>
#include <memory>

namespace relaypdf {
inline constexpr float side_inset=16.f, top_inset=69.f;
struct WheelInput;
using WheelLink=std::shared_ptr<WheelInput>;
WheelLink listen(const jmn::dsl_runtime::WindowRef& ref,std::function<void(Wheel)> deliver);
void set_cross(const WheelLink& input,bool enabled);
} // namespace relaypdf
