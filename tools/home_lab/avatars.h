#pragma once

#include "svg_icon.h"

namespace lab {

// Keep one immutable SVG literal per portrait for deferred LunaSVG rendering.
#define RELAY_PORTRAIT(top, bottom, body)                                              \
    station::icons::from_svg(                                                         \
        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24'>"                \
        "<defs><linearGradient id='sky' x1='0' y1='0' x2='.55' y2='1'>"              \
        "<stop stop-color='" top "'/><stop offset='1' stop-color='" bottom "'/>"      \
        "</linearGradient><clipPath id='disc'><circle cx='12' cy='12' r='12'/>"      \
        "</clipPath></defs><g clip-path='url(#disc)' stroke-linecap='round'>"         \
        "<path fill='url(#sky)' d='M0 0h24v24H0Z'/>" body "</g></svg>")

#define RELAY_EYES                                                                    \
    "<g fill='#192342'><ellipse cx='8' cy='12.7' rx='1.29' ry='1.59'/>"              \
    "<ellipse cx='16' cy='12.7' rx='1.29' ry='1.59'/></g>"                           \
    "<g fill='#fff'><circle cx='7.64' cy='12.09' r='.46'/>"                           \
    "<circle cx='15.64' cy='12.09' r='.46'/></g>"                                    \
    "<path stroke='#91BDDB' stroke-width='.43' d='M8.32 13.53h.14m7.86 0h.14'/>"    \
    "<g fill='#FF918A' opacity='.76'><ellipse cx='6.7' cy='14.98' rx='1.24' ry='.7'/>" \
    "<ellipse cx='17.3' cy='14.98' rx='1.24' ry='.7'/></g>"

inline const saya::jmn::ImageSource& avatar(int index) {
    static const saya::jmn::ImageSource portraits[] = {
        // Mint dragon
        RELAY_PORTRAIT("#99F7D9", "#119BA2", R"svg(
            <path fill="#70DCC5" d="M4 25q2-8 8-8t8 8"/>
            <path fill="#FFF4C0" d="M8 25q.7-6 4-6t4 6"/>
            <path fill="#FFD36F" d="M6 9Q4 6 6 3q.55-.8 1 .25Q7.8 6 10 7Zm12 0q2-3 0-6-.55-.8-1 .25Q16.2 6 14 7Z"/>
            <path fill="#FFF3B7" d="M5.45 5.85Q5.4 4 6 3q.55-.8 1 .25l.6 1.6Zm13.1 0Q18.6 4 18 3q-.55-.8-1 .25l-.6 1.6Z"/>
            <path fill="#D2FFF2" d="M7 8Q.6 6 1 8q.4 4 4.3 5L3 14.7l4 .7Zm10 0q6.4-2 6 0-.4 4-4.3 5l2.3 1.7-4 .7Z"/>
            <path fill="#49C7B5" d="m6 10-3.7-1.7q.4 2.5 3.4 3.4Zm12 0 3.7-1.7q-.4 2.5-3.4 3.4Z"/>
            <path fill="#ACEDDA" d="M4 14Q4.1 5.4 12 5.4T20 14q1 6.7-8 6.7T4 14Z"/>
            <path fill="#F2FFFA" d="M4 13.7q.4-8.3 8-8.3t8 8.3q0 5.55-8 5.55T4 13.7Z"/>
            <path fill="#1CBDAC" d="m12 6 1.34 1.75L12 9.9l-1.34-2.15Z"/>
            <path fill="#89DDC9" d="m8.4 7.9 1.45.55L10 10Zm7.2 0-1.45.55L14 10Z"/>
            <ellipse cx="12" cy="16.5" rx="4.3" ry="2.7" fill="#B2F2DE"/>
            <path stroke="#247677" stroke-width=".76" d="m10.47 15.55.2.32m2.86-.32-.2.32"/>
            <path fill="none" stroke="#183548" stroke-width=".6" d="M10.65 17.2q1.35 1.12 2.7 0"/>
        )svg" RELAY_EYES),

        // Sunset fox
        RELAY_PORTRAIT("#FFE6A6", "#FF9664", R"svg(
            <path fill="#DD5E32" d="M4 25q1.5-8 8-8t8 8"/>
            <path fill="#FFF4D7" d="M7.4 20 12 25l4.6-5Z"/>
            <path fill="#F67A38" d="M3.7 11q-1-8.7 1-7.9Q8 4.2 10 7h4q2-2.8 5.3-3.9 2-.8 1 7.9Z"/>
            <path fill="#7E423E" d="M5.2 10 4.8 5l4.5 3Zm13.6 0 .4-5-4.5 3Z"/>
            <path fill="#FF9243" d="M12 6q7 0 8.4 6.4l1.3 2.6-2 .25.8 1.8Q17 21 12 21t-8.5-3.95l.8-1.8-2-.25 1.3-2.6Q5 6 12 6Z"/>
            <path fill="#FFF6E3" d="m2.3 15 2 .25-.8 1.8Q7 21 12 21t8.5-3.95l-.8-1.8 2-.25-1.1-2.3Q15 12 12 15.5 9 12 3.4 12.7Z"/>
            <path stroke="#FFDF9E" stroke-width="1" d="m7.4 9.6 1.1-.35m8.1.35-1.1-.35"/>
            <path fill="#352337" d="M10.65 15.55q1.35-.7 2.7 0-.15 1.6-1.35 1.6t-1.35-1.6"/>
            <path fill="none" stroke="#643744" stroke-width=".56" d="M10.35 17.66q1 1 1.65-.74.65 1.74 1.65.74"/>
        )svg" RELAY_EYES),

        // Moon kitten
        RELAY_PORTRAIT("#DBCBFF", "#8E6CE8", R"svg(
            <path fill="#52518F" d="M3 25q3-8 9-8t9 8"/>
            <path fill="#423F7D" d="M3 14q0-11 1.4-10.7Q6 3.5 9 6.6q3-.9 6 0 3-3.1 4.6-3.3Q21 3 21 14q0 6.6-9 6.6T3 14Z"/>
            <path fill="#F6A2BF" d="m4.9 5.5 2.9 2.3-3 1.9Zm14.2 0-2.9 2.3 3 1.9Z"/>
            <path fill="#FFF3A4" d="M12.65 6.85a1.65 1.65 0 1 0 1.15 2.3 1.65 1.65 0 0 1-1.15-2.3Z"/>
            <g fill="#EBE6FF"><ellipse cx="8" cy="12.65" rx="2" ry="2.25"/><ellipse cx="16" cy="12.65" rx="2" ry="2.25"/></g>
            <path stroke="#D6CCFF" stroke-width=".55" d="m5 14.4-3.7-.8M5 16l-3 .8m17-2.4 3.7-.8M19 16l3 .8"/>
            <path fill="#FFA9BF" d="M10.92 15h2.16q-1.08 1.94-2.16 0"/>
            <path stroke="#EAE5FF" stroke-width=".55" fill="none" d="M10.2 16.6q.8 1.25 1.8-.7 1 1.95 1.8.7"/>
            <circle cx="12" cy="21.4" r="1.38" fill="#FFDC79"/>
        )svg" RELAY_EYES),

        // Arctic penguin
        RELAY_PORTRAIT("#A9EAFF", "#4E87E3", R"svg(
            <path fill="#28548C" d="M2 25Q1.6 4 12 4t10 21Z"/>
            <path fill="#FEFFFF" d="M4 14C4 9 8 6 12 10c4-4 8-1 8 4q0 7-8 7t-8-7"/>
            <path fill="#FF8651" d="M9.7 15q2.3-3.3 4.6 0-2.3 3.1-4.6 0"/>
            <path fill="#FFCC64" d="M9.7 15q2.3-3.3 4.6 0Z"/>
            <path fill="#DF4056" d="m14 21 2.2 4 3-1-2-4Z"/>
            <path fill="#FF7169" d="M3 17.2Q12 21 21 17.2q1.6 1.4.5 3-9.5 4.1-19 0-1.1-1.6.5-3Z"/>
            <path fill="#FFDB9B" d="m6.5 18.4 1.9.4-.55 3-1.9-.45Zm4.5.7h2v3h-2Z"/>
            <path fill="#fff" d="m4.6 4 .55 1.45L6.6 6l-1.45.55L4.6 8l-.55-1.45L2.6 6l1.45-.55Z"/>
        )svg" RELAY_EYES)
    };
    return portraits[index >= 0 && index < 4 ? index : 0];
}

#undef RELAY_EYES
#undef RELAY_PORTRAIT

} // namespace lab
