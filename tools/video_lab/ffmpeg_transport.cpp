#if RELAY_ENABLE_FFMPEG

#include "transport_backend.h"
#include "cue_index.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/display.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace cine::detail {
namespace {

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;
using SteadyClock = std::chrono::steady_clock;

constexpr int kAudioRate = 48000;
constexpr int kAudioChannels = 2;
constexpr int kMaxVideoDim = 16384;

// PKEY_Device_FriendlyName = {a45c254e-df1c-4efd-8020-67d146a850e0}, 14
constexpr PROPERTYKEY kDeviceFriendlyName{
    {0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};

// ---- RAII deleters for FFmpeg handles ----
struct FormatDeleter {
    void operator()(AVFormatContext* p) const noexcept {
        if (p) avformat_close_input(&p);
    }
};
struct CodecDeleter {
    void operator()(AVCodecContext* p) const noexcept {
        if (p) avcodec_free_context(&p);
    }
};
struct PacketDeleter {
    void operator()(AVPacket* p) const noexcept {
        if (p) av_packet_free(&p);
    }
};
struct FrameDeleter {
    void operator()(AVFrame* p) const noexcept {
        if (p) av_frame_free(&p);
    }
};
struct SwsDeleter {
    void operator()(SwsContext* p) const noexcept {
        if (p) sws_freeContext(p);
    }
};
struct SwrDeleter {
    void operator()(SwrContext* p) const noexcept {
        if (p) swr_free(&p);
    }
};
struct BufferRefDeleter {
    void operator()(AVBufferRef* p) const noexcept {
        if (p) av_buffer_unref(&p);
    }
};

using FormatPtr = std::unique_ptr<AVFormatContext, FormatDeleter>;
using CodecPtr = std::unique_ptr<AVCodecContext, CodecDeleter>;
using PacketPtr = std::unique_ptr<AVPacket, PacketDeleter>;
using FramePtr = std::unique_ptr<AVFrame, FrameDeleter>;
using SwsPtr = std::unique_ptr<SwsContext, SwsDeleter>;
using SwrPtr = std::unique_ptr<SwrContext, SwrDeleter>;
using BufferRefPtr = std::unique_ptr<AVBufferRef, BufferRefDeleter>;

std::string utf8_from_path(const fs::path& p) {
    const auto u8 = p.u8string();
    return {u8.begin(), u8.end()};
}

std::string wide_to_utf8(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<std::size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), n, nullptr, nullptr);
    return out;
}

std::string meta_tag(const AVDictionary* dict, const char* key) {
    if (!dict) return {};
    if (const auto* entry = av_dict_get(dict, key, nullptr, 0); entry && entry->value)
        return entry->value;
    return {};
}

std::string format_language(std::string lang) {
    for (char& c : lang) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    if (lang == "und" || lang == "unk") return {};
    if (lang == "zho" || lang == "chi" || lang == "zh") return "中文";
    if (lang == "eng" || lang == "en") return "英语";
    if (lang == "jpn" || lang == "ja") return "日语";
    if (lang == "kor" || lang == "ko") return "韩语";
    return lang;
}

std::string stream_track_title(const AVStream* stream, int display_id, const char* fallback_prefix) {
    auto lang = format_language(meta_tag(stream->metadata, "language"));
    auto title = meta_tag(stream->metadata, "title");
    if (title.empty()) title = std::string(fallback_prefix) + " " + std::to_string(display_id);
    return lang.empty() || title == lang ? title : title + " · " + lang;
}

int stream_rotation_cw(const AVStream* stream) {
    if (!stream || !stream->codecpar) return 0;
    const auto* sd = av_packet_side_data_get(
        stream->codecpar->coded_side_data, stream->codecpar->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
    if (!sd || sd->size < 9 * sizeof(std::int32_t)) return 0;
    const double ccw = av_display_rotation_get(reinterpret_cast<const std::int32_t*>(sd->data));
    if (!std::isfinite(ccw)) return 0;
    int cw = static_cast<int>(std::lround(-ccw)) % 360;
    if (cw < 0) cw += 360;
    if (cw >= 45 && cw < 135) return 90;
    if (cw >= 135 && cw < 225) return 180;
    if (cw >= 225 && cw < 315) return 270;
    return 0;
}

bool is_text_subtitle_codec(AVCodecID id) {
    switch (id) {
    case AV_CODEC_ID_SRT:
    case AV_CODEC_ID_SUBRIP:
    case AV_CODEC_ID_ASS:
    case AV_CODEC_ID_SSA:
    case AV_CODEC_ID_WEBVTT:
    case AV_CODEC_ID_MOV_TEXT:
    case AV_CODEC_ID_TEXT:
        return true;
    default:
        return false;
    }
}

std::string strip_subtitle_markup(std::string_view raw, bool is_ass) {
    std::string out;
    out.reserve(raw.size());
    const auto last_brace = raw.rfind('}');
    const auto last_gt = raw.rfind('>');
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '{' && last_brace != std::string_view::npos && i < last_brace &&
            (is_ass || (i + 1 < raw.size() && raw[i + 1] == '\\'))) {
            i = raw.find('}', i);
        } else if (!is_ass && raw[i] == '<' && last_gt != std::string_view::npos && i < last_gt &&
                   i + 1 < raw.size() && raw[i + 1] != ' ') {
            const auto end = raw.find('>', i);
            if (raw.substr(i + 1, 2) == "br" || raw.substr(i + 1, 2) == "BR") out += '\n';
            i = end;
        } else if (is_ass && raw[i] == '\\' && i + 1 < raw.size() &&
                   (raw[i + 1] == 'n' || raw[i + 1] == 'N' || raw[i + 1] == 'h')) {
            out += raw[++i] == 'h' ? ' ' : '\n';
        } else if (raw[i] == '\r') {
            continue;
        } else {
            out += raw[i];
        }
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ' || out.back() == '\t')) out.pop_back();
    const auto first = out.find_first_not_of("\n \t");
    return first == std::string::npos ? std::string{} : out.substr(first);
}

// Parse an ASS/SSA dialogue packet payload ("ReadOrder,Layer,Style,Name,MarginL,MarginR,MarginV,Effect,Text").
std::string parse_ass_packet(std::string_view raw) {
    if (raw.starts_with("Dialogue:")) {
        raw.remove_prefix(9);
        int commas = 0;
        for (std::size_t i = 0; i < raw.size(); ++i) {
            if (raw[i] == ',' && ++commas == 9) return strip_subtitle_markup(raw.substr(i + 1), true);
        }
        return strip_subtitle_markup(raw, true);
    }
    int commas = 0;
    for (std::size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == ',' && ++commas == 8) return strip_subtitle_markup(raw.substr(i + 1), true);
    }
    return strip_subtitle_markup(raw, true);
}

// Normalize deprecated YUVJ pixel formats into standard YUV + JPEG full-range flag.
AVPixelFormat normalize_pix_fmt(AVPixelFormat fmt, int& full_range) {
    switch (fmt) {
    case AV_PIX_FMT_YUVJ420P: full_range = 1; return AV_PIX_FMT_YUV420P;
    case AV_PIX_FMT_YUVJ422P: full_range = 1; return AV_PIX_FMT_YUV422P;
    case AV_PIX_FMT_YUVJ444P: full_range = 1; return AV_PIX_FMT_YUV444P;
    case AV_PIX_FMT_YUVJ440P: full_range = 1; return AV_PIX_FMT_YUV440P;
    case AV_PIX_FMT_YUVJ411P: full_range = 1; return AV_PIX_FMT_YUV411P;
    default: return fmt;
    }
}

int sws_colorspace_from(AVColorSpace cs, int width, int height) {
    switch (cs) {
    case AVCOL_SPC_BT709: return SWS_CS_ITU709;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M: return SWS_CS_ITU601;
    case AVCOL_SPC_SMPTE240M: return SWS_CS_SMPTE240M;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL: return SWS_CS_BT2020;
    default:
        return (width >= 1280 || height >= 720) ? SWS_CS_ITU709 : SWS_CS_ITU601;
    }
}

// Convert any decoded software AVFrame to tightly packed, opaque RGBA8,
// applying optional clockwise rotation and optional downscale.
struct FrameConverter {
    SwsPtr sws;
    int last_sw = 0, last_sh = 0, last_dw = 0, last_dh = 0;
    AVPixelFormat last_fmt = AV_PIX_FMT_NONE;
    int last_cs = -1, last_range = -1;
    std::vector<std::uint8_t> scratch;

    bool convert(const AVFrame* src, int rotation_cw, int max_extent,
                 std::vector<std::uint8_t>& out_rgba, int& out_w, int& out_h) {
        if (!src || src->width <= 0 || src->height <= 0 ||
            src->width > kMaxVideoDim || src->height > kMaxVideoDim)
            return false;

        int full_range = (src->color_range == AVCOL_RANGE_JPEG) ? 1 : 0;
        const AVPixelFormat fmt = normalize_pix_fmt(static_cast<AVPixelFormat>(src->format), full_range);
        if (fmt == AV_PIX_FMT_NONE) return false;

        int dw = src->width;
        int dh = src->height;
        if (max_extent > 0) {
            const int longest = (std::max)(dw, dh);
            if (longest > max_extent) {
                dw = (std::max)(1, static_cast<int>(std::llround(double(dw) * max_extent / longest)));
                dh = (std::max)(1, static_cast<int>(std::llround(double(dh) * max_extent / longest)));
            }
        }
        const int cs = sws_colorspace_from(src->colorspace, src->width, src->height);
        if (!sws || last_sw != src->width || last_sh != src->height ||
            last_dw != dw || last_dh != dh || last_fmt != fmt ||
            last_cs != cs || last_range != full_range) {
            sws.reset(sws_getContext(src->width, src->height, fmt,
                                     dw, dh, AV_PIX_FMT_RGBA,
                                     SWS_BILINEAR, nullptr, nullptr, nullptr));
            if (!sws) return false;
            const int* inv_table = sws_getCoefficients(cs);
            const int* table = sws_getCoefficients(SWS_CS_DEFAULT);
            sws_setColorspaceDetails(sws.get(), inv_table, full_range, table, 1, 0, 1 << 16, 1 << 16);
            last_sw = src->width;
            last_sh = src->height;
            last_dw = dw;
            last_dh = dh;
            last_fmt = fmt;
            last_cs = cs;
            last_range = full_range;
        }

        const bool rotate = rotation_cw == 90 || rotation_cw == 180 || rotation_cw == 270;
        auto& target = rotate ? scratch : out_rgba;
        target.resize(static_cast<std::size_t>(dw) * dh * 4);
        std::uint8_t* dst_planes[4] = {target.data(), nullptr, nullptr, nullptr};
        int dst_strides[4] = {dw * 4, 0, 0, 0};
        if (sws_scale(sws.get(), src->data, src->linesize, 0, src->height, dst_planes, dst_strides) <= 0)
            return false;

        // Ensure opaque alpha (255) for premultiplied RGBA8 presentation.
        if (const auto* desc = av_pix_fmt_desc_get(fmt); desc && (desc->flags & AV_PIX_FMT_FLAG_ALPHA)) {
            for (std::size_t i = 3; i < target.size(); i += 4) target[i] = 255;
        }

        if (!rotate) {
            out_w = dw;
            out_h = dh;
            return true;
        }

        const auto* sp = reinterpret_cast<const std::uint32_t*>(target.data());
        if (rotation_cw == 180) {
            out_w = dw;
            out_h = dh;
            out_rgba.resize(static_cast<std::size_t>(out_w) * out_h * 4);
            auto* dp = reinterpret_cast<std::uint32_t*>(out_rgba.data());
            for (int y = 0; y < dh; ++y) {
                const auto* srow = sp + std::size_t(dh - 1 - y) * dw;
                auto* drow = dp + std::size_t(y) * dw;
                for (int x = 0; x < dw; ++x) drow[x] = srow[dw - 1 - x];
            }
        } else if (rotation_cw == 90) {
            out_w = dh;
            out_h = dw;
            out_rgba.resize(static_cast<std::size_t>(out_w) * out_h * 4);
            auto* dp = reinterpret_cast<std::uint32_t*>(out_rgba.data());
            for (int dy = 0; dy < out_h; ++dy) {
                auto* drow = dp + std::size_t(dy) * out_w;
                for (int dx = 0; dx < out_w; ++dx)
                    drow[dx] = sp[std::size_t(dh - 1 - dx) * dw + dy];
            }
        } else { // 270 CW (90 CCW)
            out_w = dh;
            out_h = dw;
            out_rgba.resize(static_cast<std::size_t>(out_w) * out_h * 4);
            auto* dp = reinterpret_cast<std::uint32_t*>(out_rgba.data());
            for (int dy = 0; dy < out_h; ++dy) {
                auto* drow = dp + std::size_t(dy) * out_w;
                const int sx = dw - 1 - dy;
                for (int dx = 0; dx < out_w; ++dx)
                    drow[dx] = sp[std::size_t(dx) * dw + sx];
            }
        }
        return true;
    }
};

AVPixelFormat d3d11_get_format(AVCodecContext*, const AVPixelFormat* pix_fmts) {
    for (const auto* p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
        if (*p == AV_PIX_FMT_D3D11) return AV_PIX_FMT_D3D11;
    }
    return pix_fmts ? pix_fmts[0] : AV_PIX_FMT_NONE;
}

// Open a video codec context, preferring D3D11VA when requested and supported,
// falling back automatically to multi-threaded software decoding.
CodecPtr open_video_codec(const AVStream* stream, bool try_hw, bool& using_hw, BufferRefPtr& hw_device) {
    using_hw = false;
    hw_device.reset();
    if (!stream || !stream->codecpar) return {};
    const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!codec) return {};

    auto try_open = [&](bool hw) -> CodecPtr {
        CodecPtr ctx(avcodec_alloc_context3(codec));
        if (!ctx) return {};
        if (avcodec_parameters_to_context(ctx.get(), stream->codecpar) < 0) return {};
        if (hw) {
            bool has_d3d11 = false;
            for (int i = 0;; ++i) {
                const auto* cfg = avcodec_get_hw_config(codec, i);
                if (!cfg) break;
                if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) &&
                    cfg->device_type == AV_HWDEVICE_TYPE_D3D11VA) {
                    has_d3d11 = true;
                    break;
                }
            }
            if (!has_d3d11) return {};
            AVBufferRef* dev = nullptr;
            if (av_hwdevice_ctx_create(&dev, AV_HWDEVICE_TYPE_D3D11VA, nullptr, nullptr, 0) < 0 || !dev)
                return {};
            hw_device.reset(dev);
            ctx->hw_device_ctx = av_buffer_ref(dev);
            ctx->get_format = d3d11_get_format;
        } else {
            ctx->thread_count = 0; // auto multi-thread CPU decode
            ctx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
        }
        if (avcodec_open2(ctx.get(), codec, nullptr) < 0) {
            hw_device.reset();
            return {};
        }
        using_hw = hw;
        return ctx;
    };

    if (try_hw) {
        if (auto ctx = try_open(true)) return ctx;
    }
    return try_open(false);
}

// ---- Pitch-preserving WSOLA time-scaler for stereo 48 kHz float PCM ----
class TempoScaler {
    static constexpr int kWin = 1920;     // 40 ms @ 48 kHz
    static constexpr int kOverlap = 480;  // 10 ms crossfade
    static constexpr int kSynthHop = kWin - kOverlap; // 1440 frames
    static constexpr int kSearch = 240;   // +-5 ms search window

    std::vector<float> input_;   // interleaved stereo
    std::vector<float> output_;  // interleaved stereo
    std::array<float, kOverlap * 2> tail_{};
    std::array<float, kOverlap> fade_in_{};
    std::array<float, kOverlap> fade_out_{};
    bool has_tail_ = false;
    double in_frac_ = 0.0;

public:
    TempoScaler() {
        constexpr double pi = 3.14159265358979323846;
        for (int i = 0; i < kOverlap; ++i) {
            const float w = 0.5f * (1.0f - std::cos(static_cast<float>(pi * i / kOverlap)));
            fade_in_[i] = w;
            fade_out_[i] = 1.0f - w;
        }
    }

    void reset() {
        input_.clear();
        output_.clear();
        has_tail_ = false;
        in_frac_ = 0.0;
    }

    void push(const float* stereo_frames, int frames, double rate) {
        if (frames <= 0) return;
        if (std::abs(rate - 1.0) < 0.001) {
            if (!input_.empty()) {
                output_.insert(output_.end(), input_.begin(), input_.end());
                input_.clear();
                has_tail_ = false;
                in_frac_ = 0.0;
            }
            output_.insert(output_.end(), stereo_frames, stereo_frames + std::size_t(frames) * 2);
            return;
        }
        input_.insert(input_.end(), stereo_frames, stereo_frames + std::size_t(frames) * 2);
        process(rate);
    }

    void flush() {
        if (!input_.empty()) {
            output_.insert(output_.end(), input_.begin(), input_.end());
            input_.clear();
            has_tail_ = false;
            in_frac_ = 0.0;
        }
    }

    int available_frames() const noexcept { return int(output_.size() / 2); }
    int pending_input_frames() const noexcept { return int(input_.size() / 2); }

    int pop(float* dst_stereo, int max_frames) {
        const int avail = available_frames();
        const int take = (std::min)(avail, max_frames);
        if (take <= 0) return 0;
        std::memcpy(dst_stereo, output_.data(), std::size_t(take) * 2 * sizeof(float));
        output_.erase(output_.begin(), output_.begin() + std::ptrdiff_t(take) * 2);
        return take;
    }

private:
    void process(double rate) {
        const double analysis_hop = kSynthHop * rate;
        for (;;) {
            const int in_frames = int(input_.size() / 2);
            const int base = static_cast<int>(std::floor(in_frac_));
            const int need = base + kSearch + kWin;
            if (in_frames < need) break;

            int best = base;
            if (has_tail_) {
                const int lo = (std::max)(0, base - kSearch);
                const int hi = (std::min)(in_frames - kWin, base + kSearch);
                double best_corr = -1e30;
                for (int cand = lo; cand <= hi; cand += 2) {
                    double corr = 0.0;
                    const float* cptr = input_.data() + std::size_t(cand) * 2;
                    for (int i = 0; i < kOverlap; i += 4) {
                        corr += double(tail_[i * 2]) * cptr[i * 2] +
                                double(tail_[i * 2 + 1]) * cptr[i * 2 + 1];
                    }
                    if (corr > best_corr) {
                        best_corr = corr;
                        best = cand;
                    }
                }
            }

            const std::size_t out_off = output_.size();
            output_.resize(out_off + std::size_t(kSynthHop) * 2);
            float* dst = output_.data() + out_off;
            const float* src = input_.data() + std::size_t(best) * 2;

            if (has_tail_) {
                for (int i = 0; i < kOverlap; ++i) {
                    dst[i * 2] = tail_[i * 2] * fade_out_[i] + src[i * 2] * fade_in_[i];
                    dst[i * 2 + 1] = tail_[i * 2 + 1] * fade_out_[i] + src[i * 2 + 1] * fade_in_[i];
                }
            } else {
                std::memcpy(dst, src, std::size_t(kOverlap) * 2 * sizeof(float));
            }
            std::memcpy(dst + std::size_t(kOverlap) * 2,
                        src + std::size_t(kOverlap) * 2,
                        std::size_t(kSynthHop - kOverlap) * 2 * sizeof(float));

            std::memcpy(tail_.data(),
                        src + std::size_t(kSynthHop) * 2,
                        std::size_t(kOverlap) * 2 * sizeof(float));
            has_tail_ = true;

            in_frac_ += analysis_hop;
            const int drop = (std::max)(0, static_cast<int>(std::floor(in_frac_)) - kSearch);
            if (drop > 0 && drop <= in_frames) {
                input_.erase(input_.begin(), input_.begin() + std::ptrdiff_t(drop) * 2);
                in_frac_ -= drop;
            }
        }
    }
};

// ---- Windows Audio Endpoint Hot-Plug Listener ----
struct EndpointInfo {
    std::wstring id;
    std::string name;
    bool is_default = false;
};

class DeviceWatcher final : public IMMNotificationClient {
    std::atomic<ULONG> refs_{1};
    std::atomic<bool>* dirty_;

public:
    explicit DeviceWatcher(std::atomic<bool>* dirty) : dirty_(dirty) {}

    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refs_;
        if (n == 0) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override {
        dirty_->store(true, std::memory_order_release);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override {
        dirty_->store(true, std::memory_order_release);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override {
        dirty_->store(true, std::memory_order_release);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eConsole) dirty_->store(true, std::memory_order_release);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override {
        return S_OK;
    }
};

std::vector<EndpointInfo> enumerate_render_endpoints(IMMDeviceEnumerator* enumerator) {
    std::vector<EndpointInfo> out;
    if (!enumerator) return out;

    std::wstring default_id;
    ComPtr<IMMDevice> def_dev;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &def_dev)) && def_dev) {
        LPWSTR raw = nullptr;
        if (SUCCEEDED(def_dev->GetId(&raw)) && raw) {
            default_id = raw;
            CoTaskMemFree(raw);
        }
    }

    ComPtr<IMMDeviceCollection> collection;
    if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection)) || !collection)
        return out;
    UINT count = 0;
    if (FAILED(collection->GetCount(&count))) return out;
    out.reserve(count);
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> dev;
        if (FAILED(collection->Item(i, &dev)) || !dev) continue;
        LPWSTR raw_id = nullptr;
        if (FAILED(dev->GetId(&raw_id)) || !raw_id) continue;
        EndpointInfo info;
        info.id = raw_id;
        CoTaskMemFree(raw_id);
        info.is_default = (info.id == default_id);

        ComPtr<IPropertyStore> props;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props) {
            PROPVARIANT var;
            PropVariantInit(&var);
            if (SUCCEEDED(props->GetValue(kDeviceFriendlyName, &var)) && var.vt == VT_LPWSTR && var.pwszVal)
                info.name = wide_to_utf8(var.pwszVal);
            PropVariantClear(&var);
        }
        out.push_back(std::move(info));
    }
    return out;
}

// ---- Shared thread-safe media state between UI thread and workers ----
struct EmbeddedCue {
    double start = 0;
    double end = 0;
    std::string text;
};

struct StreamMeta {
    int ff_index = -1;
    int id = 0;
    std::string name;
};

struct Shared {
    std::mutex mu;
    std::condition_variable cv_video;
    std::condition_variable cv_audio;

    bool stop = false;
    bool open_done = false;
    bool failed = false;
    std::string error;

    // Static container metadata (populated once during open)
    double duration = 0.0;
    double origin_pts = 0.0;
    double frame_time = 1.0 / 24.0;
    double fps = 0.0;
    int rotation_cw = 0;
    int video_stream = -1;
    std::vector<StreamMeta> audio_streams;
    std::vector<StreamMeta> embedded_subtitles;
    int initial_audio_id = 0;

    // Playback transport controls
    bool playing = false;
    bool loop = false;
    bool ended = false;
    double rate = 1.0;

    // Master playback clock:
    // media_time = anchor_media + (playing ? elapsed(anchor_wall) * rate : 0)
    // Audio worker smoothly steers anchor_media to match WASAPI rendered time.
    double anchor_media = 0.0;
    SteadyClock::time_point anchor_wall = SteadyClock::now();

    // Seek coordination (coalesced to latest requested target)
    std::uint64_t seek_seq = 0;
    std::uint64_t video_seek_done = 0;
    std::uint64_t audio_seek_done = 0;
    double seek_target = 0.0;

    // Latest presented video frame telemetry
    bool has_frame = false;
    double frame_pts = -1.0;
    int frame_w = 0;
    int frame_h = 0;

    // Audio controls & routing
    bool has_audio = false;
    bool muted = true;
    double volume = 0.65;
    int fade_ms = 0;
    int active_audio_id = 0;
    std::uint64_t audio_switch_seq = 0;
    std::uint64_t audio_switch_done = 0;
    std::wstring desired_device_id; // empty = follow system default
    std::uint64_t device_switch_seq = 0;
    std::uint64_t device_switch_done = 0;
    bool output_lost_event = false;
    std::string audio_error_event;

    // Embedded subtitle decoding (fed by video worker for active_embedded_sub_stream)
    int active_embedded_sub_stream = -1;
    std::deque<EmbeddedCue> embedded_cues;

    // Compute current media position under mu.
    double clock_now_locked() const {
        if (!playing || ended || seek_seq != video_seek_done) return anchor_media;
        const double dt = std::chrono::duration<double>(SteadyClock::now() - anchor_wall).count();
        const double t = anchor_media + std::max(0.0, dt) * rate;
        return duration > 0 ? std::clamp(t, 0.0, duration) : std::max(0.0, t);
    }

    void set_clock_locked(double media_sec) {
        anchor_media = duration > 0 ? std::clamp(media_sec, 0.0, duration) : std::max(0.0, media_sec);
        anchor_wall = SteadyClock::now();
    }
};

// ---- Independent hover preview worker ----
class PreviewDecoder {
    fs::path path_;
    saya::jmn::ImageSource image_;
    std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    bool has_request_ = false;
    double requested_ = -1.0;
    double last_sent_ = -1.0;
    double presented_pts_ = -1.0;
    double origin_pts_ = 0.0;
    SteadyClock::time_point next_allowed_{};
    std::thread worker_;

public:
    PreviewDecoder(fs::path path, double origin_pts)
        : path_(std::move(path)), origin_pts_(origin_pts) {
        constexpr std::array<std::uint8_t, 4> blank{0, 0, 0, 0};
        image_ = saya::jmn::ImageSource::rgba8(1, 1, blank);
        worker_ = std::thread([this] { run(); });
    }

    ~PreviewDecoder() {
        {
            std::lock_guard lock(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    saya::jmn::ImageSource image() const { return image_; }

    void request(double position) {
        std::lock_guard lock(mu_);
        requested_ = position;
        has_request_ = true;
        cv_.notify_one();
    }

    double position() {
        std::lock_guard lock(mu_);
        return presented_pts_;
    }

private:
    void run() {
        const std::string utf8 = utf8_from_path(path_);
        AVFormatContext* raw_fmt = nullptr;
        if (avformat_open_input(&raw_fmt, utf8.c_str(), nullptr, nullptr) < 0 || !raw_fmt) return;
        FormatPtr fmt(raw_fmt);
        if (avformat_find_stream_info(fmt.get(), nullptr) < 0) return;

        const int vidx = av_find_best_stream(fmt.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (vidx < 0) return;
        const AVStream* stream = fmt->streams[vidx];
        const int rotation_cw = stream_rotation_cw(stream);

        bool using_hw = false;
        BufferRefPtr hw_dev;
        CodecPtr codec = open_video_codec(stream, false, using_hw, hw_dev);
        if (!codec) return;

        PacketPtr pkt(av_packet_alloc());
        FramePtr frame(av_frame_alloc());
        FrameConverter converter;
        std::vector<std::uint8_t> rgba;
        const double tb = av_q2d(stream->time_base);

        for (;;) {
            double target = -1.0;
            {
                std::unique_lock lock(mu_);
                cv_.wait(lock, [&] { return stop_ || (has_request_ && std::abs(requested_ - last_sent_) >= 0.0005); });
                if (stop_) return;
                const auto now = SteadyClock::now();
                if (now < next_allowed_) {
                    cv_.wait_until(lock, next_allowed_, [&] { return stop_; });
                    if (stop_) return;
                }
                target = requested_;
                last_sent_ = target;
                has_request_ = false;
                next_allowed_ = SteadyClock::now() + std::chrono::milliseconds(50);
            }

            const double raw_target = target + origin_pts_;
            const std::int64_t seek_ts = (stream->time_base.den > 0 && stream->time_base.num > 0)
                ? static_cast<std::int64_t>(std::llround(raw_target / tb))
                : static_cast<std::int64_t>(std::llround(raw_target * AV_TIME_BASE));
            av_seek_frame(fmt.get(), vidx, seek_ts, AVSEEK_FLAG_BACKWARD);
            avcodec_flush_buffers(codec.get());

            FramePtr best(av_frame_alloc());
            bool have_best = false;
            double best_pts = 0.0;
            int decoded = 0;

            while (decoded < 180) {
                {
                    std::lock_guard lock(mu_);
                    if (stop_) return;
                    if (has_request_ && std::abs(requested_ - target) >= 0.05) break;
                }
                const int r = av_read_frame(fmt.get(), pkt.get());
                if (r < 0) {
                    avcodec_send_packet(codec.get(), nullptr);
                } else {
                    if (pkt->stream_index != vidx) {
                        av_packet_unref(pkt.get());
                        continue;
                    }
                    avcodec_send_packet(codec.get(), pkt.get());
                    av_packet_unref(pkt.get());
                }

                bool reached = false;
                while (avcodec_receive_frame(codec.get(), frame.get()) == 0) {
                    ++decoded;
                    const std::int64_t ts = frame->best_effort_timestamp != AV_NOPTS_VALUE
                        ? frame->best_effort_timestamp : frame->pts;
                    const double pts = ts != AV_NOPTS_VALUE ? std::max(0.0, ts * tb - origin_pts_) : target;
                    if (!have_best || pts <= target + 0.002) {
                        av_frame_unref(best.get());
                        av_frame_move_ref(best.get(), frame.get());
                        have_best = true;
                        best_pts = pts;
                        if (pts >= target - 0.002) {
                            reached = true;
                            break;
                        }
                    } else {
                        av_frame_unref(frame.get());
                        reached = true;
                        break;
                    }
                }
                if (reached || r < 0) break;
            }

            if (have_best) {
                int w = 0, h = 0;
                if (converter.convert(best.get(), rotation_cw, 480, rgba, w, h)) {
                    image_.replace_rgba8(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), rgba);
                    std::lock_guard lock(mu_);
                    presented_pts_ = best_pts;
                }
            }
        }
    }
};

// ---- Main FFmpeg Transport Backend ----
class FfmpegBackend final : public Backend {
    // Declare source_ first so worker threads & FFmpeg contexts always close
    // before source_.lifetime deletes any staged temporary video file.
    const station::VideoSource source_;
    State state_;
    saya::jmn::ImageSource picture_;
    std::shared_ptr<Shared> shared_;

    std::thread video_thread_;
    std::thread audio_thread_;

    // Audio device enumeration (UI thread, unused for silent sample)
    bool com_init_ = false;
    ComPtr<IMMDeviceEnumerator> enumerator_;
    ComPtr<DeviceWatcher> watcher_;
    std::atomic<bool> outputs_dirty_{false};
    std::vector<std::wstring> devices_;
    int system_output_ = 0;
    bool muted_during_poll_ = false;

    // Hover preview (lazily initialized on first preview_at)
    std::unique_ptr<PreviewDecoder> preview_;

    // Subtitle state (external + embedded)
    struct SubEntry {
        int id = 0;
        bool external = false;
        int embedded_ff_stream = -1;
        fs::path path;
        std::string name;
        int delay_ms = 0;
        std::unique_ptr<CueIndex> cues;
    };
    std::vector<SubEntry> sub_entries_;
    int next_sub_id_ = 1;
    int last_sub_track_ = 0;
    bool embedded_subs_populated_ = false;
    fs::path importing_path_;
    fs::path queued_import_;
    std::future<std::unique_ptr<CueIndex>> building_sub_;

public:
    FfmpegBackend(station::VideoSource video, bool from_home, bool sample)
        : source_(std::move(video)), shared_(std::make_shared<Shared>()) {
        state_.sample = sample;
        state_.title = source_.title.empty() ? "视频" : source_.title;
        std::error_code ec;
        const auto& file = source_.path;
        if (file.root_name().native().size() > 2 || !fs::is_regular_file(file, ec)) {
            state_.error = "无法打开视频文件";
            return;
        }

        // Stable ImageSource identity from opening until shutdown.
        constexpr std::array<std::uint8_t, 4> blank{0, 0, 0, 0};
        picture_ = saya::jmn::ImageSource::rgba8(1, 1, blank);

        shared_->playing = from_home;
        shared_->muted = state_.muted;
        shared_->volume = state_.volume;
        shared_->rate = state_.rate;
        state_.playing = from_home;

#if !RELAY_PRODUCTION
        if (state_.sample && !from_home) {
            // Standalone demo starts paused at 4.5s poster.
            shared_->seek_seq = 1;
            shared_->seek_target = 4.5;
            shared_->anchor_media = 4.5;
            state_.position = 4.5;
            state_.seeking = true;
        }
#endif

        if (!state_.sample) {
            const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            com_init_ = SUCCEEDED(hr);
            if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                           IID_PPV_ARGS(&enumerator_))) && enumerator_) {
                watcher_.Attach(new DeviceWatcher(&outputs_dirty_));
                enumerator_->RegisterEndpointNotificationCallback(watcher_.Get());
                refresh_outputs();
            }
        }

        // Launch video worker (also parses container metadata & spawns audio readiness).
        video_thread_ = std::thread([this, path = file, allow_audio = !state_.sample] {
            run_video(path, allow_audio);
        });

#if !RELAY_PRODUCTION
        if (state_.sample) {
            import_track(file.parent_path() / L"dusk.zh-en.srt");
        }
#endif
    }

    ~FfmpegBackend() override {
        if (building_sub_.valid()) {
            try { building_sub_.wait(); } catch (...) {}
        }
        preview_.reset();
        {
            std::lock_guard lock(shared_->mu);
            shared_->stop = true;
        }
        shared_->cv_video.notify_all();
        shared_->cv_audio.notify_all();
        if (video_thread_.joinable()) video_thread_.join();
        if (audio_thread_.joinable()) audio_thread_.join();
        if (enumerator_ && watcher_) {
            enumerator_->UnregisterEndpointNotificationCallback(watcher_.Get());
        }
        watcher_.Reset();
        enumerator_.Reset();
        if (com_init_) CoUninitialize();
    }

    const station::VideoSource& source() const override { return source_; }
    State& state() override { return state_; }
    saya::jmn::ImageSource image() override { return picture_; }

    bool is_ended() const override {
        std::lock_guard lock(shared_->mu);
        return shared_->ended;
    }

    saya::jmn::ImageSource preview_at(double position) override {
        if (!state_.ready || !std::isfinite(position)) return {};
        if (!preview_) {
            double origin = 0.0;
            {
                std::lock_guard lock(shared_->mu);
                origin = shared_->origin_pts;
            }
            preview_ = std::make_unique<PreviewDecoder>(source_.path, origin);
        }
        preview_->request(std::clamp(position, 0.0, state_.duration));
        const double pts = preview_->position();
        if (pts >= 0.0) state_.preview_position = pts;
        return preview_->image();
    }

    void import_track(const fs::path& path) override {
        if (!state_.error.empty() || path.empty()) return;
        std::error_code ec;
        auto absolute = fs::absolute(path, ec).lexically_normal();
        if (state_.subtitle_busy) {
            if (!ec) queued_import_ = (absolute == importing_path_) ? fs::path{} : absolute;
            return;
        }
        if (ec || absolute.root_name().native().size() > 2) {
            state_.subtitle_error = "请选择本地字幕文件";
            return;
        }
        importing_path_ = std::move(absolute);
        state_.subtitle_busy = true;
        state_.subtitle_error.clear();
        try {
            building_sub_ = std::async(std::launch::async, [p = importing_path_] {
                auto cues = std::make_unique<CueIndex>();
                if (!cues->open(p)) cues.reset();
                return cues;
            });
        } catch (const std::system_error&) {
            state_.subtitle_busy = false;
            state_.subtitle_error = "无法载入字幕，请检查格式、编码和文件大小";
            importing_path_.clear();
        }
    }

    void poll() override {
        muted_during_poll_ = false;
        if (!state_.error.empty()) return;

        if (preview_) {
            const double pts = preview_->position();
            if (pts >= 0.0) state_.preview_position = pts;
        }

        if (!state_.sample && outputs_dirty_.exchange(false, std::memory_order_acq_rel)) {
            refresh_outputs();
        }

        bool finished = false;
        bool ended_now = false;
        double current_pos = state_.position;
        std::string embedded_text;

        {
            std::lock_guard lock(shared_->mu);
            if (shared_->failed) {
                state_.ready = state_.playing = state_.seeking = state_.subtitle_busy = false;
                state_.error = shared_->error.empty() ? "视频解码失败，请检查文件或编码格式" : shared_->error;
                return;
            }

            if (shared_->open_done) {
                state_.duration = shared_->duration;
                state_.fps = shared_->fps;

                if (!embedded_subs_populated_) {
                    embedded_subs_populated_ = true;
                    for (const auto& es : shared_->embedded_subtitles) {
                        SubEntry entry;
                        entry.id = next_sub_id_++;
                        entry.external = false;
                        entry.embedded_ff_stream = es.ff_index;
                        entry.name = es.name;
                        sub_entries_.push_back(std::move(entry));
                    }
                    rebuild_subtitle_tracks();
                }

                if (shared_->has_audio && !state_.sample) {
                    state_.audio = true;
                    if (state_.audio_tracks.size() != shared_->audio_streams.size()) {
                        std::vector<Track> tracks;
                        tracks.reserve(shared_->audio_streams.size());
                        for (const auto& a : shared_->audio_streams)
                            tracks.push_back({a.id, a.name});
                        state_.audio_tracks.replace(std::move(tracks));
                    }
                    state_.audio_track = shared_->active_audio_id;
                    if (!audio_thread_.joinable() && !shared_->stop) {
                        audio_thread_ = std::thread([this, path = source_.path] { run_audio(path); });
                    }
                } else {
                    state_.audio = false;
                }
            }

            if (shared_->has_frame) {
                const bool seek_done = (shared_->seek_seq == shared_->video_seek_done);
                state_.ready = state_.ready || seek_done;
                state_.frame_position = shared_->frame_pts;
                state_.width = shared_->frame_w;
                state_.height = shared_->frame_h;
            }

            state_.seeking = (shared_->seek_seq != shared_->video_seek_done);
            state_.audio_busy = state_.audio &&
                                ((shared_->audio_switch_seq != shared_->audio_switch_done) ||
                                 (shared_->device_switch_seq != shared_->device_switch_done));

            if (shared_->output_lost_event) {
                shared_->output_lost_event = false;
                output_lost();
            }
            if (!shared_->audio_error_event.empty()) {
                state_.audio_error = std::exchange(shared_->audio_error_event, {});
            }

            current_pos = shared_->clock_now_locked();
            if (!state_.seeking) state_.position = current_pos;
            ended_now = shared_->ended;
            finished = ended_now && state_.playing;
            state_.playing = shared_->playing && !ended_now;
            state_.rate = shared_->rate;

            if (shared_->active_embedded_sub_stream >= 0 && !ended_now) {
                for (const auto& cue : shared_->embedded_cues) {
                    if (current_pos >= cue.start && current_pos < cue.end) {
                        if (!embedded_text.empty()) embedded_text += '\n';
                        embedded_text += cue.text;
                    }
                }
            }
        }

        poll_subtitles(current_pos, ended_now, embedded_text);

        if (state_.mark_b >= 0 && !state_.seeking && (state_.playing || finished) &&
            (state_.position >= state_.mark_b || state_.position < state_.mark_a || finished)) {
            move(state_.mark_a);
            if (!state_.playing) {
                std::lock_guard lock(shared_->mu);
                shared_->ended = false;
                shared_->playing = true;
                shared_->set_clock_locked(state_.mark_a);
                state_.playing = true;
                shared_->cv_video.notify_all();
                shared_->cv_audio.notify_all();
            }
        }
    }

    void apply(int what, double value) override {
        poll();
        if (!state_.ready || !std::isfinite(value)) return;
        switch (what) {
        case select_audio:
        case select_output:
        case fade:
        case guard_output:
        case reset_audio:
            configure_audio(what, value);
            break;
        case toggle_subtitle:
            if (state_.active_track) select_subtitle_track(0);
            else if (!state_.tracks.empty())
                select_subtitle_track(last_sub_track_ ? last_sub_track_ : state_.tracks.rows().front().id);
            else if (!state_.subtitle_busy) state_.subtitle_error = "请先导入字幕文件";
            break;
        case select_subtitle:
            select_subtitle_track(value);
            break;
        case subtitle_delay:
            if (state_.can_delay && !state_.subtitle_busy) {
                if (auto* e = find_sub(state_.active_track); e && e->external) {
                    e->delay_ms = static_cast<int>(std::lround(std::clamp(value, -5000.0, 5000.0)));
                    state_.delay_ms = e->delay_ms;
                    update_active_subtitle_text(state_.position, is_ended(), {});
                }
            }
            break;
        case toggle: {
            bool seek_needed = false;
            double seek_to = 0.0;
            {
                std::lock_guard lock(shared_->mu);
                if (!shared_->playing || shared_->ended) {
                    if (state_.mark_b >= 0 &&
                        (state_.position < state_.mark_a || state_.position >= state_.mark_b)) {
                        seek_needed = true;
                        seek_to = state_.mark_a;
                    } else if (shared_->ended) {
                        seek_needed = true;
                        seek_to = 0.0;
                    }
                    shared_->ended = false;
                    shared_->set_clock_locked(seek_needed ? seek_to : shared_->clock_now_locked());
                    shared_->playing = true;
                    state_.playing = true;
                } else {
                    const double now_pos = shared_->clock_now_locked();
                    shared_->set_clock_locked(now_pos);
                    shared_->playing = false;
                    state_.playing = false;
                    state_.position = now_pos;
                }
            }
            if (seek_needed) move(seek_to);
            shared_->cv_video.notify_all();
            shared_->cv_audio.notify_all();
            break;
        }
        case jump:
            move(state_.position + value);
            break;
        case seek:
            move(value);
            break;
        case speed: {
            value = std::clamp(value, 0.5, 2.0);
            std::lock_guard lock(shared_->mu);
            const double now_pos = shared_->clock_now_locked();
            shared_->rate = value;
            shared_->set_clock_locked(now_pos);
            state_.rate = value;
            shared_->cv_video.notify_all();
            shared_->cv_audio.notify_all();
            break;
        }
        case mute:
            if (state_.audio && !muted_during_poll_) {
                state_.muted = !state_.muted;
                std::lock_guard lock(shared_->mu);
                shared_->muted = state_.muted;
                shared_->cv_audio.notify_all();
            }
            break;
        case gain:
            state_.volume = std::clamp(value, 0.0, 1.0);
            {
                std::lock_guard lock(shared_->mu);
                shared_->volume = state_.volume;
            }
            break;
        case repeat:
            clear_marks();
            state_.loop = !state_.loop;
            {
                std::lock_guard lock(shared_->mu);
                shared_->loop = state_.loop;
            }
            break;
        case mark:
        case set_a:
        case set_b:
        case clear_range:
            edit_range(what);
            break;
        case step: {
            double ft = 1.0 / 24.0;
            {
                std::lock_guard lock(shared_->mu);
                if (shared_->playing) {
                    shared_->set_clock_locked(shared_->clock_now_locked());
                    shared_->playing = false;
                }
                shared_->ended = false;
                ft = shared_->frame_time;
            }
            state_.playing = false;
            const double from = state_.seeking ? state_.position : state_.frame_position;
            const double target = from + std::round(value) * ft;
            move(target < ft * 0.5 ? 0.0 : target + 0.00001);
            break;
        }
        }
    }

private:
    // ---- Audio device & settings management (UI thread) ----
    int device_key(const std::wstring& id) {
        const auto found = std::find(devices_.begin(), devices_.end(), id);
        if (found != devices_.end()) return int(found - devices_.begin()) + 1;
        devices_.push_back(id);
        return int(devices_.size());
    }

    void output_lost() {
        if (!state_.audio || !state_.mute_on_loss) return;
        muted_during_poll_ = true;
        state_.muted = true;
        state_.audio_error = "输出设备已断开，已静音";
        std::lock_guard lock(shared_->mu);
        shared_->muted = true;
    }

    void refresh_outputs() {
        const int previous = state_.output_id ? state_.output_id : system_output_;
        const auto list = enumerate_render_endpoints(enumerator_.Get());
        system_output_ = 0;
        std::vector<Track> outputs{{0, "跟随系统"}};
        outputs.reserve(1 + list.size());
        for (const auto& dev : list) {
            const int key = device_key(dev.id);
            outputs.push_back({key, dev.name.empty() ? "输出设备 " + std::to_string(key) : dev.name});
            if (dev.is_default) system_output_ = key;
        }
        state_.outputs.replace(std::move(outputs));
        if (previous && !state_.outputs.find(previous)) {
            output_lost();
        }
        if (state_.output_id == 0 && audio_thread_.joinable()) {
            std::lock_guard lock(shared_->mu);
            shared_->desired_device_id.clear();
            ++shared_->device_switch_seq;
            shared_->cv_audio.notify_all();
        }
    }

    void configure_audio(int what, double value) {
        if (!state_.audio || (state_.audio_busy && what != fade && what != guard_output)) return;
        state_.audio_error.clear();
        if (what == reset_audio) {
            state_.muted = true;
            state_.mute_on_loss = true;
            state_.volume = State{}.volume;
            {
                std::lock_guard lock(shared_->mu);
                shared_->muted = true;
                shared_->volume = state_.volume;
            }
            value = 0;
        }
        if (what == guard_output) state_.mute_on_loss = (value != 0);
        if (what == fade || what == reset_audio) {
            if (value == 0 || value == 150 || value == 300) {
                state_.fade_ms = static_cast<int>(value);
                std::lock_guard lock(shared_->mu);
                shared_->fade_ms = state_.fade_ms;
            } else {
                state_.audio_error = "无法设置淡入淡出";
            }
        }
        if (what == select_audio || what == reset_audio) {
            int init_id = 0;
            {
                std::lock_guard lock(shared_->mu);
                init_id = shared_->initial_audio_id;
            }
            const double id = (what == reset_audio) ? double(init_id) : value;
            if (id != state_.audio_track) {
                if (!state_.audio_tracks.accepts(id)) {
                    state_.audio_error = "找不到这条音轨";
                } else {
                    std::lock_guard lock(shared_->mu);
                    shared_->active_audio_id = static_cast<int>(id);
                    ++shared_->audio_switch_seq;
                    state_.audio_track = static_cast<int>(id);
                    state_.audio_busy = true;
                    shared_->cv_audio.notify_all();
                }
            }
        }
        if ((what == select_output || what == reset_audio) && value != state_.output_id) {
            if (value == 0) {
                std::lock_guard lock(shared_->mu);
                shared_->desired_device_id.clear();
                ++shared_->device_switch_seq;
                state_.output_id = 0;
                state_.audio_busy = true;
                shared_->cv_audio.notify_all();
            } else if (!state_.outputs.accepts(value)) {
                state_.audio_error = "找不到这个输出设备";
            } else {
                const int key = static_cast<int>(value);
                std::lock_guard lock(shared_->mu);
                shared_->desired_device_id = devices_[std::size_t(key - 1)];
                ++shared_->device_switch_seq;
                state_.output_id = key;
                state_.audio_busy = true;
                shared_->cv_audio.notify_all();
            }
        }
    }

    // ---- Seek & range helpers ----
    void move(double position) {
        const double target = std::clamp(position, 0.0, state_.duration);
        {
            std::lock_guard lock(shared_->mu);
            shared_->seek_target = target;
            ++shared_->seek_seq;
            shared_->ended = false;
            shared_->set_clock_locked(target);
            shared_->embedded_cues.clear();
        }
        state_.seeking = true;
        state_.position = target;
        shared_->cv_video.notify_all();
        shared_->cv_audio.notify_all();
    }

    void clear_marks() { state_.mark_a = state_.mark_b = -1; }

    void edit_range(int what) {
        if (what == clear_range || (what == mark && state_.mark_b >= 0)) {
            clear_marks();
            return;
        }
        if (state_.duration <= 0) return;
        if (what == set_a || (what == mark && state_.mark_a < 0)) {
            if (state_.mark_b >= 0 && state_.position >= state_.mark_b) return;
            state_.loop = false;
            {
                std::lock_guard lock(shared_->mu);
                shared_->loop = false;
            }
            state_.mark_a = state_.position;
            return;
        }
        double ft = 1.0 / 24.0;
        {
            std::lock_guard lock(shared_->mu);
            ft = shared_->frame_time;
        }
        if (what == set_b) {
            if (state_.mark_a < 0 || state_.position <= state_.mark_a) return;
        } else if (std::abs(state_.position - state_.mark_a) < ft * 0.5) {
            return;
        }
        state_.mark_b = state_.position;
        if (state_.mark_b < state_.mark_a) std::swap(state_.mark_a, state_.mark_b);
        move(state_.mark_a);
    }

    // ---- Subtitles ----
    SubEntry* find_sub(int id) {
        for (auto& e : sub_entries_) if (e.id == id) return &e;
        return nullptr;
    }

    void rebuild_subtitle_tracks() {
        std::vector<Track> tracks;
        tracks.reserve(sub_entries_.size());
        for (const auto& e : sub_entries_) tracks.push_back({e.id, e.name});
        state_.tracks.replace(std::move(tracks));
    }

    void select_subtitle_track(double id) {
        if (state_.subtitle_busy) return;
        if (id != 0 && !state_.tracks.accepts(id)) {
            state_.subtitle_error = "找不到这条字幕轨";
            return;
        }
        state_.subtitle_error.clear();
        const int target = static_cast<int>(id);
        if (state_.active_track == target) return;
        state_.active_track = target;
        if (target) last_sub_track_ = target;

        const auto* entry = find_sub(target);
        {
            std::lock_guard lock(shared_->mu);
            const int ff_stream = (entry && !entry->external) ? entry->embedded_ff_stream : -1;
            if (shared_->active_embedded_sub_stream != ff_stream) {
                shared_->active_embedded_sub_stream = ff_stream;
                shared_->embedded_cues.clear();
            }
        }
        update_active_subtitle_text(state_.position, is_ended(), {});
    }

    void update_active_subtitle_text(double pos, bool ended_now, const std::string& embedded_text) {
        const auto* entry = find_sub(state_.active_track);
        state_.can_delay = (entry && entry->external && entry->cues != nullptr);
        state_.delay_ms = state_.can_delay ? entry->delay_ms : 0;
        if (!entry || ended_now) {
            state_.subtitle_text.clear();
        } else if (entry->external && entry->cues) {
            state_.subtitle_text = entry->cues->at(pos - entry->delay_ms / 1000.0);
        } else if (!entry->external) {
            state_.subtitle_text = embedded_text;
        } else {
            state_.subtitle_text.clear();
        }
    }

    void poll_subtitles(double pos, bool ended_now, const std::string& embedded_text) {
        if (building_sub_.valid() &&
            building_sub_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            std::unique_ptr<CueIndex> cues;
            try { cues = building_sub_.get(); } catch (...) {}
            const fs::path finished_path = std::exchange(importing_path_, {});
            if (!cues) {
                std::error_code ec;
                state_.subtitle_error = fs::exists(finished_path, ec)
                    ? "无法载入字幕，请检查格式、编码和文件大小"
                    : "无法读取字幕文件";
            } else {
                // Atomically replace any existing external entry for this normalized path.
                SubEntry* existing = nullptr;
                for (auto& e : sub_entries_) {
                    if (e.external && e.path == finished_path) { existing = &e; break; }
                }
                if (existing) {
                    existing->cues = std::move(cues);
                    state_.active_track = existing->id;
                } else {
                    SubEntry entry;
                    entry.id = next_sub_id_++;
                    entry.external = true;
                    entry.path = finished_path;
                    auto fname = utf8_from_path(finished_path.filename());
#if !RELAY_PRODUCTION
                    if (state_.sample && fname == "dusk.zh-en.srt") fname = "中文 / English";
#endif
                    entry.name = fname.empty() ? "字幕轨 " + std::to_string(entry.id) : std::move(fname);
                    entry.cues = std::move(cues);
                    const int id = entry.id;
                    sub_entries_.push_back(std::move(entry));
                    rebuild_subtitle_tracks();
                    state_.active_track = id;
                }
                last_sub_track_ = state_.active_track;
                {
                    std::lock_guard lock(shared_->mu);
                    shared_->active_embedded_sub_stream = -1;
                    shared_->embedded_cues.clear();
                }
            }
        }
        state_.subtitle_busy = building_sub_.valid();
        if (!state_.subtitle_busy && !queued_import_.empty()) {
            import_track(std::exchange(queued_import_, {}));
        }
        update_active_subtitle_text(pos, ended_now, embedded_text);
    }

    // ---- Video worker thread ----
    void fail_video(const char* message) {
        std::lock_guard lock(shared_->mu);
        shared_->failed = true;
        shared_->error = message;
        shared_->open_done = true;
        shared_->cv_audio.notify_all();
    }

    void run_video(const fs::path& path, bool allow_audio) {
        const std::string utf8 = utf8_from_path(path);
        AVFormatContext* raw_fmt = nullptr;
        if (avformat_open_input(&raw_fmt, utf8.c_str(), nullptr, nullptr) < 0 || !raw_fmt) {
            fail_video("无法打开视频文件，请检查格式或文件是否损坏");
            return;
        }
        FormatPtr fmt(raw_fmt);
        if (avformat_find_stream_info(fmt.get(), nullptr) < 0) {
            fail_video("无法读取视频流信息，请检查文件是否完整");
            return;
        }

        const int vidx = av_find_best_stream(fmt.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (vidx < 0) {
            fail_video("该文件不包含可解码的视频轨");
            return;
        }
        const AVStream* vstream = fmt->streams[vidx];
        const double tb = av_q2d(vstream->time_base);
        const int rotation_cw = stream_rotation_cw(vstream);

        bool using_hw = false;
        BufferRefPtr hw_dev;
        CodecPtr vcodec = open_video_codec(vstream, true, using_hw, hw_dev);
        if (!vcodec) {
            fail_video("找不到合适的视频解码器");
            return;
        }

        // Collect audio & embedded text subtitle tracks.
        std::vector<StreamMeta> audio_list;
        int default_audio_id = 0;
        std::vector<StreamMeta> sub_list;
        for (unsigned i = 0; i < fmt->nb_streams; ++i) {
            const AVStream* st = fmt->streams[i];
            if (allow_audio && st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
                if (avcodec_find_decoder(st->codecpar->codec_id)) {
                    const int id = static_cast<int>(audio_list.size()) + 1;
                    audio_list.push_back({static_cast<int>(i), id, stream_track_title(st, id, "音轨")});
                    if (!default_audio_id && (st->disposition & AV_DISPOSITION_DEFAULT))
                        default_audio_id = id;
                }
            } else if (st->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE &&
                       is_text_subtitle_codec(st->codecpar->codec_id)) {
                const int id = static_cast<int>(sub_list.size()) + 1;
                sub_list.push_back({static_cast<int>(i), id, stream_track_title(st, id, "字幕轨")});
            }
        }
        if (!default_audio_id && !audio_list.empty()) default_audio_id = audio_list.front().id;

        // Compute origin PTS, duration, and nominal frame rate.
        double origin = 0.0;
        if (vstream->start_time != AV_NOPTS_VALUE) origin = vstream->start_time * tb;
        else if (fmt->start_time != AV_NOPTS_VALUE) origin = double(fmt->start_time) / AV_TIME_BASE;
        if (!std::isfinite(origin)) origin = 0.0;

        double dur = 0.0;
        if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0)
            dur = double(fmt->duration) / AV_TIME_BASE;
        else if (vstream->duration != AV_NOPTS_VALUE && vstream->duration > 0)
            dur = vstream->duration * tb;

        double fps = 0.0;
        AVRational fr = av_guess_frame_rate(fmt.get(), const_cast<AVStream*>(vstream), nullptr);
        if (fr.num <= 0 || fr.den <= 0) fr = vstream->avg_frame_rate;
        if (fr.num > 0 && fr.den > 0) fps = av_q2d(fr);
        const double ft = (fps > 1.0 && fps < 240.0) ? (1.0 / fps) : (1.0 / 24.0);
        const double display_fps = std::round(100.0 / ft) / 100.0;

        {
            std::lock_guard lock(shared_->mu);
            shared_->video_stream = vidx;
            shared_->origin_pts = origin;
            shared_->duration = dur;
            shared_->frame_time = ft;
            shared_->fps = display_fps;
            shared_->rotation_cw = rotation_cw;
            shared_->audio_streams = std::move(audio_list);
            shared_->embedded_subtitles = std::move(sub_list);
            shared_->has_audio = !shared_->audio_streams.empty();
            shared_->initial_audio_id = default_audio_id;
            shared_->active_audio_id = default_audio_id;
            shared_->open_done = true;
        }
        shared_->cv_audio.notify_all();

        // Embedded subtitle decoder (opened lazily when an embedded track is selected).
        int open_sub_stream = -1;
        CodecPtr sub_codec;

        PacketPtr pkt(av_packet_alloc());
        FramePtr decoded_frame(av_frame_alloc());
        FramePtr sw_frame(av_frame_alloc());
        FrameConverter converter;
        std::vector<std::uint8_t> rgba;

        struct ReadyFrame {
            double pts = 0.0;
            double duration = 0.0;
            FramePtr frame;
        };
        std::deque<ReadyFrame> pending;
        bool demux_eof = false;
        bool first_origin_checked = false;

        auto decode_embedded_sub = [&](const AVPacket* spkt) {
            int wanted_stream = -1;
            {
                std::lock_guard lock(shared_->mu);
                wanted_stream = shared_->active_embedded_sub_stream;
            }
            if (wanted_stream < 0 || spkt->stream_index != wanted_stream) return;
            if (open_sub_stream != wanted_stream) {
                sub_codec.reset();
                open_sub_stream = wanted_stream;
                const AVStream* st = fmt->streams[wanted_stream];
                if (const AVCodec* sc = avcodec_find_decoder(st->codecpar->codec_id)) {
                    CodecPtr c(avcodec_alloc_context3(sc));
                    if (c && avcodec_parameters_to_context(c.get(), st->codecpar) >= 0 &&
                        avcodec_open2(c.get(), sc, nullptr) >= 0) {
                        sub_codec = std::move(c);
                    }
                }
            }
            if (!sub_codec) return;
            AVSubtitle sub{};
            int got = 0;
            if (avcodec_decode_subtitle2(sub_codec.get(), &sub, &got, spkt) < 0 || !got) return;
            const AVStream* st = fmt->streams[wanted_stream];
            const double stb = av_q2d(st->time_base);
            const double base_pts = (spkt->pts != AV_NOPTS_VALUE) ? (spkt->pts * stb - origin) : 0.0;
            const double start = base_pts + sub.start_display_time / 1000.0;
            double end = base_pts + sub.end_display_time / 1000.0;
            if (end <= start && spkt->duration > 0) end = start + spkt->duration * stb;
            if (end <= start) end = start + 3.0;

            std::string combined;
            for (unsigned r = 0; r < sub.num_rects; ++r) {
                const AVSubtitleRect* rect = sub.rects[r];
                if (!rect) continue;
                std::string line;
                if (rect->type == SUBTITLE_ASS && rect->ass) line = parse_ass_packet(rect->ass);
                else if (rect->type == SUBTITLE_TEXT && rect->text) line = strip_subtitle_markup(rect->text, false);
                if (!line.empty()) {
                    if (!combined.empty()) combined += '\n';
                    combined += line;
                }
            }
            avsubtitle_free(&sub);
            if (!combined.empty()) {
                std::lock_guard lock(shared_->mu);
                if (shared_->active_embedded_sub_stream == wanted_stream) {
                    shared_->embedded_cues.push_back({std::max(0.0, start), std::max(0.0, end), std::move(combined)});
                    while (shared_->embedded_cues.size() > 32) shared_->embedded_cues.pop_front();
                }
            }
        };

        auto pull_next_frame = [&]() -> bool {
            while (pending.empty()) {
                int r = avcodec_receive_frame(vcodec.get(), decoded_frame.get());
                if (r == 0) {
                    FramePtr out(av_frame_alloc());
                    if (using_hw && decoded_frame->format == AV_PIX_FMT_D3D11) {
                        av_frame_unref(sw_frame.get());
                        if (av_hwframe_transfer_data(sw_frame.get(), decoded_frame.get(), 0) == 0) {
                            av_frame_copy_props(sw_frame.get(), decoded_frame.get());
                            av_frame_move_ref(out.get(), sw_frame.get());
                        } else {
                            // Hardware transfer failed: fall back to software decoder transparently.
                            av_frame_unref(decoded_frame.get());
                            bool dummy = false;
                            BufferRefPtr dummy_dev;
                            if (auto sw = open_video_codec(vstream, false, dummy, dummy_dev)) {
                                vcodec = std::move(sw);
                                using_hw = false;
                                hw_dev.reset();
                                av_seek_frame(fmt.get(), vidx, 0, AVSEEK_FLAG_BACKWARD);
                                continue;
                            }
                            return false;
                        }
                        av_frame_unref(decoded_frame.get());
                    } else {
                        av_frame_move_ref(out.get(), decoded_frame.get());
                    }

                    const std::int64_t ts = out->best_effort_timestamp != AV_NOPTS_VALUE
                        ? out->best_effort_timestamp : out->pts;
                    double raw_pts = (ts != AV_NOPTS_VALUE) ? (ts * tb) : origin;
                    if (!first_origin_checked) {
                        first_origin_checked = true;
                        if (vstream->start_time == AV_NOPTS_VALUE && fmt->start_time == AV_NOPTS_VALUE &&
                            ts != AV_NOPTS_VALUE) {
                            origin = raw_pts;
                            std::lock_guard lock(shared_->mu);
                            shared_->origin_pts = origin;
                        }
                    }
                    const double pts = std::max(0.0, raw_pts - origin);
                    const double fdur = out->duration > 0 ? out->duration * tb : ft;
                    pending.push_back({pts, fdur, std::move(out)});
                    return true;
                }
                if (r == AVERROR_EOF) {
                    return false;
                }
                if (r != AVERROR(EAGAIN)) {
                    return false;
                }
                if (demux_eof) {
                    return false;
                }

                // Read packets until we feed a video packet (or EOF).
                for (;;) {
                    const int rr = av_read_frame(fmt.get(), pkt.get());
                    if (rr < 0) {
                        demux_eof = true;
                        avcodec_send_packet(vcodec.get(), nullptr);
                        break;
                    }
                    if (pkt->stream_index == vidx) {
                        const int sr = avcodec_send_packet(vcodec.get(), pkt.get());
                        av_packet_unref(pkt.get());
                        if (sr < 0 && sr != AVERROR(EAGAIN)) {
                            // If hardware decoder rejects stream packets, fallback to software once.
                            if (using_hw) {
                                bool dummy = false;
                                BufferRefPtr dummy_dev;
                                if (auto sw = open_video_codec(vstream, false, dummy, dummy_dev)) {
                                    vcodec = std::move(sw);
                                    using_hw = false;
                                    hw_dev.reset();
                                    av_seek_frame(fmt.get(), vidx, 0, AVSEEK_FLAG_BACKWARD);
                                    continue;
                                }
                            }
                            return false;
                        }
                        break;
                    }
                    decode_embedded_sub(pkt.get());
                    av_packet_unref(pkt.get());
                }
            }
            return !pending.empty();
        };

        auto present_frame = [&](const ReadyFrame& rf) -> bool {
            int w = 0, h = 0;
            if (!converter.convert(rf.frame.get(), rotation_cw, 0, rgba, w, h)) return false;
            picture_.replace_rgba8(static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), rgba);
            std::lock_guard lock(shared_->mu);
            shared_->has_frame = true;
            shared_->frame_pts = rf.pts;
            shared_->frame_w = w;
            shared_->frame_h = h;
            if (rf.duration > 0.001 && rf.duration < 1.0 && shared_->fps <= 0.0) {
                shared_->frame_time = rf.duration;
                shared_->fps = std::round(100.0 / rf.duration) / 100.0;
            }
            return true;
        };

        // Perform a frame-accurate seek and immediately present the target frame.
        auto do_seek = [&](double target, std::uint64_t seq) -> bool {
            pending.clear();
            demux_eof = false;
            const double raw_target = target + origin;
            const std::int64_t seek_ts = (vstream->time_base.den > 0 && vstream->time_base.num > 0)
                ? static_cast<std::int64_t>(std::llround(raw_target / tb))
                : static_cast<std::int64_t>(std::llround(raw_target * AV_TIME_BASE));
            if (av_seek_frame(fmt.get(), vidx, seek_ts, AVSEEK_FLAG_BACKWARD) < 0) {
                avformat_seek_file(fmt.get(), vidx, INT64_MIN, seek_ts, seek_ts, 0);
            }
            avcodec_flush_buffers(vcodec.get());
            if (sub_codec) avcodec_flush_buffers(sub_codec.get());

            // Allow up to 1 ms (capped at 1/4 frame) for 1 ms containers like MKV/WebM/FLV
            // where 24/30/60 fps frame timestamps quantize to integer milliseconds.
            const double seek_eps = std::min(0.001, ft * 0.25);
            std::optional<ReadyFrame> chosen;
            for (;;) {
                {
                    std::lock_guard lock(shared_->mu);
                    if (shared_->stop || shared_->seek_seq != seq) return false;
                }
                if (!pull_next_frame()) break;
                auto cand = std::move(pending.front());
                pending.pop_front();
                if (!chosen || cand.pts <= target + seek_eps) {
                    chosen = std::move(cand);
                } else {
                    // Keep the first frame past target queued for smooth resume.
                    pending.push_front(std::move(cand));
                    break;
                }
            }

            if (chosen) {
                present_frame(*chosen);
            }
            std::lock_guard lock(shared_->mu);
            if (shared_->seek_seq == seq) {
                shared_->video_seek_done = seq;
                shared_->ended = false;
                shared_->set_clock_locked(target);
            }
            shared_->cv_audio.notify_all();
            return chosen.has_value();
        };

        // Decode initial frame (or perform initial seek, e.g. 4.5s poster for standalone demo).
        std::uint64_t init_seq = 0;
        double init_target = 0.0;
        {
            std::lock_guard lock(shared_->mu);
            init_seq = shared_->seek_seq;
            init_target = shared_->seek_target;
        }
        bool got_first = false;
        if (init_seq > 0) {
            got_first = do_seek(init_target, init_seq);
        } else if (pull_next_frame()) {
            auto first = std::move(pending.front());
            pending.pop_front();
            got_first = present_frame(first);
            if (got_first) {
                std::lock_guard lock(shared_->mu);
                shared_->set_clock_locked(first.pts);
            }
        }
        if (!got_first) {
            bool stopped = false;
            {
                std::lock_guard lock(shared_->mu);
                stopped = shared_->stop;
            }
            if (!stopped) fail_video("无法解码该视频的首帧");
            return;
        }

        // Main playback loop
        for (;;) {
            std::uint64_t req_seq = 0;
            double req_target = 0.0;
            bool playing = false;
            bool loop = false;
            double rate = 1.0;

            {
                std::unique_lock lock(shared_->mu);
                shared_->cv_video.wait(lock, [&] {
                    return shared_->stop ||
                           shared_->seek_seq != shared_->video_seek_done ||
                           (shared_->playing && !shared_->ended);
                });
                if (shared_->stop) return;
                if (shared_->seek_seq != shared_->video_seek_done) {
                    req_seq = shared_->seek_seq;
                    req_target = shared_->seek_target;
                } else {
                    playing = shared_->playing && !shared_->ended;
                    loop = shared_->loop;
                    rate = shared_->rate;
                }
            }

            if (req_seq > 0) {
                do_seek(req_target, req_seq);
                continue;
            }
            if (!playing) continue;

            if (!pull_next_frame()) {
                // Reached EOF
                bool should_loop = false;
                std::uint64_t loop_seq = 0;
                {
                    std::lock_guard lock(shared_->mu);
                    if (shared_->seek_seq != shared_->video_seek_done || shared_->stop) continue;
                    should_loop = shared_->loop && shared_->playing;
                    if (should_loop) {
                        shared_->seek_target = 0.0;
                        loop_seq = ++shared_->seek_seq;
                        shared_->set_clock_locked(0.0);
                        shared_->embedded_cues.clear();
                    } else {
                        shared_->ended = true;
                        shared_->playing = false;
                        if (shared_->duration > 0) shared_->set_clock_locked(shared_->duration);
                    }
                }
                shared_->cv_audio.notify_all();
                if (should_loop) do_seek(0.0, loop_seq);
                continue;
            }

            auto next = std::move(pending.front());
            pending.pop_front();

            // Pace presentation against the shared playback clock.
            for (;;) {
                std::unique_lock lock(shared_->mu);
                if (shared_->stop) return;
                if (shared_->seek_seq != shared_->video_seek_done) break;
                if (!shared_->playing || shared_->ended) {
                    pending.push_front(std::move(next));
                    break;
                }
                rate = shared_->rate;
                const double now_media = shared_->clock_now_locked();
                const double ahead = (next.pts - now_media) / std::max(0.1, rate);
                if (ahead <= 0.002) {
                    lock.unlock();
                    present_frame(next);
                    break;
                }
                const auto wait_dur = std::chrono::duration<double>(std::min(ahead, 0.05));
                shared_->cv_video.wait_for(lock, wait_dur);
            }
        }
    }

    // ---- Audio decode + WASAPI render worker thread ----
    void run_audio(const fs::path& path) {
        const HRESULT hr_co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        const bool co_ok = SUCCEEDED(hr_co);
        struct CoGuard {
            bool ok;
            ~CoGuard() { if (ok) CoUninitialize(); }
        } co_guard{co_ok};

        const std::string utf8 = utf8_from_path(path);
        AVFormatContext* raw_fmt = nullptr;
        if (avformat_open_input(&raw_fmt, utf8.c_str(), nullptr, nullptr) < 0 || !raw_fmt) return;
        FormatPtr fmt(raw_fmt);
        if (avformat_find_stream_info(fmt.get(), nullptr) < 0) return;

        ComPtr<IMMDeviceEnumerator> enumerator;
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));

        double origin = 0.0;
        std::vector<StreamMeta> tracks;
        {
            std::lock_guard lock(shared_->mu);
            origin = shared_->origin_pts;
            tracks = shared_->audio_streams;
        }
        if (tracks.empty()) return;

        auto find_ff_stream = [&](int track_id) -> int {
            for (const auto& t : tracks) if (t.id == track_id) return t.ff_index;
            return tracks.front().ff_index;
        };

        int cur_audio_id = 0;
        int cur_ff_stream = -1;
        CodecPtr acodec;
        SwrPtr swr;
        double atb = 1.0 / kAudioRate;

        auto open_audio_track = [&](int track_id, double seek_sec) -> bool {
            acodec.reset();
            swr.reset();
            const int sidx = find_ff_stream(track_id);
            if (sidx < 0 || sidx >= int(fmt->nb_streams)) return false;
            const AVStream* st = fmt->streams[sidx];
            const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
            if (!codec) return false;
            CodecPtr ctx(avcodec_alloc_context3(codec));
            if (!ctx || avcodec_parameters_to_context(ctx.get(), st->codecpar) < 0 ||
                avcodec_open2(ctx.get(), codec, nullptr) < 0)
                return false;

            AVChannelLayout out_layout{};
            av_channel_layout_default(&out_layout, kAudioChannels);
            AVChannelLayout in_layout{};
            if (ctx->ch_layout.nb_channels > 0) av_channel_layout_copy(&in_layout, &ctx->ch_layout);
            else av_channel_layout_default(&in_layout, 2);

            SwrContext* raw_swr = nullptr;
            const int sr = swr_alloc_set_opts2(&raw_swr,
                                               &out_layout, AV_SAMPLE_FMT_FLT, kAudioRate,
                                               &in_layout, ctx->sample_fmt, ctx->sample_rate,
                                               0, nullptr);
            av_channel_layout_uninit(&out_layout);
            av_channel_layout_uninit(&in_layout);
            if (sr < 0 || !raw_swr || swr_init(raw_swr) < 0) {
                if (raw_swr) swr_free(&raw_swr);
                return false;
            }
            swr.reset(raw_swr);
            acodec = std::move(ctx);
            cur_audio_id = track_id;
            cur_ff_stream = sidx;
            atb = av_q2d(st->time_base);

            const double raw_target = seek_sec + origin;
            const std::int64_t ts = (st->time_base.den > 0 && st->time_base.num > 0)
                ? static_cast<std::int64_t>(std::llround(raw_target / atb))
                : static_cast<std::int64_t>(std::llround(raw_target * AV_TIME_BASE));
            av_seek_frame(fmt.get(), sidx, ts, AVSEEK_FLAG_BACKWARD);
            avcodec_flush_buffers(acodec.get());
            return true;
        };

        // WASAPI state
        ComPtr<IAudioClient> client;
        ComPtr<IAudioRenderClient> render;
        UINT32 buf_frames = 0;
        bool wasapi_started = false;
        std::wstring open_device_id;
        bool open_device_valid = false;

        auto close_wasapi = [&] {
            if (client && wasapi_started) client->Stop();
            wasapi_started = false;
            render.Reset();
            client.Reset();
            buf_frames = 0;
            open_device_valid = false;
        };

        auto open_wasapi = [&](const std::wstring& desired_id) -> bool {
            close_wasapi();
            if (!enumerator) return false;
            ComPtr<IMMDevice> dev;
            HRESULT hr = desired_id.empty()
                ? enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &dev)
                : enumerator->GetDevice(desired_id.c_str(), &dev);
            if (FAILED(hr) || !dev) {
                std::lock_guard lock(shared_->mu);
                shared_->audio_error_event = desired_id.empty()
                    ? "没有可用的音频输出设备"
                    : "当前输出设备不可用，请切换设备";
                return false;
            }
            hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                               reinterpret_cast<void**>(client.GetAddressOf()));
            if (FAILED(hr) || !client) return false;

            WAVEFORMATEXTENSIBLE wf{};
            wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            wf.Format.nChannels = kAudioChannels;
            wf.Format.nSamplesPerSec = kAudioRate;
            wf.Format.wBitsPerSample = 32;
            wf.Format.nBlockAlign = kAudioChannels * 4;
            wf.Format.nAvgBytesPerSec = kAudioRate * wf.Format.nBlockAlign;
            wf.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
            wf.Samples.wValidBitsPerSample = 32;
            wf.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
            wf.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;

            constexpr DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
            constexpr REFERENCE_TIME buffer_duration = 600'000; // 60 ms
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, buffer_duration, 0,
                                    reinterpret_cast<const WAVEFORMATEX*>(&wf), nullptr);
            if (FAILED(hr)) {
                close_wasapi();
                return false;
            }
            if (FAILED(client->GetBufferSize(&buf_frames)) || !buf_frames ||
                FAILED(client->GetService(__uuidof(IAudioRenderClient),
                                          reinterpret_cast<void**>(render.GetAddressOf()))) || !render) {
                close_wasapi();
                return false;
            }
            open_device_id = desired_id;
            open_device_valid = true;
            return true;
        };

        // Initial setup
        int init_track = 0;
        std::wstring init_dev;
        double init_pos = 0.0;
        std::uint64_t done_seek = 0, done_track_seq = 0, done_dev_seq = 0;
        {
            std::lock_guard lock(shared_->mu);
            init_track = shared_->active_audio_id;
            init_dev = shared_->desired_device_id;
            init_pos = shared_->clock_now_locked();
            done_seek = shared_->seek_seq;
            done_track_seq = shared_->audio_switch_seq;
            done_dev_seq = shared_->device_switch_seq;
        }
        open_device_id = init_dev;
        open_audio_track(init_track, init_pos);
        {
            std::lock_guard lock(shared_->mu);
            shared_->audio_seek_done = done_seek;
            shared_->audio_switch_done = done_track_seq;
            shared_->device_switch_done = done_dev_seq;
        }

        PacketPtr pkt(av_packet_alloc());
        FramePtr aframe(av_frame_alloc());
        TempoScaler scaler;
        std::vector<float> resample_buf;
        std::vector<float> render_buf;
        bool audio_eof = false;
        double audio_cursor_media = init_pos;
        double seek_skip_until = init_pos;
        float fade_gain = 0.0f;
        bool was_audible = false;

        auto seek_audio = [&](double target) {
            scaler.reset();
            audio_eof = false;
            audio_cursor_media = target;
            seek_skip_until = target;
            if (!acodec || cur_ff_stream < 0) return;
            const AVStream* st = fmt->streams[cur_ff_stream];
            const double raw_target = target + origin;
            const std::int64_t ts = (st->time_base.den > 0 && st->time_base.num > 0)
                ? static_cast<std::int64_t>(std::llround(raw_target / atb))
                : static_cast<std::int64_t>(std::llround(raw_target * AV_TIME_BASE));
            av_seek_frame(fmt.get(), cur_ff_stream, ts, AVSEEK_FLAG_BACKWARD);
            avcodec_flush_buffers(acodec.get());
            if (swr) swr_init(swr.get());
        };

        auto decode_into_scaler = [&](int min_out_frames, double rate) {
            while (scaler.available_frames() < min_out_frames && !audio_eof && acodec) {
                int r = avcodec_receive_frame(acodec.get(), aframe.get());
                if (r == 0) {
                    const std::int64_t ts = aframe->best_effort_timestamp != AV_NOPTS_VALUE
                        ? aframe->best_effort_timestamp : aframe->pts;
                    const double frame_pts = ts != AV_NOPTS_VALUE ? (ts * atb - origin) : audio_cursor_media;
                    const double frame_dur = double(aframe->nb_samples) / std::max(1, aframe->sample_rate);
                    if (seek_skip_until > -1e8 && frame_pts + frame_dur <= seek_skip_until) {
                        av_frame_unref(aframe.get());
                        continue;
                    }

                    const int max_out = static_cast<int>(
                        av_rescale_rnd(swr_get_delay(swr.get(), aframe->sample_rate) + aframe->nb_samples,
                                       kAudioRate, aframe->sample_rate, AV_ROUND_UP));
                    resample_buf.resize(std::size_t(std::max(1, max_out)) * kAudioChannels);
                    std::uint8_t* out_planes[1] = {reinterpret_cast<std::uint8_t*>(resample_buf.data())};
                    const int got = swr_convert(swr.get(), out_planes, max_out,
                                                const_cast<const std::uint8_t**>(aframe->extended_data),
                                                aframe->nb_samples);
                    if (got > 0) {
                        int offset = 0;
                        if (seek_skip_until > -1e8) {
                            if (frame_pts < seek_skip_until) {
                                offset = static_cast<int>(std::llround((seek_skip_until - frame_pts) * kAudioRate));
                                offset = std::clamp(offset, 0, got);
                            }
                            if (got > offset) seek_skip_until = -1e9;
                        }
                        if (got > offset) {
                            scaler.push(resample_buf.data() + std::size_t(offset) * kAudioChannels,
                                        got - offset, rate);
                        }
                    }
                    av_frame_unref(aframe.get());
                    continue;
                }
                if (r == AVERROR_EOF) {
                    audio_eof = true;
                    scaler.flush();
                    break;
                }
                if (r != AVERROR(EAGAIN)) {
                    audio_eof = true;
                    scaler.flush();
                    break;
                }
                for (;;) {
                    const int rr = av_read_frame(fmt.get(), pkt.get());
                    if (rr < 0) {
                        avcodec_send_packet(acodec.get(), nullptr);
                        break;
                    }
                    if (pkt->stream_index == cur_ff_stream) {
                        avcodec_send_packet(acodec.get(), pkt.get());
                        av_packet_unref(pkt.get());
                        break;
                    }
                    av_packet_unref(pkt.get());
                }
            }
        };

        for (;;) {
            bool playing = false;
            bool muted = true;
            double volume = 0.65;
            double rate = 1.0;
            int fade_ms = 0;
            std::uint64_t want_seek_seq = 0;
            double want_seek_pos = 0.0;
            std::uint64_t want_track_seq = 0;
            int want_track_id = cur_audio_id;
            std::uint64_t want_dev_seq = 0;
            std::wstring want_dev_id;

            {
                std::unique_lock lock(shared_->mu);
                const auto busy_work = [&] {
                    return shared_->stop ||
                           shared_->seek_seq != shared_->audio_seek_done ||
                           shared_->audio_switch_seq != shared_->audio_switch_done ||
                           shared_->device_switch_seq != shared_->device_switch_done ||
                           (shared_->playing && !shared_->ended && !shared_->muted);
                };
                if (!busy_work()) {
                    if (client && wasapi_started) {
                        client->Stop();
                        client->Reset();
                        wasapi_started = false;
                    }
                    was_audible = false;
                    fade_gain = 0.0f;
                    shared_->cv_audio.wait(lock, busy_work);
                }
                if (shared_->stop) break;
                playing = shared_->playing && !shared_->ended;
                muted = shared_->muted;
                volume = shared_->volume;
                rate = shared_->rate;
                fade_ms = shared_->fade_ms;
                want_seek_seq = shared_->seek_seq;
                want_seek_pos = shared_->seek_target;
                want_track_seq = shared_->audio_switch_seq;
                want_track_id = shared_->active_audio_id;
                want_dev_seq = shared_->device_switch_seq;
                want_dev_id = shared_->desired_device_id;
            }

            // Handle audio track switch
            if (want_track_seq != done_track_seq) {
                double now_pos = 0.0;
                {
                    std::lock_guard lock(shared_->mu);
                    now_pos = shared_->clock_now_locked();
                }
                open_audio_track(want_track_id, now_pos);
                scaler.reset();
                audio_eof = false;
                audio_cursor_media = now_pos;
                seek_skip_until = now_pos;
                done_track_seq = want_track_seq;
                std::lock_guard lock(shared_->mu);
                shared_->audio_switch_done = done_track_seq;
            }

            // Handle output device switch
            if (want_dev_seq != done_dev_seq) {
                close_wasapi();
                open_device_id = want_dev_id;
                done_dev_seq = want_dev_seq;
                std::lock_guard lock(shared_->mu);
                shared_->device_switch_done = done_dev_seq;
            }

            // Handle seek
            if (want_seek_seq != done_seek) {
                if (client && wasapi_started) {
                    client->Stop();
                    client->Reset();
                    wasapi_started = false;
                }
                seek_audio(want_seek_pos);
                done_seek = want_seek_seq;
                std::lock_guard lock(shared_->mu);
                shared_->audio_seek_done = done_seek;
            }

            if (!playing || muted) {
                was_audible = false;
                continue;
            }

            // Lazily open WASAPI only when unmuted playback is actually requested.
            if (!open_device_valid) {
                if (!open_wasapi(open_device_id)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(40));
                    continue;
                }
            }

            if (!was_audible) {
                double now_pos = 0.0;
                {
                    std::lock_guard lock(shared_->mu);
                    now_pos = shared_->clock_now_locked();
                }
                if (std::abs(audio_cursor_media - now_pos) > 0.08) {
                    seek_audio(now_pos);
                }
                fade_gain = (fade_ms > 0) ? 0.0f : 1.0f;
                was_audible = true;
            }

            UINT32 padding = 0;
            HRESULT hr = client->GetCurrentPadding(&padding);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_SERVICE_NOT_RUNNING) {
                close_wasapi();
                std::lock_guard lock(shared_->mu);
                shared_->output_lost_event = true;
                continue;
            }
            if (FAILED(hr)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }

            const UINT32 avail = buf_frames > padding ? (buf_frames - padding) : 0;
            if (avail < 240) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }

            decode_into_scaler(static_cast<int>(avail), rate);
            render_buf.resize(std::size_t(avail) * kAudioChannels);
            const int got = scaler.pop(render_buf.data(), static_cast<int>(avail));
            if (got < int(avail)) {
                std::memset(render_buf.data() + std::size_t(got) * kAudioChannels, 0,
                            std::size_t(avail - got) * kAudioChannels * sizeof(float));
            }

            const float fade_step = (fade_ms > 0) ? (1.0f / (kAudioRate * (fade_ms / 1000.0f))) : 1.0f;
            const float gain_vol = static_cast<float>(volume);
            for (UINT32 i = 0; i < avail; ++i) {
                fade_gain = std::min(1.0f, fade_gain + fade_step);
                const float g = gain_vol * fade_gain;
                render_buf[i * 2] *= g;
                render_buf[i * 2 + 1] *= g;
            }

            BYTE* dst = nullptr;
            hr = render->GetBuffer(avail, &dst);
            if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                close_wasapi();
                std::lock_guard lock(shared_->mu);
                shared_->output_lost_event = true;
                continue;
            }
            if (SUCCEEDED(hr) && dst) {
                std::memcpy(dst, render_buf.data(), std::size_t(avail) * kAudioChannels * sizeof(float));
                render->ReleaseBuffer(avail, 0);
                if (!wasapi_started) {
                    client->Start();
                    wasapi_started = true;
                }
                audio_cursor_media += (double(avail) / kAudioRate) * rate;
                // Keep master clock gently aligned to rendered audio minus queued WASAPI latency.
                const double latency_media = (double(padding + avail) / kAudioRate) * rate;
                const double rendered_media = std::max(0.0, audio_cursor_media - latency_media);
                std::lock_guard lock(shared_->mu);
                if (shared_->playing && !shared_->ended && shared_->seek_seq == shared_->video_seek_done) {
                    const double cur = shared_->clock_now_locked();
                    if (std::abs(rendered_media - cur) > 0.025) {
                        shared_->set_clock_locked(rendered_media);
                    }
                }
            }
        }

        close_wasapi();
    }
};

} // namespace

std::unique_ptr<Backend> make_ffmpeg_backend(station::VideoSource video, bool from_home, bool sample) {
    return std::make_unique<FfmpegBackend>(std::move(video), from_home, sample);
}

} // namespace cine::detail

#endif // RELAY_ENABLE_FFMPEG
