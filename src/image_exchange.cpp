#include "image_exchange.h"
#include "upload_path.h"

#include <ole2.h>
#include <shlobj.h>
#include <wincodec.h>
#include <wrl/implements.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

namespace station::image_exchange {
namespace fs = std::filesystem;
namespace wrl = Microsoft::WRL;
using Bytes = std::vector<BYTE>;

struct Image {
    fs::path path;
    UploadStamp stamp{};
    Bytes original, png, v5, legacy, effect;
};

namespace {
thread_local bool dragging = false;
struct CloseFile { void operator()(HANDLE h) const { CloseHandle(h); } };
using File = std::unique_ptr<void, CloseFile>;

// A file name from the server must never turn into a device, stream, share
// or junction. Keep the file read-locked during decoding and each handoff.
File open_file(const fs::path& path, UploadStamp& stamp) {
    if (!path.is_absolute() || path.root_name().native().size() != 2 ||
        !path.has_filename() || path.native().size() >= 32767) return {};
    auto parent = path.root_path();
    const auto drive = GetDriveTypeW(parent.c_str());
    if (drive != DRIVE_FIXED && drive != DRIVE_REMOVABLE) return {};
    for (const auto& part : path.relative_path()) {
        if (!fs_api::checkpoint::regular_name(part.native())) return {};
        parent /= part;
        const auto attrs = GetFileAttributesW(parent.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return {};
    }
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    File file(h);
    if (!fs_api::read_upload_stamp(h, stamp)) return {};
    return file;
}

File reopen(const Ready& image) {
    if (!image) return {};
    UploadStamp stamp{};
    auto file = open_file(image->path, stamp);
    if (!file || stamp != image->stamp) return {};
    return file;
}

DWORD little32(const BYTE* p) {
    DWORD result;
    std::memcpy(&result, p, sizeof(result));
    return result;
}

bool webp_pixels(const BYTE* chunk, size_t available) {
    if (available < 8) return false;
    const size_t size = little32(chunk + 4);
    if (size > available - 8) return false;
    const BYTE* body = chunk + 8;
    if (!std::memcmp(chunk, "VP8L", 4))
        return size > 5 && body[0] == 0x2f && !(body[4] & 0xe0);
    if (std::memcmp(chunk, "VP8 ", 4) || size <= 10 || (body[0] & 1) ||
        std::memcmp(body + 3, "\x9d\x01\x2a", 3)) return false;
    const auto dimensions = little32(body + 6);
    return (dimensions & 0x3fff) && (dimensions & 0x3fff0000);
}

// Check the RIFF envelope and an actual image chunk even if no WebP codec
// is installed. Do not offer arbitrary RIFF files under a renamed extension.
bool webp(const Bytes& bytes) {
    const auto* p = bytes.data();
    if (bytes.size() < 20 || std::memcmp(p, "RIFF", 4) || little32(p + 4) != bytes.size() - 8 ||
        std::memcmp(p + 8, "WEBP", 4)) return false;
    bool pixels = false, animation = false;
    for (size_t at = 12; at < bytes.size();) {
        if (bytes.size() - at < 8) return false;
        const BYTE* chunk = p + at;
        const size_t n = little32(chunk + 4);
        const BYTE* body = chunk + 8;
        if (n + (n & 1) > bytes.size() - at - 8) return false;
        if (!std::memcmp(chunk, "VP8 ", 4) || !std::memcmp(chunk, "VP8L", 4)) {
            if (pixels || !webp_pixels(chunk, n + 8)) return false;
            pixels = true;
        } else if (!std::memcmp(chunk, "VP8X", 4) && at == 12 && n == 10) {
            animation = (body[0] & 2) != 0;
        } else if (!std::memcmp(chunk, "ANMF", 4) && animation && n > 24) {
            size_t frame = 16;
            if (!std::memcmp(body + frame, "ALPH", 4)) {
                const size_t alpha = little32(body + frame + 4);
                frame += 8 + alpha + (alpha & 1);
            }
            if (frame > n || !webp_pixels(body + frame, n - frame)) return false;
            pixels = true;
        } else if (at == 12) return false;
        at += 8 + n + (n & 1);
    }
    return pixels;
}

const CLSID* codec(std::string_view ext, const Bytes& data) {
    if (data.size() < 14) return nullptr;
    const auto* p = data.data();
    const auto* end = p + data.size();
    if (ext == "png" || ext == "apng") {
        if (data.size() >= 45 && !std::memcmp(p, "\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16) &&
            !std::memcmp(end - 12, "\0\0\0\0IEND\xae\x42\x60\x82", 12)) return &CLSID_WICPngDecoder;
    } else if (ext == "gif") {
        if ((!std::memcmp(p, "GIF87a", 6) || !std::memcmp(p, "GIF89a", 6)) && data.back() == 0x3b)
            return &CLSID_WICGifDecoder;
    } else if (ext == "bmp") {
        if (!std::memcmp(p, "BM", 2) && little32(p + 2) == data.size() && little32(p + 10) < data.size())
            return &CLSID_WICBmpDecoder;
    } else if (ext == "webp") {
        if (webp(data)) return &CLSID_WICWebpDecoder;
    } else if (supported_extension(ext) && !std::memcmp(p, "\xff\xd8\xff", 3) &&
               end[-2] == 0xff && end[-1] == 0xd9) return &CLSID_WICJpegDecoder;
    return nullptr;
}

bool within_limit(UINT w, UINT h) {
    return w && h && w <= 16384 && h <= 16384 && std::uint64_t(w) * h <= 16 * 1024 * 1024;
}

WICBitmapTransformOptions orientation(IWICBitmapFrameDecode* frame) {
    wrl::ComPtr<IWICMetadataQueryReader> reader;
    if (FAILED(frame->GetMetadataQueryReader(&reader))) return WICBitmapTransformRotate0;
    PROPVARIANT value{};
    const auto hr = reader->GetMetadataByName(L"/app1/ifd/{ushort=274}", &value);
    const int index = SUCCEEDED(hr) && value.vt == VT_UI2 ? value.uiVal : 0;
    PropVariantClear(&value);
    constexpr int flip = WICBitmapTransformFlipHorizontal;
    constexpr int map[]{0, 0, flip, WICBitmapTransformRotate180, WICBitmapTransformFlipVertical,
                        WICBitmapTransformRotate90 | flip, WICBitmapTransformRotate90,
                        WICBitmapTransformRotate270 | flip, WICBitmapTransformRotate270};
    return static_cast<WICBitmapTransformOptions>(index < 9 ? map[index] : 0);
}

// Decode only the first frame through the specific Windows codec. No arbitrary
// WIC handler discovery, file associations, remote URLs or vector rendering.
bool decode(const CLSID& id, Bytes& bytes, Image& image, UINT& w, UINT& h) {
    wrl::ComPtr<IWICImagingFactory> factory;
    wrl::ComPtr<IWICStream> stream;
    wrl::ComPtr<IWICBitmapDecoder> decoder;
    wrl::ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) ||
        FAILED(factory->CreateStream(&stream)) ||
        FAILED(stream->InitializeFromMemory(bytes.data(), DWORD(bytes.size())))) return false;
    const HRESULT created = CoCreateInstance(id, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&decoder));
    if (created == REGDB_E_CLASSNOTREG && id == CLSID_WICWebpDecoder) return true;
    if (FAILED(created) || FAILED(decoder->Initialize(stream.Get(), WICDecodeMetadataCacheOnDemand)) ||
        FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&w, &h)) || !w || !h) return false;
    if (!within_limit(w, h)) return true;
    if (id == CLSID_WICGifDecoder &&
        !within_limit(bytes[6] | bytes[7] << 8, bytes[8] | bytes[9] << 8)) return true;
    wrl::ComPtr<IWICBitmapFlipRotator> rotated;
    IWICBitmapSource* source = frame.Get();
    if (id == CLSID_WICJpegDecoder) {
        const auto turn = orientation(frame.Get());
        if (turn != WICBitmapTransformRotate0) {
            if (FAILED(factory->CreateBitmapFlipRotator(&rotated)) ||
                FAILED(rotated->Initialize(source, turn)) || FAILED(rotated->GetSize(&w, &h)) ||
                !within_limit(w, h)) return false;
            source = rotated.Get();
        }
    }
    wrl::ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(source, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                                     nullptr, 0, WICBitmapPaletteTypeCustom))) return false;
    image.v5.resize(sizeof(BITMAPV5HEADER) + w * h * 4);
    return SUCCEEDED(converter->CopyPixels(nullptr, 4 * w, w * h * 4, image.v5.data() + sizeof(BITMAPV5HEADER)));
}

bool encode_png(BYTE* pixels, UINT w, UINT h, Bytes& png) {
    wrl::ComPtr<IStream> stream;
    wrl::ComPtr<IWICBitmapEncoder> encoder;
    wrl::ComPtr<IWICBitmapFrameEncode> frame;
    auto format = GUID_WICPixelFormat32bppBGRA;
    STATSTG stat{};
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) ||
        FAILED(CoCreateInstance(CLSID_WICPngEncoder, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&encoder))) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) ||
        FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)) ||
        FAILED(frame->SetSize(w, h)) || FAILED(frame->SetPixelFormat(&format)) ||
        format != GUID_WICPixelFormat32bppBGRA || FAILED(frame->WritePixels(h, w * 4, w * h * 4, pixels)) ||
        FAILED(frame->Commit()) || FAILED(encoder->Commit()) ||
        FAILED(stream->Stat(&stat, STATFLAG_NONAME)) || !stat.cbSize.QuadPart ||
        stat.cbSize.QuadPart > 70 * 1024 * 1024 || FAILED(stream->Seek({}, STREAM_SEEK_SET, nullptr))) return false;
    png.resize(stat.cbSize.LowPart);
    ULONG read = 0;
    return SUCCEEDED(stream->Read(png.data(), ULONG(png.size()), &read)) && read == png.size();
}

bool bitmaps(Image& image, UINT w, UINT h) {
    BITMAPV5HEADER header{};
    header.bV5Size = sizeof(header);
    header.bV5Width = w;
    header.bV5Height = h;
    header.bV5Planes = 1;
    header.bV5BitCount = 32;
    header.bV5Compression = BI_BITFIELDS;
    header.bV5SizeImage = w * h * 4;
    header.bV5RedMask = 0xff0000;
    header.bV5GreenMask = 0xff00;
    header.bV5BlueMask = 0xff;
    header.bV5AlphaMask = 0xff000000;
    header.bV5CSType = LCS_sRGB;
    header.bV5Intent = LCS_GM_IMAGES;
    std::memcpy(image.v5.data(), &header, sizeof(header));
    BYTE* pixels = image.v5.data() + sizeof(header);
    if (!encode_png(pixels, w, h, image.png)) return false;
    // Positive DIB heights are bottom-up. Older consumers ignore alpha, so
    // supply a separate padded 24-bit image composited against white.
    for (UINT y = 0; y < h / 2; ++y)
        std::swap_ranges(pixels + y * w * 4, pixels + (y + 1) * w * 4, pixels + (h - y - 1) * w * 4);
    const UINT stride = (3 * w + 3) & ~3u;
    BITMAPINFOHEADER info{};
    info.biSize = sizeof(info);
    info.biWidth = w;
    info.biHeight = h;
    info.biPlanes = 1;
    info.biBitCount = 24;
    info.biSizeImage = stride * h;
    image.legacy.resize(sizeof(info) + info.biSizeImage);
    std::memcpy(image.legacy.data(), &info, sizeof(info));
    for (UINT y = 0; y < h; ++y) {
        BYTE* row = image.legacy.data() + sizeof(info) + stride * y;
        for (UINT x = 0; x < w; ++x, pixels += 4)
            for (UINT c = 0; c < 3; ++c)
                *row++ = BYTE(255 - ((255 - pixels[c]) * pixels[3] + 127) / 255);
    }
    return true;
}

void file_formats(Image& image) {
    DROPFILES drop{};
    drop.pFiles = sizeof(drop);
    drop.fWide = TRUE;
    const auto length = image.path.native().size() * sizeof(wchar_t);
    image.original.resize(sizeof(drop) + length + 2 * sizeof(wchar_t));
    std::memcpy(image.original.data(), &drop, sizeof(drop));
    std::memcpy(image.original.data() + sizeof(drop), image.path.c_str(), length);
    const DWORD effect = DROPEFFECT_COPY;
    image.effect.resize(sizeof(effect));
    std::memcpy(image.effect.data(), &effect, sizeof(effect));
}

struct Apartment {
    HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~Apartment() { if (SUCCEEDED(result)) CoUninitialize(); }
};
} // namespace

Ready prepare(const fs::path& path, std::string& error) {
    try {
        error = "无法读取图片原文件，请重新下载";
        auto image = std::make_shared<Image>();
        image->path = path;
        image->path.make_preferred();
        auto file = open_file(image->path, image->stamp);
        if (!file || !image->stamp.size) return {};
        if (image->stamp.size > max_bytes) {
            error = "图片超过 32 MB，暂不支持复制或拖出";
            return {};
        }
        Bytes bytes(size_t(image->stamp.size));
        DWORD count = 0;
        if (!ReadFile(file.get(), bytes.data(), DWORD(bytes.size()), &count, nullptr) || count != bytes.size()) return {};
        error = "图片格式不支持、文件已损坏或扩展名与内容不符";
        auto ext = path.extension().u8string();
        if (ext.size() < 2) return {};
        std::string suffix(ext.begin() + 1, ext.end());
        for (auto& c : suffix) if (c >= 'A' && c <= 'Z') c = char(c + ('a' - 'A'));
        const auto* id = codec(suffix, bytes);
        Apartment apartment;
        if (!id || (FAILED(apartment.result) && apartment.result != RPC_E_CHANGED_MODE)) return {};
        UINT w = 0, h = 0;
        if (!decode(*id, bytes, *image, w, h)) return {};
        Bytes{}.swap(bytes);
        if (!image->v5.empty() && !bitmaps(*image, w, h)) return {};
        file_formats(*image);
        error.clear();
        return image;
    } catch (...) {
        error = "无法准备图片，请稍后重试";
        return {};
    }
}

bool can_copy(const Ready& image) noexcept { return image && !image->png.empty(); }
bool is_own_drag() noexcept { return dragging; }

namespace {
struct FreeBlock { void operator()(HGLOBAL h) const { GlobalFree(h); } };
using Block = std::unique_ptr<std::remove_pointer_t<HGLOBAL>, FreeBlock>;

Block duplicate(const Bytes& bytes) {
    Block block(GlobalAlloc(GHND, bytes.size()));
    void* target = block ? GlobalLock(block.get()) : nullptr;
    if (!target) return {};
    std::memcpy(target, bytes.data(), bytes.size());
    GlobalUnlock(block.get());
    return block;
}

// OLE may retain its data source or dispatch UI messages during DoDragDrop.
// Keep independent ownership of both the immutable pixels and the file lock.
class Exchange final : public wrl::RuntimeClass<wrl::RuntimeClassFlags<wrl::ClassicCom>, IDataObject, IDropSource> {
    Ready image;
    File lock;
    std::array<FORMATETC, 5> formats{};
    std::array<const Bytes*, 5> data{};
    UINT count = 0;

    void add(UINT id, const Bytes& bytes) {
        if (id && !bytes.empty()) {
            formats[count] = {CLIPFORMAT(id), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
            data[count++] = &bytes;
        }
    }

public:
    Exchange(Ready ready, File file) : image(std::move(ready)), lock(std::move(file)) {
        add(CF_HDROP, image->original);
        add(RegisterClipboardFormatW(L"PNG"), image->png);
        add(CF_DIBV5, image->v5);
        add(CF_DIB, image->legacy);
        add(RegisterClipboardFormatW(L"Preferred DropEffect"), image->effect);
    }

    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* request) override {
        if (!request) return E_POINTER;
        if (request->dwAspect != DVASPECT_CONTENT) return DV_E_DVASPECT;
        if (request->lindex != -1) return DV_E_LINDEX;
        if (!(request->tymed & TYMED_HGLOBAL)) return DV_E_TYMED;
        for (UINT i = 0; i < count; ++i)
            if (formats[i].cfFormat == request->cfFormat) return S_OK;
        return DV_E_FORMATETC;
    }

    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* request, STGMEDIUM* result) override {
        if (!result) return E_POINTER;
        *result = {};
        const auto supported = QueryGetData(request);
        if (FAILED(supported)) return supported;
        for (UINT i = 0; i < count; ++i) {
            if (formats[i].cfFormat != request->cfFormat) continue;
            auto block = duplicate(*data[i]);
            if (!block) return E_OUTOFMEMORY;
            result->tymed = TYMED_HGLOBAL;
            result->hGlobal = block.release();
            return S_OK;
        }
        return DV_E_FORMATETC;
    }

    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD direction, IEnumFORMATETC** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        return direction == DATADIR_GET ? SHCreateStdEnumFmtEtc(count, formats.data(), out) : E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* result) override {
        if (result) result->ptd = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC*, STGMEDIUM*, BOOL) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override { return OLE_E_ADVISENOTSUPPORTED; }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override { return DRAGDROP_S_USEDEFAULTCURSORS; }
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL escape, DWORD keys) override {
        if (escape || (keys & MK_RBUTTON)) return DRAGDROP_S_CANCEL;
        return (keys & MK_LBUTTON) ? S_OK : DRAGDROP_S_DROP;
    }

    template<class Receiver>
    bool publish(Receiver& receiver) {
        // Allocate every block before opening or emptying the existing clipboard.
        std::array<Block, 5> blocks;
        if (!can_copy(image) || count != blocks.size()) return false;
        for (UINT i = 0; i < count; ++i)
            if (!(blocks[i] = duplicate(*data[i]))) return false;
        if (!receiver.begin()) return false;
        // Paste prefers transparent pixels. Explorer can also paste the original.
        auto send = [&](UINT i) {
            if (receiver.set(formats[i].cfFormat, blocks[i].get())) {
                blocks[i].release();
                return true;
            }
            return false;
        };
        bool sent = false;
        for (UINT i = 1; i <= 3; ++i) sent |= send(i);
        if (sent && send(0)) send(4);
        return sent;
    }
};

wrl::ComPtr<Exchange> make_source(Ready image) {
    auto file = reopen(image);
    if (!file) return {};
    return wrl::Make<Exchange>(std::move(image), std::move(file));
}

struct Clipboard {
    HWND owner;
    bool opened = false;
    bool begin() {
        if (!owner || GetWindowThreadProcessId(owner, nullptr) != GetCurrentThreadId()) return false;
        opened = OpenClipboard(owner) != FALSE;
        return opened && EmptyClipboard();
    }
    bool set(UINT format, HGLOBAL value) { return SetClipboardData(format, value) != nullptr; }
    ~Clipboard() { if (opened) CloseClipboard(); }
};
} // namespace

bool copy(HWND owner, const Ready& image) {
    if (dragging || !owner || !can_copy(image)) return false;
    try {
        auto source = make_source(image);
        Clipboard clipboard{owner};
        return source && source->publish(clipboard);
    } catch (...) { return false; }
}

Outcome drag(const Ready& image) {
    if (!image || dragging) return Outcome::failed;
    auto hold = image;
    const int button = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
    if (!(GetAsyncKeyState(button) & 0x8000) || (GetAsyncKeyState(VK_ESCAPE) & 0x8000))
        return Outcome::cancelled;
    if (FAILED(OleInitialize(nullptr))) return Outcome::failed;
    struct Scope { ~Scope() { OleUninitialize(); dragging = false; } } scope;
    dragging = true;
    try {
        auto source = make_source(std::move(hold));
        if (!source) return Outcome::failed;
        DWORD effect = DROPEFFECT_NONE;
        const auto result = DoDragDrop(source.Get(), source.Get(), DROPEFFECT_COPY, &effect);
        if (result == DRAGDROP_S_DROP && (effect & DROPEFFECT_COPY)) return Outcome::dropped;
        return FAILED(result) ? Outcome::failed : Outcome::cancelled;
    } catch (...) { return Outcome::failed; }
}

#if RELAY_IMAGE_EXCHANGE_TEST
// Use the real data source and delivery order, but no clipboard or drag loop.
IDataObject* test_source(const Ready& image) { return make_source(image).Detach(); }
bool test_publish(const Ready& image, bool (*receive)(UINT, HGLOBAL)) {
    struct Sink {
        bool (*set)(UINT, HGLOBAL);
        bool begin() { return true; }
    } sink{receive};
    auto source = make_source(image);
    return source && source->publish(sink);
}
#endif

} // namespace station::image_exchange
