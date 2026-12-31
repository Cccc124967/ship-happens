#pragma once

#include "transfer_io.h"
#include <cmath>
#include <cstdio>
#include <string>

namespace station {

// The speed label uses SI prefixes for both bits and bytes. The rate limiter's
// KiB/s setting always remains binary, regardless of the selected display.
inline std::string transfer_speed(double bytes_per_second, bool bits) {
    static constexpr const char* units[][5] = {
        {"B/s","KB/s","MB/s","GB/s","TB/s"}, {"bps","Kbps","Mbps","Gbps","Tbps"}
    };
    double value = bytes_per_second * (bits ? 8 : 1);
    int i = 0;
    while (value >= 1000 && i < 4) { value /= 1000; ++i; }
    char text[64];
    std::snprintf(text, sizeof(text), "%.*f %s", !i || value >= 100 ? 0 : value >= 10 ? 1 : 2,
                  value, units[bits][i]);
    return text;
}

inline std::string transfer_eta(long long seconds) {
    if (seconds < 0) return "估算中…";
    if (!seconds) return "即将完成";
    if (seconds < 60) return "约剩 " + std::to_string(seconds) + " 秒";
    const auto minutes = (seconds+59)/60;
    if (minutes < 60) return "约剩 " + std::to_string(minutes) + " 分钟";
    if (minutes >= 1440) return "约剩 " + std::to_string((minutes+1439)/1440) + " 天";
    const auto rest = minutes%60;
    return "约剩 " + std::to_string(minutes/60) + " 小时" + (rest ? std::to_string(rest)+" 分" : "");
}

struct TransferMeter {
    using Clock = std::chrono::steady_clock;
    Clock::time_point last = Clock::now(), last_activity = last;
    std::uint64_t previous = 0;
    double speed = 0;
    long long eta = -1;
    bool sample(const http::TransferCounters& counters, Clock::time_point now = Clock::now()) {
        const double elapsed = std::chrono::duration<double>(now-last).count();
        if (elapsed < .5) return false;
        const auto transferred = counters.transferred.load(std::memory_order_relaxed);
        const auto bytes = counters.bytes.load(std::memory_order_relaxed);
        const auto total = counters.total.load(std::memory_order_relaxed);
        const double rate = double(transferred-previous)/elapsed;
        if (rate > 0) last_activity = now;
        speed = now-last_activity >= std::chrono::seconds(2) ? 0 :
                speed == 0 ? rate : speed + (rate-speed) * (1.-std::exp(-elapsed));
        eta = total && bytes >= total ? 0 : total && speed >= 1
            ? static_cast<long long>(std::ceil((total-bytes)/speed)) : -1;
        previous = transferred;
        last = now;
        return true;
    }
};

} // namespace station
