#include "update_signature.h"
#include "update_public_key.h"

#include <json.hpp>
#include <stdexcept>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>

namespace relay_update {
namespace {
using json = nlohmann::json;

// CryptStringToBinary also accepts whitespace and some non-canonical padding.
// Require a round trip so the wire representation is unambiguous.
std::string base64(const std::string& value) {
    if (value.empty() || value.size() % 4) return {};
    std::string bytes(value.size() / 4 * 3, '\0');
    auto* raw = reinterpret_cast<BYTE*>(bytes.data());
    auto size = static_cast<DWORD>(bytes.size());
    if (!CryptStringToBinaryA(value.data(), static_cast<DWORD>(value.size()),
                              CRYPT_STRING_BASE64 | CRYPT_STRING_STRICT, raw, &size, nullptr, nullptr)
        || !size) return {};
    std::string check(value.size() + 1, '\0');
    auto length = static_cast<DWORD>(check.size());
    if (!CryptBinaryToStringA(raw, size, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, check.data(), &length)
        || value != std::string_view(check.data(), length)) return {};
    bytes.resize(size);
    return bytes;
}

std::string verified(std::string_view envelope) {
    if (envelope.empty() || envelope.size() > 64 * 1024 || envelope.find('\0') != envelope.npos) return {};
    // Reject nested structures and duplicate fields before JSON key merging.
    int keys = 0;
    const auto parsed = json::parse(envelope, [&](int depth, json::parse_event_t event, json&) {
        using Event = json::parse_event_t;
        if (event == Event::array_start || (event == Event::object_start && depth != 0) ||
            (event == Event::key && ++keys > 2)) throw std::invalid_argument("invalid envelope");
        return true;
    }, false);
    if (!parsed.contains("payload") || !parsed.contains("signature") ||
        !parsed["payload"].is_string() || !parsed["signature"].is_string()) return {};
    auto signature = base64(parsed["signature"].get_ref<const std::string&>());
    if (signature.size() != 64) return {}; // P-256, fixed-width IEEE P1363 r || s.
    auto payload = base64(parsed["payload"].get_ref<const std::string&>());
    if (payload.empty() || payload.find('\0') != payload.npos ||
        !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, payload.data(),
                             static_cast<int>(payload.size()), nullptr, 0)) return {};

    BYTE digest[32];
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(payload.data()),
                   static_cast<ULONG>(payload.size()), digest, sizeof digest) < 0) return {};
    auto blob = update_public_key;
    BCRYPT_KEY_HANDLE key = nullptr;
    if (BCryptImportKeyPair(BCRYPT_ECDSA_P256_ALG_HANDLE, nullptr, BCRYPT_ECCPUBLIC_BLOB, &key,
                            blob.data(), static_cast<ULONG>(blob.size()), 0) < 0) return {};
    const auto status = BCryptVerifySignature(key, nullptr, digest, sizeof digest,
        reinterpret_cast<PUCHAR>(signature.data()), static_cast<ULONG>(signature.size()), 0);
    BCryptDestroyKey(key);
    if (status < 0) return {};
    return payload;
}
} // namespace

bool verify_manifest(std::string_view envelope, std::string& payload) {
    try {
        payload = verified(envelope);
        return !payload.empty();
    } catch (...) {
        payload.clear();
        return false;
    }
}
} // namespace relay_update
