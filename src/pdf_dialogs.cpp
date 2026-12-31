#include "pdf_dialogs.h"

#include <windows.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <atomic>
#include <cwchar>
#include <memory>
#include <system_error>
#include <thread>
#include <utility>

namespace relaypdf {
struct PickTask {
    PickResult result;
    std::atomic_bool ready{false};
};

namespace {
namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

thread_local std::weak_ptr<PickTask> pending;

// The shell pumps this timer on its own STA, including while Show is modal.
// A retired view can drop its task without waiting for a dialog to close.
HRESULT show(IFileDialog& dialog,HWND owner,const std::weak_ptr<PickTask>& task) {
    if(task.expired() || !IsWindow(owner))return E_ABORT;
    struct Watch;
    static thread_local Watch* current=nullptr;
    struct Watch {
        IFileDialog& dialog;
        HWND owner;
        const std::weak_ptr<PickTask>& task;
        UINT_PTR timer=0;
        ~Watch(){
            current=nullptr;
            if(timer)KillTimer(nullptr,timer);
        }
    } watch{dialog,owner,task};
    watch.timer=SetTimer(nullptr,0,100,[](HWND,UINT,UINT_PTR id,DWORD){
        auto* w=current;
        if(w && w->timer==id && (w->task.expired() || !IsWindow(w->owner))){
            current=nullptr;
            w->dialog.Close(HRESULT_FROM_WIN32(ERROR_CANCELLED));
        }
    });
    if(!watch.timer)return E_FAIL;
    current=&watch;
    return dialog.Show(owner);
}

PickResult choose(HWND owner,const PickRequest& request,const std::weak_ptr<PickTask>& task) {
    const bool save=request.saving();
    const auto& suggested=request.suggested;
    const PickResult error{{},true};
    ComPtr<IFileDialog> dialog;
    if (FAILED(CoCreateInstance(save ? CLSID_FileSaveDialog : CLSID_FileOpenDialog,
                                nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))))
        return error;

    const COMDLG_FILTERSPEC type=request.pdf_only ? COMDLG_FILTERSPEC{L"PDF 文档 (*.pdf)", L"*.pdf"}
                                                : COMDLG_FILTERSPEC{L"所有文件", L"*.*"};
    FILEOPENDIALOGOPTIONS options{};
    const bool folder=request.kind==PickKind::Folder;
    const bool upload=!save && !folder && !request.pdf_only;
    const auto mode = folder ? FOS_PICKFOLDERS : save ? (request.pdf_only ? FOS_STRICTFILETYPES : 0) | FOS_OVERWRITEPROMPT | FOS_NOREADONLYRETURN
                           : FOS_FILEMUSTEXIST | (upload ? FOS_ALLOWMULTISELECT : 0);
    if (FAILED(dialog->GetOptions(&options)) ||
        FAILED(dialog->SetOptions(options | mode | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST |
                                  FOS_NOCHANGEDIR | FOS_DONTADDTORECENT)) ||
        (!folder && FAILED(dialog->SetFileTypes(1, &type))) || (request.pdf_only && FAILED(dialog->SetDefaultExtension(L"pdf"))))
        return error;
    dialog->SetTitle(folder ? L"选择下载目录" : request.pdf_only ? (save ? L"PDF 另存为" : L"打开 PDF") : (save ? L"保存到" : L"选择要上传的文件"));
    if (folder && suggested.is_absolute()) {
        ComPtr<IShellItem> dir;
        if (SUCCEEDED(SHCreateItemFromParsingName(suggested.c_str(),nullptr,IID_PPV_ARGS(&dir))))
            dialog->SetFolder(dir.Get());
    }
    if (save) {
        auto name = suggested.filename();
        if (name.empty()) name = request.pdf_only ? L"文档.pdf" : L"download.bin";
        if (request.pdf_only) name.replace_extension(L".pdf");
        dialog->SetFileName(name.c_str());
        if (suggested.is_absolute()) {
            ComPtr<IShellItem> dir;
            if (SUCCEEDED(SHCreateItemFromParsingName(suggested.parent_path().c_str(),
                                                       nullptr, IID_PPV_ARGS(&dir))))
                dialog->SetFolder(dir.Get());
        }
    }

    ComPtr<IShellItem> result;
    PWSTR raw = nullptr;
    const HRESULT hr=show(*dialog.Get(),owner,task);
    if(hr==HRESULT_FROM_WIN32(ERROR_CANCELLED))return {};
    if (upload) {
        ComPtr<IFileOpenDialog> open;
        ComPtr<IShellItemArray> items;
        DWORD count=0;
        if (FAILED(hr) || FAILED(dialog.As(&open)) || FAILED(open->GetResults(&items)) ||
            FAILED(items->GetCount(&count)) || !count) return error;
        PickResult picked;
        for (DWORD i=0;i<count;++i) {
            ComPtr<IShellItem> item;
            if (FAILED(items->GetItemAt(i,&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH,&raw))) return error;
            const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> release(raw,CoTaskMemFree);
            picked.uploads.emplace_back(raw);
        }
        return picked;
    }
    if(FAILED(hr) || FAILED(dialog->GetResult(&result)) ||
       FAILED(result->GetDisplayName(SIGDN_FILESYSPATH, &raw))) return error;
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> release(raw, CoTaskMemFree);
    fs::path picked(raw);
    // Never change the path after Windows has checked it for overwriting.
    if (request.pdf_only && _wcsicmp(picked.extension().c_str(), L".pdf") != 0) return error;
    return {std::move(picked)};
}
} // namespace

PickRequest pick_open() { return {PickKind::Open,{}}; }
PickRequest pick_save(const fs::path& suggested) { return {PickKind::Save,suggested}; }
PickRequest pick_folder(const std::string& current) { return {PickKind::Folder,fs::u8path(current),false}; }
std::string folder_text(const PickResult& result) {
    auto u=result.file.u8string();
    return {u.begin(),u.end()};
}
bool picker_active() { return !pending.expired(); }

void Picker::start(void* parent,PickRequest request) {
    if(active() || !request.active())return;
    task=std::make_shared<PickTask>();
    const HWND owner=static_cast<HWND>(parent);
    if(owner && !picker_active()){
        pending=task;
        // No view pointers, stack references or blocking join on the owner.
        // A modal cross-thread owner must keep pumping its full input queue.
        try {
            std::thread([owner,request=std::move(request),reply=pending] {
                PickResult result{{},true};
                if(SUCCEEDED(CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))){
                    try { result=choose(owner,request,reply); } catch(...) {}
                    CoUninitialize();
                }
                if(auto state=reply.lock()){
                    state->result=std::move(result);
                    state->ready.store(true,std::memory_order_release);
                }
            }).detach();
            return;
        } catch(const std::system_error&) {}
    }
    task->result.failed=true;
    task->ready=true;
}

std::optional<PickResult> Picker::poll() {
    if(!task || !task->ready.load(std::memory_order_acquire))return std::nullopt;
    auto result=std::move(task->result);
    if(pending.lock()==task)pending.reset();
    task.reset();
    return result;
}

std::filesystem::path sample_path() {
    std::wstring exe(32768, L'\0');
    const auto n = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
    if (!n || n >= exe.size()) return {};
    exe.resize(n);
    return std::filesystem::path(exe).parent_path() / L"流光计划.pdf";
}
} // namespace relaypdf
