#pragma once

#include "svg_icon.h"

namespace lab {

// from_svg retains a pointer for deferred rasterization. Concatenated literals
// keep the source alive for every size and both palettes.
#define RELAY_LAB_SVG(stroke_color, fill_color, drawing)                              \
    station::icons::from_svg(                                                         \
        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24' "                 \
        "stroke='" stroke_color "' fill='" fill_color "' stroke-width='1.6' "          \
        "stroke-linecap='round' stroke-linejoin='round'>" drawing "</svg>")

#define RELAY_LAB_GLYPH(name, drawing)                                                \
    inline const station::SvgIcon& name(bool dark) {                                  \
        static const station::SvgIcon ink{{}, RELAY_LAB_SVG("#11162B", "none", drawing)}; \
        static const station::SvgIcon ice{{}, RELAY_LAB_SVG("#E5E9FF", "none", drawing)}; \
        return dark ? ink : ice;                                                      \
    }

RELAY_LAB_GLYPH(glyph_eye,
    "<path d='M2 12s3.8-7 10-7 10 7 10 7-3.8 7-10 7S2 12 2 12Z'/><circle cx='12' cy='12' r='3'/>")
RELAY_LAB_GLYPH(glyph_details,
    "<circle cx='12' cy='12' r='9'/><path d='M11 11.5h1.3V17m-1.8 0H14M12 7v.4'/>")
RELAY_LAB_GLYPH(glyph_hide,
    "<path d='m3 3 18 18M9 5.5Q16 3 22 12q-.8 1.8-2.7 3.7M5.4 7.5Q3.3 9.6 2 12q5.9 9.7 14 6M9.9 10a3 3 0 0 0 4.2 4.2'/>")
RELAY_LAB_GLYPH(glyph_scissors,
    "<circle cx='6.2' cy='6.2' r='3.1'/><circle cx='6.2' cy='17.8' r='3.1'/>"
    "<path d='m8.6 8.3 11.2 10.1M8.6 15.7 19.8 5.6'/>")
RELAY_LAB_GLYPH(glyph_paste,
    "<path d='M8.5 5H6a2 2 0 0 0-2 2v12a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2V7a2 2 0 0 0-2-2h-2.5M8.5 12h7m-7 4h4.3'/>"
    "<rect x='8.5' y='3' width='7' height='4.5' rx='1.5'/>")
RELAY_LAB_GLYPH(glyph_multi,
    "<path d='m3 6.8 2.2 2.3L9 4.9M12.5 7h8.4M3 16.6l2.2 2.3L9 14.7M12.5 16.8h8.4'/>")
RELAY_LAB_GLYPH(glyph_select_all,
    "<path d='M3.5 8V5.5a2 2 0 0 1 2-2H8m8 0h2.5a2 2 0 0 1 2 2V8m0 8v2.5a2 2 0 0 1-2 2H16m-8 0H5.5a2 2 0 0 1-2-2V16'/>"
    "<rect x='7.7' y='7.7' width='8.6' height='8.6' rx='1.3'/>")
RELAY_LAB_GLYPH(glyph_key,
    "<circle cx='8' cy='15' r='5'/><path d='m11.6 11.5 8.8-8.8M18 5l3 3M15 8l2 2M6.8 16.1h.3'/>")
RELAY_LAB_GLYPH(glyph_sound,
    "<path d='M3 9h4l5-4v14l-5-4H3ZM15.5 9a4.7 4.7 0 0 1 0 6M18 5.5a8.6 8.6 0 0 1 0 13'/>")
RELAY_LAB_GLYPH(glyph_frame,
    "<rect x='3' y='4' width='18' height='16' rx='3'/><path d='m10 8 6 4-6 4Z'/>")

RELAY_LAB_GLYPH(glyph_list,
    "<path d='M4 5.5h1m-1 6.5h1m-1 6.5h1M9 5.5h11M9 12h11M9 18.5h8'/>")

RELAY_LAB_GLYPH(glyph_grid,
    "<rect x='3' y='3' width='7' height='7' rx='1.8'/>"
    "<rect x='14' y='3' width='7' height='7' rx='1.8'/>"
    "<rect x='3' y='14' width='7' height='7' rx='1.8'/>"
    "<rect x='14' y='14' width='7' height='7' rx='1.8'/>")

RELAY_LAB_GLYPH(glyph_split,
    "<rect x='2.5' y='4' width='19' height='16' rx='3'/>"
    "<path d='M10 4v16m3.5-11H18m-4.5 4h3'/>")

RELAY_LAB_GLYPH(glyph_find,
    "<circle cx='10.5' cy='10.5' r='7'/>"
    "<path d='m15.5 15.5 5.25 5.25'/>")

#define RELAY_LAB_STAR                                                               \
    "<path d='M11.25 3.4Q12 1.9 12.75 3.4L15.2 8.35 20.6 9.1Q22.25 9.32 21.05 10.5" \
    "L17.1 14.3 18.05 19.75Q18.35 21.38 16.88 20.6L12 18 7.12 20.6"                  \
    "Q5.65 21.38 5.95 19.75L6.9 14.3 2.95 10.5Q1.75 9.32 3.4 9.1L8.8 8.35Z'/>"

RELAY_LAB_GLYPH(glyph_star, RELAY_LAB_STAR)

inline const station::SvgIcon& glyph_saved(bool dark) {
    static const station::SvgIcon amber{{}, RELAY_LAB_SVG("#FE9F30", "#FE9F30", RELAY_LAB_STAR)};
    static const station::SvgIcon lime{{}, RELAY_LAB_SVG("#C3FB8C", "#C3FB8C", RELAY_LAB_STAR)};
    return dark ? amber : lime;
}

RELAY_LAB_GLYPH(glyph_up,
    "<path d='M3.5 15.5v2A2.5 2.5 0 0 0 6 20h12a2.5 2.5 0 0 0 2.5-2.5v-2"
    "M12 15V3.5m-5 5 5-5 5 5'/>")

RELAY_LAB_GLYPH(glyph_down,
    "<path d='M3.5 15.5v2A2.5 2.5 0 0 0 6 20h12a2.5 2.5 0 0 0 2.5-2.5v-2"
    "M12 3v11.5m-5-5 5 5 5-5'/>")

RELAY_LAB_GLYPH(glyph_link,
    "<path transform='rotate(-42 12 12)' d='M8 12h8M10 7.5H6.5a4.5 4.5 0 0 0 0 9H10"
    "M14 7.5h3.5a4.5 4.5 0 0 1 0 9H14'/>")

RELAY_LAB_GLYPH(glyph_close, "<path d='M5.5 5.5l13 13M18.5 5.5l-13 13'/>")
RELAY_LAB_GLYPH(glyph_check, "<path d='m4 12 5.2 5.2L20 6.4'/>")

RELAY_LAB_GLYPH(glyph_trash,
    "<path d='M3.5 6.5h17M9 6.5v-2a1.5 1.5 0 0 1 1.5-1.5h3A1.5 1.5 0 0 1 15 4.5v2"
    "M5.5 9.5l.8 9.3Q6.5 21 8.7 21h6.6q2.2 0 2.4-2.2l.8-9.3M10 11.5v5M14 11.5v5'/>")

RELAY_LAB_GLYPH(glyph_forward, "<path d='M3.5 12h17m-6.5-6.5 6.5 6.5-6.5 6.5'/>")
RELAY_LAB_GLYPH(glyph_back, "<path d='M20.5 12h-17M10 5.5 3.5 12l6.5 6.5'/>")
RELAY_LAB_GLYPH(glyph_sort, "<path d='M12 4v16m-6-6 6 6 6-6'/>")
RELAY_LAB_GLYPH(glyph_prev, "<path d='m15 5-7 7 7 7'/>")
RELAY_LAB_GLYPH(glyph_next, "<path d='m9 5 7 7-7 7'/>")

RELAY_LAB_GLYPH(glyph_prev_up, "<path d='M5 15l7-7 7 7'/>")
RELAY_LAB_GLYPH(glyph_next_down, "<path d='M5 9l7 7 7-7'/>")
RELAY_LAB_GLYPH(glyph_pause, "<path stroke-width='3.5' d='M8.1 5.7v12.6m7.8-12.6v12.6'/>")
RELAY_LAB_GLYPH(glyph_resume, "<path stroke-width='2.2' d='M6.5 5.3q0-1.5 1.4-.7L19 11.2q1.3.8 0 1.6L7.9 19.4q-1.4.8-1.4-.7Z'/>")
RELAY_LAB_GLYPH(glyph_copy,
    "<rect x='8' y='8' width='12.5' height='13' rx='2.6'/>"
    "<path d='M5 16H4.8A2 2 0 0 1 3 14V5.5A2.5 2.5 0 0 1 5.5 3h8a2.5 2.5 0 0 1 2.5 2'/>")

RELAY_LAB_GLYPH(glyph_reset,
    "<path d='M3.5 4v5.5H9M3.9 9.5a8.5 8.5 0 1 1 .5 6.4'/>")

RELAY_LAB_GLYPH(glyph_movie_start,
    "<path fill='#11162B' stroke='none' d='M6 5Q6 2.8 8 4L20 11Q21.8 12 20 13L8 20Q6 21.2 6 19Z'/>")
RELAY_LAB_GLYPH(glyph_cover_play,
    "<path fill='#fff' stroke='none' d='M6 5Q6 2.8 8 4L20 11Q21.8 12 20 13L8 20Q6 21.2 6 19Z'/>")
RELAY_LAB_GLYPH(glyph_cover_wave,
    "<path stroke-width='2.6' d='M3 10v4m4.5-8v12M12 3v18m4.5-14v10M21 10v4'/>")

inline const saya::jmn::ImageSource& glyph_cover_light() {
    static const auto light = RELAY_LAB_SVG("none", "none",
        "<defs><radialGradient id='halo' cx='.5' cy='.44' r='.5'>"
        "<stop stop-color='#fff' stop-opacity='.17'/><stop offset='1' stop-color='#fff' stop-opacity='0'/>"
        "</radialGradient></defs><rect width='24' height='24' fill='url(#halo)'/>");
    return light;
}

RELAY_LAB_GLYPH(glyph_photo, "<rect x='3' y='4' width='18' height='16' rx='3'/><circle cx='8.5' cy='9' r='1.5'/><path d='m4 18 5-5 3 3 4-5 5 6'/>")
RELAY_LAB_GLYPH(glyph_menu, "<path d='M3 6h18M3 12h18M3 18h13'/>")
RELAY_LAB_GLYPH(glyph_files, "<rect x='3.5' y='6.5' width='17' height='14' rx='3'/><path d='M6 3.5h12M4 15h4l1.4 2h5.2l1.4-2h4'/>")
RELAY_LAB_GLYPH(glyph_folder, "<path d='M2.5 7A2.5 2.5 0 0 1 5 4.5h5l2.5 3H19A2.5 2.5 0 0 1 21.5 10v7A2.5 2.5 0 0 1 19 19.5H5A2.5 2.5 0 0 1 2.5 17ZM3 10h18'/>")
RELAY_LAB_GLYPH(glyph_time, "<circle cx='12' cy='12' r='9'/><path d='M12 6.5V12l3.7 2.2'/>")
RELAY_LAB_GLYPH(glyph_inbox, "<path d='M8 5H6a2 2 0 0 0-2 2v12a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2V7a2 2 0 0 0-2-2h-2M8 11h8M8 15h6'/><rect x='8' y='3' width='8' height='4' rx='1.5'/>")
RELAY_LAB_GLYPH(glyph_world, "<circle cx='12' cy='12' r='9'/><ellipse cx='12' cy='12' rx='4' ry='9'/><path d='M3 12h18'/>")
RELAY_LAB_GLYPH(glyph_bell, "<path d='M6 10a6 6 0 0 1 12 0c0 5 3 5 2 7H4c-1-2 2-2 2-7ZM10 20q2 2 4 0M12 3V2'/>")
RELAY_LAB_GLYPH(glyph_tune, "<path d='M3 7h10m5 0h3M3 17h4m5 0h9'/><circle cx='15.5' cy='7' r='2.5'/><circle cx='9.5' cy='17' r='2.5'/>")
RELAY_LAB_GLYPH(glyph_order, "<path d='M5 4v15m-3-3 3 3 3-3M10 6h11M10 11h8M12 16h3'/>")
RELAY_LAB_GLYPH(glyph_more, "<path d='M5 12h.01M12 12h.01M19 12h.01' stroke-width='3.4'/>")

#undef RELAY_LAB_STAR
#undef RELAY_LAB_GLYPH
#undef RELAY_LAB_SVG

} // namespace lab
