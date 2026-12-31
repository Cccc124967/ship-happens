#include "update_manifest.h"

#include <algorithm>
#include <fstream>
#include <memory>
#include <json.hpp>
#include <windows.h>
#include <bcrypt.h>

namespace relay_update {

std::optional<Release> parse_payload(std::string_view json,std::string_view edition) {
    if (json.empty() || json.size()>max_envelope_size) return {};
    try {
        const auto doc=nlohmann::json::parse(json);
        if (!doc.is_object() || !doc.at("schema").is_number_unsigned() || doc.at("schema")!=1 ||
            doc.at("edition").get<std::string>()!=edition || doc.at("platform")!="win-x64" || !doc.at("size").is_number_unsigned()) return {};
        Release result{doc.at("version").get<std::string>(),doc.at("sha256").get<std::string>(),
                       doc.at("notes").get<std::string>(),doc.at("size").get<std::uint64_t>()};
        if (!parse_version(result.version) || result.size==0 || result.size>max_zip_size ||
            result.sha256.size()!=64 || result.sha256.find_first_not_of("0123456789abcdefABCDEF")!=std::string::npos ||
            result.notes.size()>4096 || result.notes.find('\0')!=std::string::npos) return {};
        for (auto& ch:result.sha256) if (ch>='A' && ch<='F') ch+=32;
        return result;
    } catch (const nlohmann::json::exception&) { return {}; }
}

bool verify_zip(const std::filesystem::path& path,const Release& release) {
    if (!release.size || release.size>max_zip_size) return false;
    std::error_code ec;
    if (std::filesystem::file_size(path,ec)!=release.size || ec) return false;
    std::ifstream input(path,std::ios::binary);
    BCRYPT_HASH_HANDLE h{};
    if (!input || BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE,&h,nullptr,0,nullptr,0,0)<0) return false;
    std::unique_ptr<void,decltype(&BCryptDestroyHash)> hash(h,BCryptDestroyHash);
    std::array<char,65536> buffer;
    std::uint64_t total=0;
    while (input.read(buffer.data(),buffer.size()) || input.gcount()) {
        const auto n=static_cast<ULONG>(input.gcount());
        total+=n;
        if (total>release.size || BCryptHashData(h,reinterpret_cast<PUCHAR>(buffer.data()),n,0)<0) return false;
    }
    std::array<unsigned char,32> bytes;
    if (input.bad() || !input.eof() || total!=release.size || BCryptFinishHash(h,bytes.data(),ULONG(bytes.size()),0)<0) return false;
    constexpr auto hex="0123456789abcdef";
    std::string digest;
    for (auto byte:bytes) { digest+=hex[byte>>4]; digest+=hex[byte&15]; }
    return digest==release.sha256;
}

} // namespace relay_update
