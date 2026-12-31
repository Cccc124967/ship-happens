#pragma once

#include <array>
#include <string>

namespace lab {
// The three temporary periods are independent. "All" is a separate scope,
// never inferred by checking all three, since it also includes permanent files.
struct CleanupStatus {
    enum Phase { idle, loading, ready, running, finished, failed };
    int phase=idle;
    std::array<int,3> temporary{};
    int permanent=0, unknown=0;
    int processed=0, total=0;
    bool stopping=false;
    std::string message;
    bool operator==(const CleanupStatus&) const = default;

    static bool valid(int mask) { return mask>=1 && mask<=8; }
    int count(int bit) const {
        if (bit==8) return permanent+unknown+temporary[0]+temporary[1]+temporary[2];
        return bit==1 ? temporary[0] : bit==2 ? temporary[1] : bit==4 ? temporary[2] : 0;
    }
    int selected(int mask) const {
        if (!valid(mask)) return 0;
        if (mask==8) return count(8);
        return count(mask&1)+count(mask&2)+count(mask&4);
    }
    int toggle(int mask,int bit) const {
        if (bit==8) return mask==8 ? 0 : 8;
        if (bit!=1 && bit!=2 && bit!=4) return mask;
        return (mask&7)^bit;
    }
    std::string range(int mask) const {
        if (!valid(mask)) return {};
        if (mask==8) return "全部文件（含永久文件）";
        constexpr std::array labels{"24 小时","7 天","30 天"};
        std::string result;
        for (int i=0;i<3;++i) if (mask&(1<<i)) {
            if (!result.empty()) result+="、";
            result+=labels[i];
        }
        return result;
    }
};
}
