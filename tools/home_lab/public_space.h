#pragma once

#include <algorithm>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace lab {

// One snapshot per successful read. Every mounted row refers to a stable
// account key, even when a later page changes the first publication order.
struct Publisher {
    std::string name, initial;
    int color=0, position=0;
    std::vector<int> files;
    bool anonymous=false;
    bool owns(const std::string& account) const {
        return !anonymous && !account.empty() && name==account;
    }
};

struct Publishers {
    std::vector<int> order;
    std::unordered_map<int,Publisher> users;
    const Publisher& at(int key) const {
        static const Publisher empty;
        const auto found=users.find(key);
        return found==users.end() ? empty : found->second;
    }
};

inline Publisher make_publisher(const std::string& name,int position) {
    unsigned hash=0;
    for (unsigned char c:name) hash=31u*hash+c;
    std::size_t n=1;
    while (n<name.size() && (static_cast<unsigned char>(name[n])&0xc0)==0x80) ++n;
    auto initial=name.substr(0,n);
    if (!initial.empty() && initial[0]>='a' && initial[0]<='z') initial[0]-='a'-'A';
    return {name,std::move(initial),int((hash^(hash>>8)^(hash>>16))%4),position,{}};
}

// Sorting, the selection anchor and the search draft belong to the space
// being left. Never use a private mark as a public batch download target.
struct SpacePosition {
    int area=0, page=0, selected=0, last=-1, anchor=-1, folders=0, order=0;
    bool multi=false, reverse=false;
    std::string query;
    std::shared_ptr<const std::vector<int>> marks;
    bool operator==(const SpacePosition&) const = default;
};
} // namespace lab
