#pragma once

#include <array>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace relay_update {

using Version = std::array<unsigned,3>;
inline std::optional<Version> parse_version(std::string_view text) {
    Version out{};
    for (size_t i=0;i<out.size();++i) {
        const auto cut=text.find('.');
        if ((cut==text.npos)!=(i+1==out.size())) return {};
        const auto part=text.substr(0,cut);
        if (part.empty() || part.size()>5 || (part.size()>1 && part.front()=='0')) return {};
        const auto end=part.data()+part.size();
        auto [p,ec]=std::from_chars(part.data(),end,out[i]);
        if (ec!=std::errc{} || p!=end || out[i]>65535) return {};
        if (cut!=text.npos) text.remove_prefix(cut+1);
    }
    return out;
}

struct Release {
    std::string version, sha256, notes;
    std::uint64_t size=0;
};
constexpr std::uint64_t max_zip_size=256ull*1024*1024;
constexpr std::uint64_t max_envelope_size=64*1024;
std::optional<Release> parse_payload(std::string_view json, std::string_view edition);
bool verify_zip(const std::filesystem::path& path,const Release& release);

} // namespace relay_update
