#pragma once

#include <string>

namespace relay_update {

struct PromptOptions {
    bool automatic;
    int close_prompt,transfers;
    float softness;
    int availability;
    bool operator==(const PromptOptions&) const = default;
};

struct View {
    std::string current, status, action, notes, version;
    bool busy=false, available=false, automatic=true;
    int progress=-1;
    bool operator==(const View&) const = default;
};

#if RELAY_PRODUCTION && !defined(RELAY_ORGANIZER_DEMO)
View view(int revision);
void activate();
// All transitions run on the UI thread. Only the immutable network or
// installation job runs off-thread, with no workspace or login references.
void tick(bool automatic);
bool prompt(bool idle);
bool accept();
void stop();
void defer();
bool ready();
void cancel_exit();
void shutdown();
std::string startup_message();
#else
inline View view(int) { return {"离线演示","仅正式版可检查更新",{}, {}, {},false,false,false}; }
inline void activate() {}
#endif

} // namespace relay_update
