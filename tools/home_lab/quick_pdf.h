#pragma once

#include "catalog.h"
#include "page_motion.h"
#include "pdf_document.h"
#include "pdf_source.h"

#include <atomic>
#include <future>

namespace lab {

// One slot across all quick-preview mounts. Keep the future outside the
// view so switching files never joins a worker or starts a pile of decoders.
inline thread_local std::future<void> quick_pdf_slot;

struct PdfPreviewFrame {
    ImageSource image;
    int page = 0, count = 0;
    bool password = false;
    std::atomic_bool ready = false;

    static void read(relaypdf::Source source, std::shared_ptr<relaypdf::Document> doc,
                     int target, std::weak_ptr<PdfPreviewFrame> destination) {
        ImageSource image;
        int page = 0, count = 0;
        bool password = false;
        try {
            if (destination.expired()) return;
            if (doc->count() || doc->open(source.path)) {
                if (destination.expired()) return;
                count = doc->count();
                page = std::clamp(target, 0, count - 1);
                const auto ratio = doc->aspect(page);
                if (ratio > .005f && ratio < 200.f) {
                    const int width = int(std::round(1440.f * std::min(1.f, ratio)));
                    const auto raster = doc->render(page, width);
                    if (!raster.pixels.empty() && !destination.expired())
                        image = ImageSource::rgba8(raster.width, raster.height, raster.pixels);
                }
            } else {
                password = doc->needs_password();
            }
        } catch (const std::exception&) {
            // A broken page stays navigable when the rest of the file opened.
        }
        if (auto frame = destination.lock()) {
            frame->page = page;
            frame->count = count;
            frame->password = password;
            frame->image = std::move(image);
            frame->ready.store(true);
        }
    }
};

struct QuickPdfState {
    std::shared_ptr<relaypdf::Document> doc;
    std::shared_ptr<PdfPreviewFrame> work;
    ImageSource image, previous;
    relaypdf::PageTurn motion;
    int seen = 0, page = -1, target = 0, count = 0;
    bool password = false;
    bool operator==(const QuickPdfState&) const = default;

    bool pending(int turn) const { return turn != seen || work || page != target || motion.ms; }
    void step(int delta) {
        if (count) target = std::clamp(target + delta, 0, count - 1);
        else if (page < 0) target = std::max(0, target + delta);
    }
    std::string label() const {
        return std::to_string((page < 0 ? target : page) + 1) + "  /  " + std::to_string(count);
    }

    void tick(const relaypdf::Source& file, int turn, float width, bool animate) {
        step(turn - seen);
        seen = turn;
        const auto now = relaypdf::Clock::now();
        motion.sample(now);
        if (!motion.ms) previous = {};
        if (work && work->ready.load()) {
            auto result = std::move(work);
            count = result->count;
            target = std::min(target, std::max(0, count - 1));
            // Ignore intervening pages when arrow keys repeat during a render.
            if (result->page == target) {
                const auto direction = target > page ? 1 : -1;
                page = target;
                password = result->password;
                previous = image;
                image = result->image;
                motion.begin(width, direction, now, animate && image && previous ? duration(260) : 0);
                if (!motion.ms) previous = {};
            }
        }
        if (work || page == target || (motion.ms && motion.progress < .87f)) return;
        if (quick_pdf_slot.valid() &&
            quick_pdf_slot.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        try {
            if (!doc) doc = std::make_shared<relaypdf::Document>();
            work = std::make_shared<PdfPreviewFrame>();
            quick_pdf_slot = std::async(std::launch::async, PdfPreviewFrame::read, file, doc, target,
                                        std::weak_ptr<PdfPreviewFrame>(work));
        } catch (const std::exception&) {
            work.reset();
            page = target = count = 0;
            image = previous = {};
        }
    }
};

} // namespace lab
