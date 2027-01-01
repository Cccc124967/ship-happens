#include "station_jobs.h"

#include <chrono>
#include <type_traits>
#include <utility>

namespace station {
namespace {

template<class Work>
Job start(Work work) {
    return {std::async(std::launch::async, std::move(work)).share(), {}};
}

Reply failure(std::string message) {
    Reply reply{std::move(message)};
    reply.failed = true;
    return reply;
}

// Each supplemental list has its own job and error state. No request for
// notices, quota, folders or clips is needed to publish the file snapshot.
template<class T>
Reply read(std::optional<T> Reply::*field, std::string (*fetch)(T&), std::optional<std::string> write_error = {}) {
    if (write_error && !write_error->empty()) return failure(std::move(*write_error));
    T data;
    auto error = fetch(data);
    if (!error.empty()) {
        auto reply = failure(write_error ? "操作已完成，但刷新失败：" + error : std::move(error));
        // The clipboard owns its own list. Failed side panels must not set
        // the file browser's error flag or hide a successful file snapshot.
        reply.list_failed = std::is_same_v<T, std::vector<fs_api::Clip>>;
        return reply;
    }
    Reply reply;
    reply.*field = std::move(data);
    return reply;
}

Reply read_files(std::string message = {}) {
    Reply reply{std::move(message)};
    std::vector<fs_api::FileEntry> files;
    auto error = fs_api::refresh_files(&files);
    if (error.empty()) {
        reply.files = std::move(files);
    } else {
        if (!reply.message.empty()) reply.message += "  ·  ";
        reply.message += error;
        reply.list_failed = true;
        reply.failed = true;
    }
    return reply;
}

bool send_file(const std::string& path, const std::string& folder, UploadRetention retention, auto on_progress) {
    if (!fs_api::upload_begin(path,folder,retention)) return false;
    for (;;) {
        fs_api::upload_step();
        const bool done = fs_api::upload_done();
        if (done && !fs_api::upload_succeeded()) return false;
        on_progress(fs_api::upload_progress());
        if (done) return true;
    }
}

std::string utf8_path(const std::filesystem::path& path) {
    const auto utf8 = path.u8string();
    return {utf8.begin(),utf8.end()};
}

template<class Work>
Job start_transfer(std::shared_ptr<TransferRates> rates, http::RateLimit TransferRates::*direction, Work work) {
    if (!rates) rates = std::make_shared<TransferRates>();
    auto fraction = std::make_shared<std::atomic<float>>(0.f);
    std::stop_source cancellation;
    auto counters = std::make_shared<http::TransferCounters>();
    auto job = start([rates = std::move(rates), direction, fraction, counters, cancel = cancellation.get_token(),
                      work = std::move(work)] {
        if (cancel.stop_requested()) return failure("已取消");
        http::Transfer transfer{(*rates).*direction, *fraction, cancel};
        transfer.counters = counters.get();
        auto result = work(transfer);
        if (!result.failed) fraction->store(1.f, std::memory_order_relaxed);
        return result;
    });
    job.fraction = std::move(fraction);
    job.cancellation = std::move(cancellation);
    job.counters = std::move(counters);
    return job;
}

} // namespace

bool Job::ready() const {
    return active() && future.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

float Job::progress() const {
    return fraction ? fraction->load(std::memory_order_relaxed) : 0.0f;
}

Reply Job::result() const {
    try {
        const auto& reply = future.get();
        if (folder_session && !folder_session->current()) return failure("登录会话已切换，请重新选择目录");
        return reply;
    } catch (const std::exception& error) {
        return failure(std::string("操作失败：") + error.what());
    }
}

Job restore() {
    return start([] {
        auto session = fs_api::restore_session();
        Reply reply;
        reply.service_online = session.service_online;
        reply.failed = session.expired;
        reply.user = std::move(session.user);
        return reply;
    });
}

Job sign_in(std::string account, std::string password) {
    return start([account = std::move(account), password = std::move(password)] {
        Reply reply{fs_api::login(account, password)};
        reply.failed = !reply.message.empty();
        if (reply.message.empty()) reply.user = fs_api::current_user();
        return reply;
    });
}

Job sign_in(login_memory::Form form) {
    return start([form=std::move(form)]() mutable {
        Reply reply;
        auto error=fs_api::login(form,reply.message);
        form.clear_password();
        if (!error.empty()) return failure(std::move(error));
        reply.user=fs_api::current_user();
        return reply;
    });
}

Job submit_account(fs_api::AccountAction action, std::string account, std::string code, std::string password) {
    return start([action, account = std::move(account), code = std::move(code), password = std::move(password)] {
        Reply reply;
        auto error = fs_api::submit_account(action, account, code, password, &reply.message);
        return error.empty() ? std::move(reply) : failure(std::move(error));
    });
}

Job test_connection() {
    return start([] {
        Reply reply;
        const auto probe = fs_api::ping();
        reply.service_online = probe.online;
        reply.failed = !probe.online;
        // 探测失败时把底层原因带上去，UI 才有东西可显示，而不是一句「服务异常」。
        if (!probe.online) reply.message = probe.message;
        return reply;
    });
}
Job list_files() { return start([] { return read_files(); }); }
Job list_public_files() { return start([] { return read(&Reply::public_files,fs_api::list_public_files); }); }
Job list_folders() { return start([] { return read(&Reply::folders,fs_api::list_folders); }); }
Job quota() { return start([] { return read(&Reply::quota,fs_api::quota); }); }
Job list_notices() { return start([] { return read(&Reply::notices,fs_api::list_notices); }); }
Job list_clips() { return start([] { return read(&Reply::clips,fs_api::list_clips); }); }
Job list_shares() { return start([] { return read(&Reply::shares,fs_api::list_shares); }); }

Job create_folder(std::string name, std::string parent_id) {
    return start([name = std::move(name), parent = std::move(parent_id)] {
        return read(&Reply::folders,fs_api::list_folders,fs_api::create_folder(name,parent));
    });
}

Job prepare_folders(std::string parent_id, std::vector<std::string> paths) {
    fs_api::FolderSession session;
    std::stop_source cancellation;
    auto job = start([session, parent = std::move(parent_id), paths = std::move(paths),
                      cancel = cancellation.get_token()] {
        Reply reply;
        auto error = session.prepare(parent, paths, reply.folder_ids, reply.created_folders, cancel);
        return error.empty() ? std::move(reply) : failure(std::move(error));
    });
    job.folder_session = session;
    job.cancellation = std::move(cancellation);
    return job;
}

Job read_notice(long long id) {
    return start([id] { return read(&Reply::notices,fs_api::list_notices,fs_api::read_notice(id)); });
}

Job add_clip(std::string content, UploadRetention retention) {
    return start([content=std::move(content),retention] {
        return read(&Reply::clips,fs_api::list_clips,fs_api::add_clip(content,retention));
    });
}

Job remove_clip(std::string id) {
    return start([id=std::move(id)] {
        return read(&Reply::clips,fs_api::list_clips,fs_api::remove_clip(id));
    });
}

Job revoke_share(long long id) {
    return start([id] {
        const auto error=fs_api::revoke_share(id);
        auto reply=read(&Reply::shares,fs_api::list_shares,error);
        // A failed refresh must not bring back a successfully revoked link.
        if (error.empty()) reply.revoked_share_id=id;
        return reply;
    });
}

Job set_retention(fs_api::FileEntry file, bool persistent) {
    return start([file = std::move(file), persistent] {
        auto error = fs_api::set_retention(file,persistent);
        if (!error.empty()) return failure(std::move(error));
        return read_files(persistent ? "已设为长期保留" : "已恢复临时保留");
    });
}

Job set_public(fs_api::FileEntry file, bool publish, bool anonymous) {
    return start([file = std::move(file), publish, anonymous] {
        auto error = fs_api::set_public(file,publish,anonymous);
        if (!error.empty()) return failure(std::move(error));
        return read_files(!publish ? "已收回公开" : anonymous ? "已匿名发布到公开区" : "已发布到公开区");
    });
}

Job upload(std::string path, std::string folder_id, UploadRetention retention) {
    auto fraction = std::make_shared<std::atomic<float>>(0.0f);
    auto job = start([path = std::move(path), folder = std::move(folder_id), retention, fraction] {
        const auto ok = send_file(path,folder,retention,[&](float progress) {
            fraction->store(progress, std::memory_order_relaxed);
        });
        return ok ? read_files(fs_api::upload_status()) : failure(fs_api::upload_status());
    });
    job.fraction = std::move(fraction);
    return job;
}

Job upload_batch(std::vector<std::filesystem::path> paths, std::string folder_id, UploadRetention retention) {
    auto fraction = std::make_shared<std::atomic<float>>(0.0f);
    auto job = start([paths = std::move(paths), folder = std::move(folder_id), retention, fraction] {
        namespace fs = std::filesystem;
        if (paths.empty()) return failure("请拖入文件");
        // Validate the entire drop before starting a transfer. Never expand folders.
        std::vector<double> sizes;
        double total = 0;
        for (const auto& path : paths) {
            std::error_code ec;
            const auto status = fs::symlink_status(path,ec);
            if (ec) return failure("无法读取文件：" + utf8_path(path.filename()));
            if (!fs::is_regular_file(status)) return failure("仅支持普通文件，请移除文件夹或链接后重试");
            const auto size = fs::file_size(path,ec);
            if (ec) return failure("无法读取文件：" + utf8_path(path.filename()));
            if (!size) return failure("不能上传空文件：" + utf8_path(path.filename()));
            sizes.push_back(static_cast<double>(size));
            total += sizes.back();
        }

        // fs_api keeps its stream and upload session on this worker thread.
        double completed = 0;
        const auto count = std::to_string(paths.size());
        for (std::size_t i = 0; i < paths.size(); ++i) {
            const auto ok = send_file(utf8_path(paths[i]),folder,retention,[&](float progress) {
                fraction->store(static_cast<float>((completed + sizes[i]*progress)/total), std::memory_order_relaxed);
            });
            if (!ok) {
                auto message = "已上传 " + std::to_string(i) + "/" + count + "，已停止 · " +
                               utf8_path(paths[i].filename()) + " · " + fs_api::upload_status();
                if (!i) return failure(std::move(message));
                auto reply = read_files(std::move(message));
                reply.failed = true;
                return reply;
            }
            completed += sizes[i];
        }
        return read_files("已上传 " + count + " 个文件");
    });
    job.fraction = std::move(fraction);
    return job;
}

Job download(fs_api::FileEntry file, std::filesystem::path path) {
    return transfer_download(std::move(file), std::move(path), {});
}

Job transfer_upload(std::filesystem::path path, std::string folder, UploadRetention retention,
                    std::shared_ptr<TransferRates> rates, std::shared_ptr<fs_api::UploadResume> resume) {
    return start_transfer(std::move(rates), &TransferRates::upload,
        [path = std::move(path), folder = std::move(folder), retention, resume](http::Transfer& transfer) {
            if (resume) {
                resume->capacity_limited = false;
                auto error = fs_api::upload_resumable(path, folder, retention, *resume, transfer);
                return error.empty() ? Reply{"上传完成"} : failure(std::move(error));
            }
            if (!fs_api::upload_begin(utf8_path(path), folder, retention))
                return failure(fs_api::upload_status());
            while (!fs_api::upload_done()) fs_api::upload_step(&transfer);
            return fs_api::upload_succeeded() ? Reply{fs_api::upload_status()} : failure(fs_api::upload_status());
        });
}

Job discard_transfer(std::shared_ptr<fs_api::UploadResume> resume) {
    return start([resume] {
        auto error = fs_api::discard_upload(*resume);
        return error.empty() ? Reply{} : failure(std::move(error));
    });
}

Job transfer_download(fs_api::FileEntry file, std::filesystem::path path, std::shared_ptr<TransferRates> rates,
                      std::shared_ptr<fs_api::DownloadResume> resume) {
    return start_transfer(std::move(rates), &TransferRates::download,
        [file = std::move(file), path = std::move(path), resume](http::Transfer& transfer) {
            if (file.size_bytes > 0) transfer.size = static_cast<std::uint64_t>(file.size_bytes);
            bool success = false;
            if (resume) resume->capacity_limited = false;
            auto message = fs_api::download_to(file, path, &success, &transfer, resume.get());
            return success ? Reply{std::move(message)} : failure(std::move(message));
        });
}

Job preview_music(fs_api::FileEntry file) {
    return start([file = std::move(file)] {
        Reply reply;
        reply.message = fs_api::prepare_music(file, reply.music);
        reply.failed = !reply.message.empty();
        return reply;
    });
}

Job preview_video(fs_api::FileEntry file) {
    return start([file = std::move(file)] {
        Reply reply;
        reply.message = fs_api::prepare_video(file,reply.video);
        reply.failed = !reply.message.empty();
        return reply;
    });
}

Job preview_pdf(fs_api::FileEntry file) {
    return start([file = std::move(file)] {
        Reply reply;
        reply.message = fs_api::preview_pdf(file, reply.pdf);
        reply.failed = !reply.message.empty();
        return reply;
    });
}

Job open_pdf(fs_api::FileEntry file, std::filesystem::path destination) {
    return start([file = std::move(file), destination = std::move(destination)] {
        Reply reply;
        reply.message = fs_api::prepare_pdf(file, destination, reply.pdf.path);
        reply.failed = !reply.message.empty();
        return reply;
    });
}

Job share(fs_api::FileEntry file, bool requires_code, std::string expires_in) {
    return start([file = std::move(file), requires_code, expires = std::move(expires_in)] {
        Reply reply;
        reply.message = fs_api::create_share_link(file, reply.share_url,requires_code,expires,&reply.share_code);
        reply.failed = !reply.message.empty();
        return reply;
    });
}

Job remove(fs_api::FileEntry file) {
    return start([file = std::move(file)] {
        bool success = false;
        auto message = fs_api::delete_file(file,&success);
        return success ? read_files(std::move(message)) : failure(std::move(message));
    });
}

Job sign_out() {
    return start([] {
        Reply reply{fs_api::logout()};
        reply.signed_out = true;
        return reply;
    });
}

} // namespace station
