#pragma once

#include "organizer_scan.h"
#include "transfer_queue.h"

namespace station {
inline FolderBatch folder_batch(const organizer::UploadPlan& plan) {
    FolderBatch batch;
    if (!plan.preview || !plan.error.empty()) return batch;
    batch.directories.reserve(plan.folders);
    batch.files.reserve(plan.files);
    for (const auto& item:*plan.preview) {
        if (item.directory) batch.directories.push_back(item.path);
        else if (item.size) batch.files.push_back({item.local,item.path,item.stamp});
    }
    return batch;
}
} // namespace station
