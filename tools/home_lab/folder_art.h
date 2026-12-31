#pragma once

#include "svg_icon.h"

// Each layer shares the same 160-unit artboard. The upper edges move in JMN
// while the spine stays planted. Static literals outlive deferred rasterization.
namespace lab::folder_art {

inline const auto& back() {
    static const auto image = station::icons::from_svg(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 160 160">
  <defs>
    <radialGradient id="floor">
      <stop stop-color="#181359" stop-opacity=".45"/>
      <stop offset=".54" stop-color="#3029A0" stop-opacity=".22"/>
      <stop offset="1" stop-color="#4032BB" stop-opacity="0"/>
    </radialGradient>
    <linearGradient id="shell" x1=".1" y1="0" x2=".56" y2="1">
      <stop stop-color="#9FB7FF"/><stop offset=".19" stop-color="#6F7FFF"/>
      <stop offset=".59" stop-color="#4845D7"/><stop offset="1" stop-color="#35249C"/>
    </linearGradient>
    <linearGradient id="inside" x1=".3" y1="0" x2=".43" y2="1">
      <stop stop-color="#647EFF"/><stop offset=".44" stop-color="#4145C0"/>
      <stop offset=".82" stop-color="#271C88"/><stop offset="1" stop-color="#292094"/>
    </linearGradient>
    <linearGradient id="fold" x1="0" y1="0" x2="0" y2="1">
      <stop stop-color="#191462" stop-opacity="0"/>
      <stop offset="1" stop-color="#191462" stop-opacity=".85"/>
    </linearGradient>
  </defs>
  <ellipse cx="82" cy="135" rx="75" ry="15" fill="url(#floor)"/>
  <ellipse cx="84" cy="133" rx="57" ry="7" fill="url(#floor)"/>
  <path fill="url(#shell)" d="M9 43Q7 28 21 28H50Q56 28 61 32L70 39Q73 41 78 41H126
    Q140 41 139 55L134 120Q133 135 119 135H36Q20 135 18 120Z"/>
  <path fill="url(#inside)" d="M11 45Q10 31 22 31H50Q55 31 60 35L69 42Q72 44 78 44H125
    Q137 44 136 55L131 120Q130 132 119 132H36Q23 132 21 119Z"/>
  <path fill="none" stroke="#EBFBFF" stroke-opacity=".68" stroke-width="1.4"
    d="M9.5 43Q7.8 28.7 21 28.7H50Q56 28.7 61 32.7L70 39.7Q73 42 78 42H126Q139 42 138.5 55"/>
  <path fill="url(#fold)" d="M17 86L30 89L54 134H35Q21 134 20 120Z"/>
</svg>)svg");
    return image;
}

inline const auto& photo() {
    static const auto image = station::icons::from_svg(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 160 160">
  <defs>
    <linearGradient id="sky" x1=".1" y1=".1" x2=".33" y2=".9">
      <stop stop-color="#64C5FF"/><stop offset=".58" stop-color="#BBEDFF"/>
      <stop offset="1" stop-color="#FFE7CF"/>
    </linearGradient>
    <linearGradient id="hill" x1=".1" y1="0" x2=".78" y2="1">
      <stop stop-color="#7069EB"/><stop offset="1" stop-color="#4052C5"/>
    </linearGradient>
  </defs>
  <g transform="rotate(10 97 65)">
    <rect x="63" y="25" width="64" height="76" rx="7" fill="#2B258A" opacity=".35"/>
    <rect x="65" y="21" width="64" height="76" rx="7" fill="#C5CDFC"/>
    <rect x="65" y="19" width="64" height="76" rx="7" fill="#FBFCFF"/>
    <rect x="70" y="24" width="54" height="51" rx="3" fill="url(#sky)"/>
    <circle cx="109" cy="36" r="6.4" fill="#FFF3CB"/>
    <circle cx="109" cy="36" r="5.5" fill="#FFBD5C"/>
    <path fill="#529DE4" d="M70 49L80 39Q83 36 86 39L111 62H70Z"/>
    <path fill="#AEE6FF" d="M78 41L80 39Q83 36 86 39L92 45L86 44L84 46Z"/>
    <path fill="url(#hill)" d="M70 63L85 51Q89 48 93 51L100 56L111 46Q114 43 117 46L124 52V74H70Z"/>
    <path fill="#86D7D7" d="M70 59Q92 54 124 72V75H70Z"/>
  </g>
</svg>)svg");
    return image;
}

inline const auto& paper() {
    static const auto image = station::icons::from_svg(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 160 160">
  <defs>
    <linearGradient id="page" x1=".32" y1="0" x2=".33" y2=".77">
      <stop stop-color="#FFFFFF"/><stop offset=".54" stop-color="#F4F7FF"/>
      <stop offset="1" stop-color="#C0C5FF"/>
    </linearGradient>
  </defs>
  <g transform="rotate(-8 61 80)">
    <path fill="#21167F" opacity=".14" d="M26 53Q26 44 35 44H79L95 61V109H26Z"/>
    <path fill="url(#page)" d="M26 52Q26 44 34 44H75Q78 44 81 47L90 56Q93 59 93 62V108H26Z"/>
    <path fill="#AFBFFF" d="M77 44.4Q79 45 81 47L90 56Q92 58 92.6 60H83Q77 60 77 54Z"/>
    <rect x="35" y="54" width="26" height="5" rx="2.5" fill="#7485F4"/>
    <rect x="35" y="66" width="44" height="3.5" rx="1.75" fill="#BAC9EC"/>
    <rect x="35" y="74" width="32" height="3.5" rx="1.75" fill="#C7D4F0"/>
  </g>
</svg>)svg");
    return image;
}

inline const auto& cover() {
    static const auto image = station::icons::from_svg(R"svg(
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 160 160">
  <defs>
    <linearGradient id="lip" x1="0" y1=".25" x2=".96" y2=".65">
      <stop stop-color="#AEEDFF"/><stop offset=".54" stop-color="#EFE9FF"/>
      <stop offset=".88" stop-color="#B0C8FF"/><stop offset="1" stop-color="#9593FC"/>
    </linearGradient>
    <linearGradient id="vinyl" x1=".12" y1="0" x2=".88" y2=".85">
      <stop stop-color="#80DCFF"/><stop offset=".32" stop-color="#69ACFF"/>
      <stop offset=".63" stop-color="#657DFF"/><stop offset="1" stop-color="#6650EB"/>
    </linearGradient>
    <linearGradient id="glaze" x1=".2" y1="0" x2=".22" y2="1">
      <stop stop-color="#FCFDFF" stop-opacity=".31"/>
      <stop offset="1" stop-color="#A8E6FF" stop-opacity="0"/>
    </linearGradient>
  </defs>
  <path fill="#342D9B" opacity=".07" d="M23 94Q24 72 39 72H70Q75 72 79 69L88 63Q93 59 99 59H137L133 82L26 108Z"/>
  <path fill="#342D9B" opacity=".12" d="M24 94Q25 75 39 75H71Q76 75 80 72L89 66Q94 62 100 62H137L133 82L26 108Z"/>
  <path fill="#4341D2" d="M21 123L27 92Q29 79 40 79H72Q77 79 82 75L90 70Q95 66 101 66H140
    Q155 66 151 81L139 123Q136 135 124 135H35Q24 135 21 123Z"/>
  <path fill="url(#lip)" d="M22 121L27 91Q29 78 40 78H72Q77 78 82 74L90 69Q95 65 101 65H140
    Q155 65 151 80L139 121Q136 133 124 133H35Q23 133 22 121Z"/>
  <path fill="url(#vinyl)" d="M22 121L28.5 93Q31 81 41 81H72Q78 81 83 77L91 72Q96 68 102 68H141
    Q154 68 151 80L139 121Q136 133 124 133H35Q22 133 22 121Z"/>
  <path fill="url(#glaze)" d="M28.5 93Q31 81 41 81H72Q78 81 83 77L91 72Q96 68 102 68H141
    Q150 68 151 74Q117 73 91 96Q58 122 22 121Z"/>
  <path fill="none" stroke="#C5C5FF" stroke-opacity=".56" stroke-width="1.2"
    d="M23 124Q26 132.3 36 132.3H124Q135 132.3 138.5 121L150 82"/>
</svg>)svg");
    return image;
}
} // namespace lab::folder_art
