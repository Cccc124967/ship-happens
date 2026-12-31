#pragma once

#include "catalog.h"
#include "music_source.h"
#include "pdf_dialogs.h"
#include "pdf_source.h"
#include "video_source.h"

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <stop_token>

namespace lab {

struct QuickSource {
    music::Source track;
    station::VideoSource movie;
    relaypdf::Source pdf;
    std::string error;
    bool operator==(const QuickSource&) const = default;
};

#if RELAY_PRODUCTION
// The view owns the request, never the future. Dropping the last UI snapshot
// aborts the transfer at the next read without joining a WinHTTP thread.
struct QuickTicket {
    std::stop_source cancellation;
    std::atomic_bool ready = false;
    QuickSource source;
    ~QuickTicket() { cancellation.request_stop(); }
};

inline void load_quick_source(fs_api::FileEntry file, std::stop_token cancel,
                              std::weak_ptr<QuickTicket> destination) {
    QuickSource result;
    if (cancel.stop_requested()) return;
    try {
        switch (file.type.kind) {
        case station::FileKind::Audio:
            result.error = fs_api::preview_music(file, result.track, cancel);
            break;
        case station::FileKind::Video:
            result.error = fs_api::prepare_video(file, result.movie, cancel);
            break;
        case station::FileKind::Pdf:
            result.error = fs_api::preview_pdf(file, result.pdf, cancel);
            break;
        default: result.error = "暂不支持此格式";
        }
    } catch (const std::exception&) {
        result.error = "无法读取文件，请稍后重试";
    }
    if (auto ticket = destination.lock()) {
        ticket->source = std::move(result);
        ticket->ready.store(true);
    }
}
#endif

struct QuickLoad {
    QuickSource source;
    bool done = false;
#if RELAY_PRODUCTION
    std::shared_ptr<QuickTicket> ticket;
#endif
    bool operator==(const QuickLoad&) const = default;

    void cancel() {
#if RELAY_PRODUCTION
        if (ticket) ticket->cancellation.request_stop();
#endif
    }
    void poll(int id) {
        if (done) return;
#if RELAY_PRODUCTION
        // One in-flight original for the entire sheet, no queue or prefetch.
        static thread_local std::future<void> slot;
        if (ticket) {
            if (!ticket->ready.load()) return;
            source = ticket->source;
            ticket.reset();
        } else {
            if (slot.valid() && slot.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
            try {
                ticket = std::make_shared<QuickTicket>();
                slot = std::async(std::launch::async, load_quick_source, file(id).remote,
                                  ticket->cancellation.get_token(), std::weak_ptr<QuickTicket>(ticket));
                return;
            } catch (const std::exception&) {
                ticket.reset();
                source.error = "暂时无法启动预览";
            }
        }
#else
        if (is_pdf(id)) source.pdf.path = relaypdf::sample_path();
#endif
        done = true;
    }
};
} // namespace lab
