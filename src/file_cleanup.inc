// Included by fs_api.cpp in namespace fs_api. Keep the same authenticated
// session from the initial review through the last DELETE.
struct CleanupPlan {
    Session session;
    std::vector<FileEntry> files;
    std::atomic<bool> consumed{false};
    // GET pages and DELETE share the same server budget (50 per 10 s).
    // Pace both scans and the batch, leaving room for other UI requests.
    int requests=0;
    bool permit(std::stop_token stop) {
        if (++requests>6) {
            std::mutex gate;
            std::condition_variable_any pause;
            std::unique_lock lock(gate);
            pause.wait_for(lock,stop,std::chrono::milliseconds(250),[]{return false;});
        }
        return !stop.stop_requested();
    }
};

namespace {
int cleanup_bucket(const FileEntry& file) {
    if (file.persistent) return -1;
    switch (file.upload_retention_days) {
    case 1: return 0;
    case 7: return 1;
    case 30: return 2;
    default: return -1;
    }
}

std::string cleanup_snapshot(CleanupPlan& plan,std::vector<FileEntry>& files,std::stop_token stop) {
    auto& session=plan.session;
    std::unordered_set<std::string> seen;
    bool invalid=false;
    auto error=session.pages("files?limit=100",[&](const json& item) {
        auto file=session.parse_file(item);
        if (!valid_id(file.id) || !seen.insert(file.id).second) invalid=true;
        else files.push_back(std::move(file));
    },nullptr,[&]{ return plan.permit(stop); });
    if (stop.stop_requested()) return "已停止，未发出清除请求";
    if (!error.empty()) return error;
    std::lock_guard lock(g_mu);
    if (!session.current_locked()) return "登录会话已切换";
    if (invalid) return "文件列表有变化，请刷新后重试";
    return {};
}

bool same_cleanup_file(const FileEntry& a,const FileEntry& b) {
    // Download counters can change without changing a file's identity.
    return a.id==b.id && a.created_at==b.created_at && a.updated_at==b.updated_at &&
        a.upload_retention_days==b.upload_retention_days && a.persistent==b.persistent &&
        a.expires_at==b.expires_at && a.folder_id==b.folder_id && a.name==b.name &&
        a.size_bytes==b.size_bytes && a.is_public==b.is_public && a.shares==b.shares;
}
}

CleanupPreview preview_cleanup(std::stop_token stop) {
    CleanupPreview result;
    auto plan=std::make_shared<CleanupPlan>();
    auto& status=result.status;
    status.message=cleanup_snapshot(*plan,plan->files,stop);
    if (!status.message.empty()) {
        status.phase=stop.stop_requested() ? lab::CleanupStatus::finished : lab::CleanupStatus::failed;
        return result;
    }
    for (const auto& file:plan->files) {
        const int bucket=cleanup_bucket(file);
        if (bucket>=0) ++status.temporary[bucket];
        else if (file.persistent) ++status.permanent;
        else ++status.unknown;
    }
    result.plan=std::move(plan);
    status.phase=lab::CleanupStatus::ready;
    return result;
}

CleanupResult execute_cleanup(std::shared_ptr<CleanupPlan> plan,int mask,std::atomic<int>& processed,std::stop_token stop) {
    CleanupResult result;
    processed=0;
    if (!plan || !lab::CleanupStatus::valid(mask) || plan->consumed.exchange(true))
        return {{},"清除范围已失效，请重新确认"};
    if (stop.stop_requested()) return {{},"已停止后续清除"};
    // Freeze the reviewed IDs. A later upload must never enter this batch,
    // even when the user selected "all". Do not act on incomplete pages.
    std::vector<FileEntry> current;
    result.error=cleanup_snapshot(*plan,current,stop);
    if (!result.error.empty()) return result;
    std::unordered_map<std::string,const FileEntry*> lookup;
    for (const auto& file:current) lookup.emplace(file.id,&file);
    int skipped=0;
    for (const auto& file:plan->files) {
        const int bucket=cleanup_bucket(file);
        if (mask!=8 && (bucket<0 || !(mask&(1<<bucket)))) continue;
        if (stop.stop_requested()) { result.error="已停止后续清除"; break; }
        const auto found=lookup.find(file.id);
        if (found==lookup.end() || !same_cleanup_file(file,*found->second)) {
            ++skipped;
            ++processed;
            continue;
        }
        // Never retry an uncertain DELETE.
        if (!plan->permit(stop)) { result.error="已停止后续清除"; break; }
        http::Response response;
        auto error=plan->session.send(response,"DELETE","files/"+url_part(file.id));
        ++processed;
        if (error.empty() && response.status==204) {
            result.removed.push_back(file.id);
        } else {
            result.error=error.empty() ? "服务端未确认删除结果" : std::move(error);
            if (!response.transport_ok() || (response.status!=403 && response.status!=404)) break;
        }
    }
    if (skipped && result.error.empty()) result.error="已跳过 "+std::to_string(skipped)+" 个发生变化的文件";
    return result;
}
