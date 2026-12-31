#pragma once

#include "../../src/upload_retention.h"
#include <set>
#include <string>
#if RELAY_PRODUCTION
#include "station_jobs.h"
#include <algorithm>
#endif

namespace lab {

// Selector index only. The saved retention remains a concrete upload duration.
inline constexpr int ask_retention_choice = 4;

// Keep the live storage estimate separate from the editable preference draft.
struct QuotaSnapshot {
    float used = 0.f;
    std::string percent;
    std::string details;
    bool operator==(const QuotaSnapshot&) const = default;
};

struct Preferences {
#if RELAY_PRODUCTION
    std::string nickname;
#else
    std::string nickname = "Astra";
#endif
    int avatar = 0;
    int warn = 70;
    int danger = 90;
    int motion = 0; // 0 灵动，1 轻快，2 关闭
    int publish_identity = 2; // 公开区发布时，0 匿名，1 不匿名，2 每次询问
    bool sound = false;
    bool images = false;
    bool video_frames = false;
    bool background_music = false;
    int theme = 0; // 0 深色，1 浅色，2 跟随系统
    bool ask_retention = true;
    int retention = static_cast<int>(station::UploadRetention::Month);
    int upload_kib = 0;   // Aggregate KiB/s in this direction. Zero means unlimited.
    int download_kib = 0;
    int parallel = 3;     // Shared between uploads and downloads.
    bool speed_bits = false; // Display only. Rate limits are always stored in KiB/s.
    std::string download_directory; // UTF-8. Empty keeps the Save As dialog.

    // Shared by all Relay accounts for this Windows user, including the login screen.
    int close_mode = 0;   // 0 每次询问，1 最小化到托盘，2 直接退出
    bool tray_notifications = false;
    bool follow_system_proxy = false;
    bool auto_update = true; // Check for new versions. Download and installation are separate actions.

    bool valid_rates() const { return upload_kib >= 0 && download_kib >= 0; }
    int retention_choice() const { return ask_retention ? ask_retention_choice : retention; }
    station::UploadRetention upload_retention(int choice) const {
        return static_cast<station::UploadRetention>(ask_retention ? choice : retention);
    }

    // Local storage identity. Changing the display name never changes this key.
    std::string account;

    // Revoke access before removing the modal blur. New permissions are
    // applied with the rest of the settings after the sheet has closed.
    void restrict_to(const Preferences& next) {
        sound = sound && next.sound;
        images = images && next.images;
        video_frames = video_frames && next.video_frames;
        background_music = background_music && next.background_music;
        tray_notifications = tray_notifications && next.tray_notifications;
    }
    bool operator==(const Preferences&) const = default;
    bool has_changes(const Preferences& initial, int close_base) const {
        if (close_mode == initial.close_mode || close_base == initial.close_mode) return *this != initial;
        // A remembered X choice has already been saved outside the open draft.
        auto current = *this;
        current.close_mode = initial.close_mode;
        return current != initial;
    }
};

inline int level(float used, const Preferences& p) {
    return used >= p.danger ? 2 : used >= p.warn ? 1 : 0;
}

std::string clean_name(const std::string& name);
bool valid_name(const std::string& name);
int rate_kib(const std::string& text);
Preferences load_desktop_preferences();
bool load_proxy_preference();
bool save_close_mode(int mode);
Preferences load_preferences(const std::string& login = {});
bool save_preferences(const Preferences& preferences);
bool set_retention_choice(Preferences& p, int choice);

using FavoriteIds = std::set<std::string>;
FavoriteIds load_favorites(const std::string& login);
bool save_favorites(const std::string& login, const FavoriteIds& ids);

// Owned by the keyed password form only. No credential is a profile field.
struct PasswordReset {
    std::string code, password, confirmation, error;
#if RELAY_PRODUCTION
    station::Job job;
    bool active() const { return job.active(); }
    bool ready() const { return job.ready(); }
    bool submit(const std::string& account, bool blocked) {
        if (active() || blocked) return false;
        const auto token = clean_name(code);
        if (account.empty()) error = "请重新登录";
        else if (token.empty()) error = "请输入管理员发放的重置码";
        else if (std::count_if(password.begin(), password.end(),
                 [](unsigned char ch) { return (ch & 0xc0) != 0x80; }) < 12)
            error = "新密码至少需要 12 个字符";
        else if (password != confirmation) error = "两次输入的密码不一致";
        else {
            error.clear();
            job = station::submit_account(fs_api::AccountAction::ResetPassword, account, token, password);
            return true;
        }
        return false;
    }
    bool finish() {
        if (!ready()) return false;
        const auto reply = job.result();
        job = {};
        if (reply.failed || !reply.message.empty()) {
            error = reply.message.empty() ? "更换密码失败，请重试" : reply.message;
            return false;
        }
        clear();
        return true;
    }
#else
    bool active() const { return false; }
    bool ready() const { return false; }
    bool submit(const std::string&, bool) { return false; }
    bool finish() { return false; }
#endif
    void clear() {
        if (active()) return;
        code.clear();
        password.clear();
        confirmation.clear();
        error.clear();
    }
};

} // namespace lab
