#pragma once

#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

namespace relaypdf {
// Requests contain no UI objects. JMN starts the dialog after the click
// has returned and delivers the result on a later UI tick.
enum class PickKind { None, Open, Save, Folder };
struct PickRequest {
    PickKind kind=PickKind::None;
    std::filesystem::path suggested;
    bool pdf_only=true;
    bool active() const { return kind!=PickKind::None; }
    bool saving() const { return kind==PickKind::Save; }
    bool operator==(const PickRequest&) const = default;
};
struct PickResult {
    std::filesystem::path file; // Empty on cancellation or error.
    bool failed=false;
    std::vector<std::filesystem::path> uploads;
};
PickRequest pick_open();
PickRequest pick_save(const std::filesystem::path& suggested);
PickRequest pick_folder(const std::string& current);
std::string folder_text(const PickResult& result);

struct PickTask;
class Picker {
    std::shared_ptr<PickTask> task;
public:
    bool operator==(const Picker&) const = default;
    bool active() const { return bool(task); }
    void start(void* owner,PickRequest request);
    std::optional<PickResult> poll();
};
bool picker_active();
std::filesystem::path sample_path();
} // namespace relaypdf
