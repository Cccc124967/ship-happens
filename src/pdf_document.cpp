#include "pdf_document.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cpp/fpdf_scopers.h>
#include <fpdf_annot.h>
#include <fpdf_edit.h>
#include <fpdf_save.h>
#include <fpdf_signature.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <locale>
#include <mutex>
#include <sstream>

namespace relaypdf {
namespace {
namespace fs = std::filesystem;
using Bytes = std::vector<unsigned char>;

// All PDFium calls (including destruction) run serially across viewers.
struct Runtime {
    std::mutex access;
    Runtime() { FPDF_InitLibrary(); }
    ~Runtime() { FPDF_DestroyLibrary(); }
};
Runtime& runtime() {
    static Runtime library;
    return library;
}
ScopedFPDFDocument load(const Bytes& bytes, const char* password = nullptr) {
    return ScopedFPDFDocument(FPDF_LoadMemDocument64(bytes.data(), bytes.size(), password));
}

FPDF_WIDESTRING wide(const std::wstring& text) {
    static_assert(sizeof(wchar_t) == sizeof(FPDF_WCHAR));
    return reinterpret_cast<FPDF_WIDESTRING>(text.c_str());
}

std::wstring utf16(const std::string& text) {
    if (text.empty() || text.size() > 16384 || text.find('\0') != text.npos) return {};
    std::wstring result(text.size(), 0);
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                        int(text.size()), result.data(), int(result.size()));
    result.resize(size);
    return result;
}

// FreeText keeps its UTF-16 /Contents. Its normal appearance uses vector
// outlines, so it also works on readers without a matching Chinese font.
struct OutlineContext {
    HDC dc = CreateCompatibleDC(nullptr);
    HFONT font = CreateFontW(-256, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_TT_ONLY_PRECIS, CLIP_DEFAULT_PRECIS,
                             NONANTIALIASED_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
    ~OutlineContext() {
        if (dc) DeleteDC(dc);
        if (font) DeleteObject(font);
    }
};

bool text_path(std::ostream& ap, const std::wstring& text, double width, double height) {
    OutlineContext ctx;
    const auto dc = ctx.dc;
    if (!dc || !ctx.font || !SelectObject(dc, ctx.font) || !SetBkMode(dc, TRANSPARENT)) return false;
    TEXTMETRICW tm{};
    if (!GetTextMetricsW(dc, &tm) || tm.tmHeight <= 0 || !BeginPath(dc)) return false;
    int lines = 0;
    LONG max_width = 0;
    for (size_t begin = 0; begin < text.size();) {
        const auto end = text.find_first_of(L"\r\n", begin);
        const auto length = int((end == text.npos ? text.size() : end) - begin);
        if (length) {
            SIZE size{};
            if (!GetTextExtentPoint32W(dc, text.data()+begin, length, &size) ||
                !TextOutW(dc, 0, lines*tm.tmHeight, text.data()+begin, length)) return false;
            max_width = std::max(max_width, size.cx);
        }
        ++lines;
        if (end == text.npos) break;
        begin = end + 1;
        if (text[end] == L'\r' && begin < text.size() && text[begin] == L'\n') ++begin;
    }
    if (!max_width || !lines || !EndPath(dc)) return false;
    const int count = GetPath(dc, nullptr, nullptr, 0);
    if (count < 1 || count > 1000000) return false;
    std::vector<POINT> points(count);
    std::vector<BYTE> types(count);
    if (GetPath(dc, points.data(), types.data(), count) != count) return false;

    const double scale = std::min(width / max_width, height / (lines * tm.tmHeight));
    const double top = (height - scale*lines*tm.tmHeight) * .5;
    for (int i = 0; i < count; ++i) {
        auto point = [&](int j) { ap << points[j].x * scale << ' ' << top + points[j].y * scale << ' '; };
        point(i);
        switch (types[i] & ~PT_CLOSEFIGURE) {
        case PT_MOVETO: ap << "m "; break;
        case PT_LINETO: ap << "l "; break;
        case PT_BEZIERTO:
            if (i + 2 >= count) return false;
            point(i+1); point(i+2); i += 2; ap << "c ";
            break;
        default: return false;
        }
        if (types[i] & PT_CLOSEFIGURE) ap << "h\n";
    }
    ap << "f\n";
    return true;
}

void oval(std::ostream& ap, double w, double h, double stroke) {
    const auto cx = w/2, cy = h/2, pad = stroke/2;
    const auto dx = (cx-pad)*.55228475, dy = (cy-pad)*.55228475;
    auto point = [&](double x, double y) { ap << x << ' ' << y << ' '; };
    point(cx,pad); ap << "m\n";
    point(cx+dx,pad); point(w-pad,cy-dy); point(w-pad,cy); ap << "c\n";
    point(w-pad,cy+dy); point(cx+dx,h-pad); point(cx,h-pad); ap << "c\n";
    point(cx-dx,h-pad); point(pad,cy+dy); point(pad,cy); ap << "c\n";
    point(pad,cy-dy); point(cx-dx,pad); point(cx,pad); ap << "c h S\n";
}

std::string rgb(InkColor c, bool fill) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::fixed << std::setprecision(6)
        << c.r/255. << ' ' << c.g/255. << ' ' << c.b/255. << (fill ? " rg" : " RG");
    return out.str();
}

bool annotate(FPDF_PAGE page, const Mark& mark) {
    const bool arrow = mark.kind == Kind::Arrow, text = mark.kind == Kind::Text;
    auto inside = [](float value) { return value >= -.00001f && value <= 1.00001f; };
    if (!inside(mark.x) || !inside(mark.y) || !inside(mark.x+mark.w) || !inside(mark.y+mark.h))
        return false;

    // Map a displayed paper point into PDF coordinates, including rotation
    // and crop origin. The same basis drives the appearance and native ink.
    struct Point { double x, y; };
    auto corner = [&](int x, int y, Point& p) {
        constexpr int unit = 1000000;
        return FPDF_DeviceToPage(page, 0, 0, unit, unit, 0, x*unit, y*unit, &p.x, &p.y) &&
               std::isfinite(p.x) && std::isfinite(p.y);
    };
    Point origin{}, right{}, down{};
    if (!corner(0,0,origin) || !corner(1,0,right) || !corner(0,1,down)) return false;
    const float pw = FPDF_GetPageWidthF(page), ph = FPDF_GetPageHeightF(page);
    if (!(pw>0 && ph>0 && std::isfinite(pw) && std::isfinite(ph))) return false;
    const float w = mark.w*pw, h = mark.h*ph;
    if (arrow ? std::hypot(w,h) < .001f : w < .001f || h < .001f) return false;
    const Point ex{(right.x-origin.x)/pw, (right.y-origin.y)/pw};
    const Point ey{(down.x-origin.x)/ph, (down.y-origin.y)/ph};
    const auto x = mark.x*pw, y = mark.y*ph;
    const Point start{origin.x + x*ex.x + y*ey.x, origin.y + x*ex.y + y*ey.y};
    auto map = [&](InkPoint p) -> FS_POINTF {
        return {float(start.x + p.x*ex.x + p.y*ey.x), float(start.y + p.x*ex.y + p.y*ey.y)};
    };

    const float stroke = text ? 0.f : arrow ? .003f*pw : std::min({.003f*pw, w*.4f, h*.4f});
    const auto type = text ? FPDF_ANNOT_FREETEXT : arrow ? FPDF_ANNOT_INK :
                      mark.kind == Kind::Box ? FPDF_ANNOT_SQUARE : FPDF_ANNOT_CIRCLE;
    ScopedFPDFAnnotation annot(FPDFPage_CreateAnnot(page, type));
    if (!annot || !FPDFAnnot_SetFlags(annot.get(), FPDF_ANNOT_FLAG_PRINT) ||
        !FPDFAnnot_SetBorder(annot.get(), 0, 0, stroke)) return false;
    const auto ink = ink_color(mark.color);
    if (!text && !FPDFAnnot_SetColor(annot.get(), FPDFANNOT_COLORTYPE_Color, ink.r,ink.g,ink.b,255))
        return false;

    const auto color = rgb(ink, text);
    std::ostringstream ap;
    ap.imbue(std::locale::classic());
    ap << std::fixed << std::setprecision(4) << "q\n"
       << ex.x << ' ' << ex.y << ' ' << ey.x << ' ' << ey.y
       << ' ' << start.x << ' ' << start.y << " cm\n" << color << '\n';
    if (!text) ap << stroke << " w\n";

    const auto a = map({0,0}), b = map({w,h});
    FS_RECTF rect{std::min(a.x,b.x),std::max(a.y,b.y),std::max(a.x,b.x),std::min(a.y,b.y)};
    if (text) {
        // FreeText uses /DA for the text color. /C would color its background.
        const auto content = utf16(mark.text);
        const auto da = L"/Helv 12 Tf " + std::wstring(color.begin(),color.end());
        if (content.empty() || !FPDFAnnot_SetStringValue(annot.get(), "Contents", wide(content)) ||
            !FPDFAnnot_SetStringValue(annot.get(), "DA", wide(da)) ||
            !text_path(ap,content,w,h)) return false;
    } else if (arrow) {
        // PDFium can create Ink but not Line annotations. Keep both paths in
        // /InkList so readers rebuilding the appearance preserve the arrowhead.
        const auto path = arrow_path(0,0,w,h,stroke);
        for (const auto p : path) {
            const auto q = map(p);
            rect.left = std::min(rect.left,q.x-stroke/2);
            rect.right = std::max(rect.right,q.x+stroke/2);
            rect.top = std::max(rect.top,q.y+stroke/2);
            rect.bottom = std::min(rect.bottom,q.y-stroke/2);
        }
        const FS_POINTF shaft[]{a,b}, head[]{map(path[2]),b,map(path[3])};
        if (FPDFAnnot_AddInkStroke(annot.get(),shaft,2) < 0 ||
            FPDFAnnot_AddInkStroke(annot.get(),head,3) < 0) return false;
        ap << "1 J 1 j\n0 0 m " << w << ' ' << h << " l\n"
           << path[2].x << ' ' << path[2].y << " m " << w << ' ' << h << " l "
           << path[3].x << ' ' << path[3].y << " l S\n";
    } else if (mark.kind == Kind::Box) {
        ap << stroke/2 << ' ' << stroke/2 << ' ' << w-stroke << ' ' << h-stroke << " re S\n";
    } else {
        oval(ap,w,h,stroke);
    }
    ap << "Q\n";
    const auto str = ap.view();
    return FPDFAnnot_SetRect(annot.get(), &rect) &&
           FPDFAnnot_SetAP(annot.get(), FPDF_ANNOT_APPEARANCEMODE_NORMAL,
                           wide(std::wstring(str.begin(), str.end())));
}

bool fits_bitmap(int width, double height) {
    return width > 0 && width <= 16384 && height > 0 && height <= 32768 &&
           width*height <= 32*1024*1024;
}

Bitmap raster(FPDF_PAGE page, int width, int height, unsigned char background) {
    Bitmap image{width,height,{}};
    image.pixels.resize(size_t(width)*height*4,background);
    ScopedFPDFBitmap target(FPDFBitmap_CreateEx(width,height,FPDFBitmap_BGRA,image.pixels.data(),width*4));
    if (!target) return {};
    FPDF_RenderPageBitmap(target.get(),page,0,0,width,height,0,FPDF_ANNOT|FPDF_REVERSE_BYTE_ORDER);
    return image;
}

struct Writer : FPDF_FILEWRITE {
    Bytes output;
    Writer() {
        version = 1;
        WriteBlock = [](FPDF_FILEWRITE* self, const void* block, unsigned long size) -> int {
            try {
                auto& out = static_cast<Writer*>(self)->output;
                auto data = static_cast<const unsigned char*>(block);
                out.insert(out.end(), data, data + size);
                return 1;
            } catch (...) { return 0; }
        };
    }
};

// Never truncate the source. A failed write or sharing violation leaves
// the destination intact; only our own exclusive temporary file is removed.
bool commit(const fs::path& file, const Bytes& bytes) {
    if (file.empty() || bytes.empty()) return false;
    const auto prefix = L".relay-pdf-" + std::to_wstring(GetCurrentProcessId()) + L"-";
    for (int i = 0; i < 64; ++i) {
        const auto temp = file.parent_path() / (prefix + std::to_wstring(i) + L".tmp");
        HANDLE h = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_FILE_EXISTS) continue;
            return false;
        }
        size_t pos = 0;
        while (pos < bytes.size()) {
            DWORD written = 0;
            const auto size = DWORD(std::min<size_t>(bytes.size()-pos, 1024*1024));
            if (!WriteFile(h, bytes.data()+pos, size, &written, nullptr) || written == 0) break;
            pos += written;
        }
        const bool flushed = pos == bytes.size() && FlushFileBuffers(h);
        const bool closed = CloseHandle(h);
        if (flushed && closed && MoveFileExW(temp.c_str(), file.c_str(),
                                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
        DeleteFileW(temp.c_str());
        return false;
    }
    return false;
}
} // namespace

Bitmap text_layer(const Mark& mark, int width, int height) try {
    if (mark.kind != Kind::Text || !fits_bitmap(width,height)) return {};
    std::lock_guard lock(runtime().access);
    ScopedFPDFDocument doc(FPDF_CreateNewDocument());
    if (!doc) return {};
    ScopedFPDFPage page(FPDFPage_New(doc.get(),0,width,height));
    if (!page || !annotate(page.get(),{0,Kind::Text,0,0,1,1,mark.text,mark.color})) return {};
    return raster(page.get(),width,height,0);
} catch (const std::exception&) { return {}; }

struct Document::Impl {
    Bytes bytes; // The PDFium handle borrows these until FPDF_CloseDocument.
    ScopedFPDFDocument doc;
    int pages = 0;
    bool locked = false;
};

Document::Document() { (void)runtime(); }
Document::~Document() {
    std::lock_guard lock(runtime().access);
    impl_.reset();
}
int Document::count() const { return impl_ ? impl_->pages : 0; }
bool Document::needs_password() const { return needs_password_; }
bool Document::read_only() const { return !impl_ || impl_->locked; }
std::string Document::error() const { return error_; }

bool Document::open(const fs::path& file, const std::string& password) try {
    std::lock_guard lock(runtime().access);
    needs_password_ = false;
    auto next = std::make_unique<Impl>();
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    const std::streamoff size = in.tellg();
    if (size <= 0) { error_ = "PDF 为空或无法读取"; return false; }
    next->bytes.resize(size_t(size));
    if (!in.seekg(0).read(reinterpret_cast<char*>(next->bytes.data()), size)) {
        error_ = "无法读取完整的 PDF"; return false;
    }
    next->doc = load(next->bytes, password.empty() ? nullptr : password.c_str());
    if (!next->doc) {
        const auto code = FPDF_GetLastError();
        needs_password_ = code == FPDF_ERR_PASSWORD;
        error_ = needs_password_ ? (password.empty() ? "请输入 PDF 密码" : "PDF 密码不正确") :
                 code == FPDF_ERR_SECURITY ? "不支持此 PDF 的加密方式" : "无法打开此 PDF";
        return false;
    }
    const auto doc = next->doc.get();
    next->pages = FPDF_GetPageCount(doc);
    if (next->pages <= 0) { error_ = "PDF 没有可读页面"; return false; }
    next->locked = FPDF_GetSecurityHandlerRevision(doc) >= 0 || FPDF_GetSignatureCount(doc) != 0 ||
                   !(FPDF_GetDocPermissions(doc) & (1UL << 5));
    impl_ = std::move(next);
    error_.clear();
    return true;
} catch (const std::exception&) { error_ = "PDF 过大或读取失败"; return false; }

float Document::aspect(int page) const {
    std::lock_guard lock(runtime().access);
    FS_SIZEF size{};
    if (page < 0 || page >= count() || !FPDF_GetPageSizeByIndexF(impl_->doc.get(),page,&size) ||
        size.height <= 0 || size.width <= 0 || !std::isfinite(size.width/size.height)) return 0;
    return size.width / size.height;
}

Bitmap Document::render(int page, int width, const std::vector<Mark>& pending) try {
    std::lock_guard lock(runtime().access);
    if (page < 0 || page >= count() || width <= 0) { error_ = "页面无效"; return {}; }
    // A disposable handle previews edits using exactly the saved appearances.
    // In particular no unsaved annotation can accumulate in the original.
    ScopedFPDFDocument preview;
    if (std::any_of(pending.begin(), pending.end(), [page](const Mark& m) { return m.page == page; })) {
        if (read_only() || !(preview = load(impl_->bytes))) { error_ = "无法预览标注"; return {}; }
    }
    ScopedFPDFPage p(FPDF_LoadPage(preview ? preview.get() : impl_->doc.get(), page));
    if (!p) { error_ = "无法读取此页"; return {}; }
    const auto h = width * double(FPDF_GetPageHeightF(p.get())) / FPDF_GetPageWidthF(p.get());
    if (!fits_bitmap(width,h)) {
        error_ = "页面过大，请缩小后重试"; return {};
    }
    for (const auto& mark : pending) {
        if (mark.page == page && !annotate(p.get(),mark)) { error_ = "无法绘制标注"; return {}; }
    }
    auto image = raster(p.get(),width,std::max(1,int(std::round(h))),255);
    if (image.pixels.empty()) { error_ = "页面渲染失败"; return {}; }
    error_.clear();
    return image;
} catch (const std::exception&) { error_ = "内存不足，无法渲染"; return {}; }

bool Document::save(const fs::path& file, const std::vector<Mark>& marks) try {
    std::lock_guard lock(runtime().access);
    if (read_only()) { error_ = "只读 PDF 无法保存"; return false; }
    auto next = std::make_unique<Impl>();
    if (marks.empty()) {
        next->bytes = impl_->bytes;
    } else {
        auto working = load(impl_->bytes);
        if (!working) { error_ = "无法准备 PDF 副本"; return false; }
        {
            ScopedFPDFPage page;
            int index = -1;
            for (const auto& mark : marks) {
                if (index != mark.page) {
                    page.reset();
                    index = mark.page;
                    if (index >= 0 && index < count()) page.reset(FPDF_LoadPage(working.get(), index));
                }
                if (!page || !annotate(page.get(), mark)) { error_ = "无法写入标注"; return false; }
            }
        }
        Writer writer;
        if (!FPDF_SaveAsCopy(working.get(), &writer, FPDF_NO_INCREMENTAL)) {
            error_ = "无法生成 PDF"; return false;
        }
        next->bytes = std::move(writer.output);
    }
    next->doc = load(next->bytes);
    if (!next->doc || FPDF_GetPageCount(next->doc.get()) != count()) {
        error_ = "保存校验失败，原文件未变"; return false;
    }
    next->pages = count();
    if (!commit(file,next->bytes)) { error_ = "保存失败，请检查文件占用或另存为"; return false; }
    impl_ = std::move(next);
    error_.clear();
    return true;
} catch (const std::exception&) { error_ = "保存失败，原文件未变"; return false; }

} // namespace relaypdf
