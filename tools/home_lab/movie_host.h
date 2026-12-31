#pragma once

#include "catalog.h"
#include "console_settings.h"
#include "subtitle_input.h"
#include "window_flight.h"

namespace lab {
// The app owns the decoder. Mount the receiving surface before retiring the
// sender, in both directions, so the clock never depends on a window's lifetime.
enum MovieStage { stopped, local_movie, opening_window, taking_off, independent,
                  recalling, returning_movie, landed };
inline constexpr int flight_ms = 500;

inline bool movie_present(const Library& data) {
    if (movie_id < 0 || std::size_t(movie_id)>=data.present.size()) return false;
    bool present=data.present[movie_id];
#if RELAY_PRODUCTION
    present=present || file(movie_id).published_now;
#endif
    return present && preview_allowed(movie_id) && file(movie_id).type.kind==station::FileKind::Video;
}

inline bool movie_selected(const Library& data) {
    return movie_present(data) && data.selected == movie_id && data.movie_focused();
}

inline void stop_movie() {
    cine::shutdown_subtitle_input();
    cine::shutdown();
    cine::clear_presentation();
    finish_flight();
#if RELAY_PRODUCTION
    movie_id = -1;
#endif
}

inline Library restore_movie(Library data) {
    if (!movie_present(data)) return data;
    if (data.index(movie_id) == data.count() || data.area == clips) {
        data.area = all_files;
        data.query.clear();
        data.refresh();
        if (data.index(movie_id) == data.count()) return data;
    }
    data.modal = none;
    data.closing = false;
    return change(std::move(data),open,movie_id);
}

struct MovieBox {
    float x, y, width, height;
    bool operator==(const MovieBox&) const = default;
};

// Shared between focus layout, the expanding HomeFrame and native flight.
// Only the content slot changes height. The preview information stays put.
inline MovieBox movie_box(float w, float h, float margin, float rail, float progress) {
    const float inset = rail > 0 ? rail + 16 : 0;
    const float footer = w-2*margin-inset < 600 ? 74 : 88;
    const float t = 1.f-progress;
    return {(margin+inset)*t, 204*t, w-(2*margin+inset)*t, h-(284+footer)*t};
}
inline void depart(const jmn::dsl_runtime::WindowRef& window, MovieBox area) {
    cine::shutdown_subtitle_input();
    prepare_flight(window,area.x,area.y,area.width,area.height);
}
inline void dock(const jmn::dsl_runtime::WindowRef& window, MovieBox area) {
    land_at(window,area.x,area.y,area.width,area.height);
}
} // namespace lab
