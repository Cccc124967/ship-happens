#pragma once

namespace station {
// Stored in per-account preferences and used as the four selector indices.
// Keep these values stable across releases.
enum class UploadRetention : int { Day = 0, Week = 1, Month = 2, Forever = 3 };

constexpr bool valid_retention(int value) {
    return value >= static_cast<int>(UploadRetention::Day) &&
           value <= static_cast<int>(UploadRetention::Forever);
}

constexpr int retention_days(UploadRetention value) {
    switch (value) {
    case UploadRetention::Day: return 1;
    case UploadRetention::Week: return 7;
    case UploadRetention::Month: return 30;
    case UploadRetention::Forever: return 0;
    }
    return -1;
}
} // namespace station
