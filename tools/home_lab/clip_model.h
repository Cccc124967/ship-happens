#pragma once

#include "svg_icon.h"
#include "virtual_list.h"
#include "../../src/upload_retention.h"
#include <algorithm>
#include <ctime>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#if RELAY_PRODUCTION && !defined(RELAY_ORGANIZER_DEMO)
#include "station_jobs.h"
#endif

namespace lab {

// The API measures UTF-8 bytes. Ignore Unicode whitespace for validation only.
inline bool can_send_clip(std::string_view text) {
    if (text.size() > 8192 || text.find('\0') != text.npos) return false;
    constexpr std::string_view spaces =
        " \n\r\t\v\f\u0085\u00a0\u1680\u2000\u2001\u2002\u2003\u2004\u2005"
        "\u2006\u2007\u2008\u2009\u200a\u2028\u2029\u202f\u205f\u3000";
    for (size_t i = 0; i < text.size();) {
        auto end = i + 1;
        while (end < text.size() && (text[end] & 0xc0) == 0x80) ++end;
        if (spaces.find(text.substr(i, end - i)) == spaces.npos) return true;
        i = end;
    }
    return false;
}

inline std::string clip_status(std::string_view text) {
    if (text.find('\0') != text.npos) return "请移除空字符";
    if (text.size() > 8192) return "超出 " + std::to_string(text.size() - 8192) + " 字节";
    if (!text.empty() && !can_send_clip(text)) return "请输入有效内容";
    return std::to_string(text.size()) + " / 8192 字节";
}

inline std::string clip_time(long long timestamp) {
    if (timestamp <= 0 || timestamp > 32535215999LL) return {};
    const std::time_t time = timestamp;
    std::tm local{};
    char formatted[32]{};
    if (localtime_s(&local, &time) || !std::strftime(formatted, sizeof(formatted), "%Y-%m-%d %H:%M", &local)) return {};
    return formatted;
}

inline std::string clip_lifetime(long long expiry) {
    if (!expiry) return "永久";
    const auto local=clip_time(expiry);
    return local.empty() ? "限时保存" : local + " 到期";
}

struct ClipItem {
    std::string id;
    std::string text;
    std::string when;
    long long expires_at = 0;
    std::string lifetime = clip_lifetime(expires_at);
    bool expired(long long now = std::time(nullptr)) const { return expires_at && expires_at <= now; }
    bool operator==(const ClipItem&) const = default;
};

#if RELAY_PRODUCTION && !defined(RELAY_ORGANIZER_DEMO)
inline constexpr bool clip_sync = true;
// One UI thread owns the signed-in workspace. The sheet can wait for the
// current request without retaining the previous account's job or contents.
inline thread_local std::weak_ptr<station::Job> active_clip_job;
inline bool clip_busy() {
    const auto pending = active_clip_job.lock();
    return pending && !pending->ready();
}
#else
inline constexpr bool clip_sync = false;
inline bool clip_busy() { return false; }
#endif

struct ClipHistory {
    std::string draft;
    std::string pending;
    int asked_at = 0;
    std::string fresh;
    std::string error;
    int revision = 0;
    long long next_expiry = 0;
    // Only the duration and an answer counter cross the modal boundary.
    // A cancelled or blocked sheet must never reuse an earlier choice.
    bool request(const std::string& text,bool ask,int retention,int answer,relay::MeasuredRows& rows) {
        if (busy() || !pending.empty() || !can_send_clip(text)) return false;
        draft=text;
        if (!ask) {
            post(text,retention,rows);
            return false;
        }
        pending=text;
        asked_at=answer;
        return true;
    }
    void resolve(int answer,int retention,relay::MeasuredRows& rows) {
        auto text=std::exchange(pending,{});
        if (!text.empty() && answer!=asked_at) post(text,retention,rows);
    }
#if RELAY_PRODUCTION && !defined(RELAY_ORGANIZER_DEMO)
    std::vector<ClipItem> items;
    std::string sending;
    std::string removing;
    std::shared_ptr<station::Job> job;
    void start(station::Job request) {
        job = std::make_shared<station::Job>(std::move(request));
        active_clip_job = job;
    }
    bool busy() const { return bool(job); }
    bool posting() const { return !sending.empty(); }
    std::string status() const {
        if (posting()) return "正在发送…";
        if (!removing.empty()) return "正在删除…";
        return busy() ? "正在同步…" : error.empty() ? "随账号同步" : error;
    }
    void refresh() {
        if (busy()) return;
        error.clear();
        start(station::list_clips());
    }
    void post(const std::string& text,int retention,relay::MeasuredRows&) {
        if (busy() || !can_send_clip(text) || !station::valid_retention(retention)) return;
        error.clear();
        sending = text;
        start(station::add_clip(text,static_cast<station::UploadRetention>(retention)));
    }
    void remove(const std::string& id,relay::MeasuredRows&) {
        if (busy() || id.empty()) return;
        error.clear();
        removing = id;
        start(station::remove_clip(id));
    }
    void poll(relay::MeasuredRows& rows) {
        if (!job || !job->ready()) return;
        const auto result = job->result();
        job.reset();
        if (!result.failed && result.clips) {
            std::vector<ClipItem> next;
            next.reserve(result.clips->size());
            for (const auto& clip : *result.clips)
                next.push_back({clip.id,clip.content,clip_time(clip.created_at),clip.expires_at});
            replace(std::move(next),rows,posting());
            if (posting()) {
                ++revision;
                fresh = items.empty() || items.front().text != sending ? "" : items.front().id;
            }
        } else {
            error = result.message.empty() ? "同步失败，请刷新" : result.message;
            if (result.list_failed && !removing.empty()) {
                erase(removing,rows);
            }
        }
        // A successful send followed by a failed list refresh must not invite
        // a duplicate send. Never clear a newer draft typed during the request.
        if (posting() && draft == sending && (result.list_failed || (!result.failed && result.clips)))
            draft.clear();
        sending.clear();
        removing.clear();
    }
#else
    int latest = 3;
    std::vector<ClipItem> items{
        {"3", "湖东码头，明早 05:30 集合。记得带上三脚架和备用电池。", "今天  10:42"},
        {"2", "https://relay.example/travel/mist-island", "今天  09:16"},
        {"1", "雾岛配色\n湖水 #7EDACA    晨光 #FFF1C1    日落 #FF8F57", "昨天  22:04"},
    };
    bool busy() const { return false; }
    bool posting() const { return false; }
    std::string status() const { return "仅自己可见  ·  离线演示"; }
    void refresh() {}
    void poll(relay::MeasuredRows&) {}
    void post(const std::string& text,int retention,relay::MeasuredRows& rows) {
        if (!can_send_clip(text) || !station::valid_retention(retention)) return;
        const int days = station::retention_days(static_cast<station::UploadRetention>(retention));
        ++revision;
        fresh = std::to_string(++latest);
        auto next=std::move(items);
        next.insert(next.begin(), ClipItem{fresh,text,"刚刚",days ? std::time(nullptr)+86400LL*days : 0});
        replace(std::move(next),rows,true);
        if (draft==text) draft.clear();
    }
    void remove(const std::string& id,relay::MeasuredRows& rows) { erase(id,rows); }
#endif
    void erase(const std::string& id,relay::MeasuredRows& rows) {
        auto next=items;
        std::erase_if(next, [&](const auto& item) { return item.id==id; });
        replace(std::move(next),rows);
    }
    // One deadline per page. Do not walk the history on every timer tick.
    void expire(relay::MeasuredRows& rows,long long now=std::time(nullptr)) {
        if (next_expiry && now>=next_expiry) replace(items,rows,false,now);
    }
    void replace(std::vector<ClipItem> next,relay::MeasuredRows& rows,bool reset=false,
                 long long now=std::time(nullptr)) {
        next_expiry=0;
        std::erase_if(next,[&](const ClipItem& item) {
            if (item.expired(now)) return true;
            if (item.expires_at && (!next_expiry || item.expires_at<next_expiry))
                next_expiry=item.expires_at;
            return false;
        });
        if (reset) rows.reset(int(next.size()));
        else rows.replace(items,next);
        items=std::move(next);
    }
};

inline const station::SvgIcon& clip_send_icon() {
    static const station::SvgIcon icon{{}, station::icons::from_svg(
        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24' fill='none'"
        " stroke='#11162B' stroke-width='1.6' stroke-linejoin='round'>"
        "<path d='M3 10 21 3l-7 18-3.4-7.6L3 10Zm7.6 3.4L21 3'/></svg>")};
    return icon;
}

} // namespace lab
