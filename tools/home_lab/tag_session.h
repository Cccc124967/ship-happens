#pragma once
#include "categories.h"
#include "fs_api.h"
#include "tag_store.h"

namespace orgcat {
inline thread_local TagProfile tag_profile;

inline bool is_session(const std::string& login) {
    return !login.empty() && tag_profile.account==login && !tag_profile.server.empty() &&
        fs_api::logged_in() && fs_api::current_user()==login && fs_api::base_url()==tag_profile.server;
}

inline void end_session() {
    catalog=Catalog{};
    tag_profile={};
    writer={};
    clear_counts();
    viewport(0,0);
    write_failed=false;
}
inline bool begin_session(const std::string& login) {
    end_session();
    tag_profile={login,fs_api::base_url()};
    StoredTags rows;
    if(!is_session(login) || !tag_profile.load(rows,catalog.next) || !is_session(login)) {
        end_session();
        writer=[](const Catalog&){ return false; };
        return false;
    }
    for(auto& t:rows) {
        auto& c=catalog.rules[t.id];
        c.index=int(catalog.order.size());
        c.name=std::move(t.name);
        c.mask=t.mask;
        c.icon=t.icon;
        c.extensions=std::move(t.extensions);
        c.files=std::move(t.files);
        catalog.order.push_back(t.id);
    }
    writer=[profile=tag_profile](const Catalog& view) {
        if (!is_session(profile.account) || profile.server!=tag_profile.server) return false;
        StoredTags rows;
        rows.reserve(view.order.size()-fixed);
        for(auto id:view.order) if(id<0) {
            const auto& c=view.rules.at(id);
            rows.push_back({id,c.name,c.icon,c.mask,c.extensions,c.files});
        }
        return profile.save(std::move(rows),view.next);
    };
    return true;
}
} // namespace orgcat
