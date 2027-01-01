#pragma once

#include <cstdint>
#include <string>

namespace relay_update {

// UI snapshot only. The signed manifest and download parameters remain
// exclusively in the controller.
struct Notice {
    std::string version, status;
    std::uint64_t revision=0;
    bool unread=false, busy=false;
    bool operator==(const Notice&) const = default;
};

struct PromptOptions {
    bool automatic;
    int close_prompt,transfers;
    float softness;
    bool can_prompt;
    std::string account;
    Notice displayed;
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
Notice notice();
void open_notice(const Notice& displayed);
void mark_read(const Notice& displayed);
// All transitions run on the UI thread. Only the immutable network or
// installation job runs off-thread, with no workspace or login references.
void tick(bool automatic,const std::string& account);
bool prompt(bool can_prompt);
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
inline Notice notice() { return {}; }
inline void open_notice(const Notice&) {}
inline void mark_read(const Notice&) {}
#endif

} // namespace relay_update
