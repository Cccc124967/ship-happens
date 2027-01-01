#pragma once

#include "fs_api.h"
#include "login_memory.h"
#include "music_source.h"
#include "pdf_source.h"
#include "transfer_io.h"
#include "video_source.h"

#include <atomic>
#include <future>
#include <memory>
#include <optional>

namespace station {

struct Reply {
    std::string message;
    std::string user;
    std::optional<std::vector<fs_api::FileEntry>> files;
    bool list_failed = false;
    bool signed_out = false;
    std::string share_url;
    std::optional<bool> service_online;
    ::music::Source music;
    relaypdf::Source pdf;
    VideoSource video;
    std::optional<std::vector<fs_api::Folder>> folders;
    std::optional<fs_api::Quota> quota;
    std::optional<std::vector<fs_api::Notice>> notices;
    std::optional<std::vector<fs_api::Clip>> clips;
    std::optional<std::vector<fs_api::Share>> shares;
    std::string share_code;
    bool failed = false;
    long long revoked_share_id = 0;
    // Only a successful folder import publishes these. Includes reused
    // directories and empty leaves, in parent-before-child order.
    std::map<std::string,std::string> folder_ids;
    std::vector<fs_api::Folder> created_folders;
    std::optional<std::vector<fs_api::FileEntry>> public_files;
};

// The worker owns its inputs. Only the UI timer reads the result and updates JMN state.
struct Job {
    std::shared_future<Reply> future;
    std::shared_ptr<std::atomic<float>> fraction;
    std::stop_source cancellation{std::nostopstate};
    std::shared_ptr<http::TransferCounters> counters;
    std::optional<fs_api::FolderSession> folder_session;
    bool active() const { return future.valid(); }
    void cancel() const { auto source = cancellation; source.request_stop(); }
    bool ready() const;
    float progress() const;
    Reply result() const;
};

struct TransferRates {
    http::RateLimit upload, download;
    // Aggregate KiB/s for each direction. Zero removes the corresponding cap.
    void set(int upload_kib, int download_kib) {
        upload.set(upload_kib);
        download.set(download_kib);
    }
};

// One file per job. The workspace coalesces list and quota refreshes.
Job transfer_upload(std::filesystem::path path, std::string folder, UploadRetention retention,
                    std::shared_ptr<TransferRates> rates, std::shared_ptr<fs_api::UploadResume> resume = {});
Job transfer_download(fs_api::FileEntry file, std::filesystem::path path,
                      std::shared_ptr<TransferRates> rates, std::shared_ptr<fs_api::DownloadResume> resume = {});
Job discard_transfer(std::shared_ptr<fs_api::UploadResume> resume);

Job restore();
Job sign_in(std::string account, std::string password);
Job sign_in(login_memory::Form form);
Job submit_account(fs_api::AccountAction action, std::string account, std::string code, std::string password);
Job test_connection();
Job list_files();
Job list_public_files();
Job list_folders();
Job create_folder(std::string name, std::string parent_id = {});
Job prepare_folders(std::string parent_id, std::vector<std::string> paths);
Job quota();
Job list_notices();
Job read_notice(long long id = 0);
Job list_clips();
Job add_clip(std::string content, UploadRetention retention);
Job remove_clip(std::string id);
Job list_shares();
Job revoke_share(long long id);
Job set_retention(fs_api::FileEntry file, bool persistent);
Job set_public(fs_api::FileEntry file, bool publish, bool anonymous = false);
Job upload(std::string path, std::string folder_id = {}, UploadRetention retention = UploadRetention::Month);
Job upload_batch(std::vector<std::filesystem::path> paths, std::string folder_id,
                 UploadRetention retention = UploadRetention::Month);
Job download(fs_api::FileEntry file, std::filesystem::path path);
Job preview_music(fs_api::FileEntry file);
Job preview_video(fs_api::FileEntry file);
Job preview_pdf(fs_api::FileEntry file);
Job open_pdf(fs_api::FileEntry file, std::filesystem::path destination);
Job share(fs_api::FileEntry file, bool requires_code = false, std::string expires_in = {});
Job remove(fs_api::FileEntry file);
Job sign_out();

} // namespace station
