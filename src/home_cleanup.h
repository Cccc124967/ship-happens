#pragma once

#include "file_cleanup.h"
#include <future>
#include <optional>
#include <utility>

namespace lab {
// The window owns this work. Only the UI thread reads a completed future,
// while the worker sees the reviewed snapshot, a stop token and a counter.
class CleanupWork {
    std::future<fs_api::CleanupPreview> scan;
    std::future<fs_api::CleanupResult> run;
    std::shared_ptr<fs_api::CleanupPlan> plan;
    std::shared_ptr<std::atomic<int>> processed=std::make_shared<std::atomic<int>>(0);
    std::stop_source cancellation;
public:
    ~CleanupWork() { cancellation.request_stop(); }
    bool busy() const { return scan.valid() || run.valid(); }
    void begin(CleanupStatus& status) {
        if (busy()) return;
        status={};
        plan.reset();
        status.phase=CleanupStatus::loading;
        cancellation=std::stop_source{};
        try { scan=std::async(std::launch::async,fs_api::preview_cleanup,cancellation.get_token()); }
        catch (const std::exception&) {
            status.phase=CleanupStatus::failed;
            status.message="暂时无法读取文件，请重试";
        }
    }
    void submit(CleanupStatus& status,int mask) {
        if (busy() || !plan || status.phase!=CleanupStatus::ready || !status.selected(mask)) return;
        status.total=status.selected(mask);
        status.phase=CleanupStatus::running;
        cancellation=std::stop_source{};
        processed->store(0);
        try {
            run=std::async(std::launch::async,[review=std::move(plan),mask,progress=processed,token=cancellation.get_token()]{
                return fs_api::execute_cleanup(review,mask,*progress,token);
            });
        } catch (const std::exception&) {
            status.phase=CleanupStatus::failed;
            status.message="无法启动清除，请重新统计";
        }
    }
    void stop(CleanupStatus& status) {
        if (busy()) {
            status.stopping=true;
            cancellation.request_stop();
        }
    }
    std::optional<fs_api::CleanupResult> poll(CleanupStatus& status) {
        using namespace std::chrono_literals;
        if (scan.valid() && scan.wait_for(0ms)==std::future_status::ready) {
            try {
                auto preview=scan.get();
                status=std::move(preview.status);
                plan=std::move(preview.plan);
            } catch (const std::exception&) {
                status.phase=CleanupStatus::failed;
                status.message="文件列表读取失败，请重试";
            }
        }
        if (!run.valid()) return {};
        status.processed=processed->load();
        if (run.wait_for(0ms)!=std::future_status::ready) return {};
        fs_api::CleanupResult result;
        status.phase=CleanupStatus::finished;
        try { result=run.get(); }
        catch (const std::exception&) {
            status.message="清除意外中断，请刷新核对实际结果。";
            return result;
        }
        status.message="已确认清除 "+std::to_string(result.removed.size())+" / "+std::to_string(status.total)+" 个云端文件。";
        if (!result.error.empty()) status.message+="\n"+result.error;
        return result;
    }
};
}
