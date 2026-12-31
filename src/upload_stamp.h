#pragma once

#include <cstdint>

namespace station {
// Metadata from a single handle. A pathname alone can refer to an entirely
// different file by the time a confirmed directory reaches an upload slot.
struct UploadStamp {
    std::uint32_t volume;
    std::uint64_t index, size;
    std::int64_t created, written, changed;
    bool operator==(const UploadStamp&) const = default;
};
} // namespace station
