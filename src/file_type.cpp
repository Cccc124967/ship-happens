#include "file_type.h"

#include <algorithm>

namespace station {
namespace {

using Kind = FileKind;
using View = std::string_view;

std::string lower_ascii(View value) {
    std::string out(value);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    }
    return out;
}

View trim(View s) {
    constexpr View space = " \t\r\n";
    const auto first = s.find_first_not_of(space);
    if (first == View::npos) return {};
    return s.substr(first, s.find_last_not_of(space) - first + 1);
}

// Tokens are matched in full, e.g. "ts" must not match "mts".
bool one_of(View token, View words) {
    if (token.empty()) return false;
    while (!words.empty()) {
        const auto end = words.find(' ');
        if (token == words.substr(0, end)) return true;
        if (end == View::npos) break;
        words.remove_prefix(end + 1);
    }
    return false;
}

struct Rule { Kind kind; View words; };
constexpr Rule extensions[] = {
    {Kind::Executable, "exe msi msix msp com dll sys scr cpl ocx appx apk deb rpm dmg appimage"},
    {Kind::Image, "jpg jpeg jpe jfif png apng gif webp bmp ico svg svgz tif tiff heic heif avif jxl raw dng psd"},
    {Kind::Video, "mp4 webm m4v mov mkv avi flv wmv mpeg mpg mts m2ts 3gp ogv"},
    {Kind::Audio, "mp3 wav flac ogg oga opus m4a aac alac wma aiff aif mid midi"},
    {Kind::Pdf, "pdf"},
    {Kind::Document, "doc docx docm xls xlsx xlsm ppt pptx pptm rtf odt ods odp pages numbers key epub wps"},
    {Kind::Archive, "zip zipx rar 7z tar gz gzip tgz bz bz2 tbz tbz2 xz txz zst tzst lz lz4 cab iso jar war"},
    {Kind::Text, "txt text md markdown mdx rst log csv tsv srt vtt lrc nfo"},
    {Kind::Code, "pug jade html htm css scss sass less xml xsl vue svelte js jsx mjs cjs ts tsx "
                 "json jsonc jsonl yaml yml toml ini cfg conf sql graphql jmn cmake diff patch "
                 "c h cc hh cxx hxx cpp hpp cs java kt kts swift go rs py pyw php rb lua dart "
                 "sh bash zsh fish ps1 bat cmd vbs asm gradle dockerfile"},
    {Kind::Model, "prt step stp iges igs x_t x_b stl obj 3mf gltf glb fbx dwg dxf blend sldprt sldasm"},
    {Kind::Font, "ttf otf ttc woff woff2 eot"}
};

Kind by_name(View name, View ext) {
    if (one_of(name, "dockerfile makefile cmakelists.txt .gitignore .gitattributes .env .editorconfig"))
        return Kind::Code;
    if (one_of(name, "readme license licence changelog authors")) return Kind::Text;
    for (const auto& rule : extensions) {
        if (one_of(ext, rule.words)) return rule.kind;
    }
    return Kind::Other;
}

Kind resolve(View mime, Kind named, View ext) {
    // Keep an executable filename visible as such, even if renamed or paired
    // with a surprising MIME. File classification is never permission to run it.
    if (named == Kind::Executable ||
        one_of(mime, "application/x-msdownload application/x-msdos-program application/x-ms-dos-executable "
                     "application/x-dosexec application/vnd.microsoft.portable-executable application/x-executable "
                     "application/x-msi application/vnd.android.package-archive"))
        return Kind::Executable;
    if (mime == "application/pdf") return Kind::Pdf;
    if (mime.starts_with("image/")) return Kind::Image;
    if (mime.starts_with("audio/")) return Kind::Audio;
    if (mime.starts_with("video/")) return Kind::Video;
    if (mime.starts_with("font/")) return Kind::Font;
    if (mime.starts_with("model/")) return Kind::Model;
    if (mime.starts_with("application/vnd.openxmlformats-officedocument.") ||
        mime.starts_with("application/vnd.oasis.opendocument.") ||
        one_of(mime, "application/msword application/vnd.ms-excel application/vnd.ms-powerpoint application/rtf"))
        return Kind::Document;
    // The upload sniffer sees ZIP containers and plain text, not their subtypes.
    if (one_of(mime, "application/zip application/x-zip-compressed")) {
        if (named == Kind::Document || named == Kind::Model) return named;
        return Kind::Archive;
    }
    if (one_of(mime, "application/gzip application/x-gzip application/x-tar application/x-bzip2 application/x-xz "
                     "application/x-7z-compressed application/x-rar-compressed application/vnd.rar application/zstd"))
        return Kind::Archive;
    if (ext == "svg" && one_of(mime, "text/plain text/xml application/xml")) return Kind::Image;
    if (mime == "text/plain") {
        if (named == Kind::Code || named == Kind::Model) return named;
        return Kind::Text;
    }
    if (one_of(mime, "text/html text/css text/javascript text/xml application/javascript application/xml "
                     "application/json application/x-sh application/yaml") ||
        mime.ends_with("+json") || mime.ends_with("+xml") || mime.starts_with("text/x-"))
        return Kind::Code;
    if (mime.starts_with("text/")) return Kind::Text;
    return named;
}

}  // namespace

FileType classify_file(std::string_view name, std::string_view content_type) {
    FileType type;
    const auto slash = name.find_last_of("/\\");
    if (slash != View::npos) name.remove_prefix(slash + 1);
    const auto base = lower_ascii(trim(name));
    const auto dot = base.find_last_of('.');
    if (dot != std::string::npos && dot != 0) type.extension = base.substr(dot + 1);
    const auto mime = lower_ascii(trim(content_type.substr(0, content_type.find(';'))));
    type.kind = resolve(mime, by_name(base, type.extension), type.extension);
    if (type.kind == Kind::Executable) return type;

    if (one_of(mime, "image/jpeg image/png image/gif image/webp")) type.preview = ServerPreview::Image;
    else if (one_of(mime, "video/mp4 video/webm")) type.preview = ServerPreview::Video;
    else if (mime == "application/pdf") type.preview = ServerPreview::Pdf;
    type.thumbnail = (mime.starts_with("image/") && mime != "image/svg+xml") ||
                     mime.starts_with("video/") || mime.starts_with("audio/");
    return type;
}

const char* FileType::label() const noexcept {
    switch (kind) {
        case Kind::Text: return "文本";
        case Kind::Code: return "代码";
        case Kind::Image: return "图像";
        case Kind::Video: return "视频";
        case Kind::Audio: return "音频";
        case Kind::Pdf: return "PDF";
        case Kind::Document: return "文档";
        case Kind::Archive: return "压缩包";
        case Kind::Executable: return "程序";
        case Kind::Model: return "模型";
        case Kind::Font: return "字体";
        case Kind::Other: return "文件";
    }
    return "文件";
}

std::string FileType::badge() const {
    if (kind == Kind::Executable && by_name({},extension) != Kind::Executable) return "BIN";
    if (!extension.empty() && extension.size() <= 4 &&
        std::all_of(extension.begin(), extension.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
        })) {
        auto tag = extension;
        for (auto& c : tag) if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
        return tag;
    }
    return kind == Kind::Other ? "FILE" : label();
}

}  // namespace station
