#pragma once

#include <string_view>
#include <vector>

namespace relay_update {
// The notice API carries plain text only. Older clients can read the same
// instructions. A reminder never conveys a URL, version, or install command.
inline constexpr char client_reminder[] =
    "寄吧普通版更新提醒 · 请在设置中检查更新，已是最新版可忽略。";

inline constexpr bool is_reminder(std::string_view message) {
    return message==client_reminder;
}

} // namespace relay_update
