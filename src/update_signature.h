#pragma once

#include <string>
#include <string_view>

namespace relay_update {
// Verify the exact signed UTF-8 bytes. The caller checks the signed metadata
// (schema, edition, platform, version, size and SHA-256) before any download.
// On failure payload is empty, even when reusing an earlier success buffer.
bool verify_manifest(std::string_view envelope, std::string& payload);
} // namespace relay_update
