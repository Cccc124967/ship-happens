#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <stop_token>

namespace http {

// One bucket per direction, shared by all file jobs. FIFO admission keeps a
// fast connection from starving the others. WinHTTP calls run outside the lock.
class RateLimit {
    using Clock = std::chrono::steady_clock;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::uint64_t first_ = 0, next_ = 0, rate_ = 0;
    double credit_ = 0;
    Clock::time_point updated_{};

public:
    void set(int kib) {
        const auto rate = static_cast<std::uint64_t>((std::max)(0, kib)) * 1024;
        {
            std::lock_guard lock(mutex_);
            if (rate_ == rate) return;
            rate_ = rate;
            credit_ = 0;
            updated_ = Clock::now();
        }
        changed_.notify_all();
    }

    // Limit the duration of an individual PATCH even at very low speeds.
    std::uint64_t chunk_size(std::uint64_t maximum) {
        std::lock_guard lock(mutex_);
        return rate_ ? (std::min)(rate_, maximum) : maximum;
    }

    std::uint32_t take(std::uint32_t wanted, std::stop_token cancel) {
        std::unique_lock lock(mutex_);
        if (cancel.stop_requested()) return 0;
        if (!rate_) return wanted;
        const auto ticket = next_++;
        changed_.wait(lock, [&] { return ticket == first_; });
        std::uint32_t count = 0;
        while (!cancel.stop_requested()) {
            if (!rate_) { count = wanted; break; }
            const auto now = Clock::now();
            const auto elapsed = std::chrono::duration<double>(now - updated_).count();
            updated_ = now;
            // Aim for a 20 ms quantum. Allow some headroom for late timer
            // wakeups, but don't let idle time accumulate a large burst.
            credit_ = (std::min)(rate_ * .06, credit_ + rate_ * elapsed);
            const auto quantum = (std::min<std::uint64_t>)(wanted, rate_ / 50);
            if (credit_ >= quantum) {
                count = static_cast<std::uint32_t>((std::min<double>)(wanted, credit_));
                credit_ -= count;
                break;
            }
            changed_.wait_for(lock, std::chrono::duration<double>((quantum - credit_) / rate_));
        }
        ++first_;
        lock.unlock();
        changed_.notify_all();
        return count;
    }

    void refund(std::uint32_t unused) {
        if (!unused) return;
        std::lock_guard lock(mutex_);
        if (rate_) credit_ += unused;
    }
};

struct TransferCounters {
    // One writer. Bytes includes verified data from previous attempts, while
    // transferred counts only data sent/received by this worker.
    std::atomic<std::uint64_t> bytes{0}, total{0}, transferred{0};
};

// A borrowed view for a single synchronous request. The job owns the bucket
// and progress counter. Only successful server acknowledgement / local
// publication may move the counter all the way to 1.
struct Transfer {
    RateLimit& limit;
    std::atomic<float>& fraction;
    std::stop_token cancel;
    std::uint64_t size = 0, offset = 0;
    TransferCounters* counters = nullptr;

    void baseline(std::uint64_t existing, std::uint64_t total) const {
        if (counters) {
            counters->total.store(total, std::memory_order_relaxed);
            counters->bytes.store(existing, std::memory_order_relaxed);
        }
        const auto ratio = total ? static_cast<float>(static_cast<double>(existing) / total) : 0.f;
        fraction.store((std::min)(ratio, .999f), std::memory_order_relaxed);
    }

    void report(std::uint64_t bytes, std::uint64_t fallback_size = 0) const {
        const auto total = size ? size : fallback_size;
        if (counters) {
            const auto now = offset + bytes;
            if (total) counters->total.store(total, std::memory_order_relaxed);
            const auto before = counters->bytes.exchange(now, std::memory_order_relaxed);
            if (now > before) counters->transferred.fetch_add(now - before, std::memory_order_relaxed);
        }
        if (!total) return;
        const auto ratio = static_cast<float>(static_cast<double>(offset + bytes) / total);
        if (ratio > fraction.load(std::memory_order_relaxed))
            fraction.store((std::min)(ratio, .999f), std::memory_order_relaxed);
    }
};

} // namespace http
