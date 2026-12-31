#pragma once

#include "window_chrome.h"
#include <cstdint>

namespace lab {
// Bounds are in DIPs relative to the main window's client area.
void prepare_flight(const jmn::dsl_runtime::WindowRef& home, float x, float y, float width, float height);
void finish_flight();
void sync_player_pin();
void wake_home();
void land_at(const jmn::dsl_runtime::WindowRef& home, float x, float y, float width, float height);

// Initial Window options use DIPs relative to the work area of this display.
std::uint32_t flight_display();
float flight_x();
float flight_y();
float flight_width();
float flight_height();

// A fullscreen transition keeps the original native window and its media surface.
bool begin_fullscreen(const jmn::dsl_runtime::WindowRef& window, int duration_ms);
bool advance_fullscreen(const jmn::dsl_runtime::WindowRef& window);
void conceal_cursor(const jmn::dsl_runtime::WindowRef& window, bool hide);

// Called by the detached window's timer, until the requested flight completes.
bool fly_window(const jmn::dsl_runtime::WindowRef& player, bool returning, int duration_ms);
}
