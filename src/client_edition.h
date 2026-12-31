#pragma once
#include <cstdint>
#include <string>

namespace station {
inline constexpr int min_client_width=465,min_client_height=485;
inline constexpr auto client_title="什么寄吧 · 文件中转站";

struct WorkspaceMode {
    bool open=false,overlay=false;
    std::uint64_t generation=0;
    bool operator==(const WorkspaceMode&) const = default;
    void begin() {
        *this={};
    }
    std::string extra_tab() const {
        return {};
    }
    bool enter() {
        return open;
    }
};
} // namespace station
