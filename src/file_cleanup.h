#pragma once

#include "cleanup_status.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <unordered_map>
#include <vector>

namespace fs_api {
struct CleanupPlan;
struct CleanupPreview {
    std::shared_ptr<CleanupPlan> plan;
    lab::CleanupStatus status;
};
struct CleanupResult {
    std::vector<std::string> removed;
    std::string error;
};
CleanupPreview preview_cleanup(std::stop_token stop = {});
CleanupResult execute_cleanup(std::shared_ptr<CleanupPlan> plan,int mask,std::atomic<int>& processed,
                              std::stop_token stop = {});
}
