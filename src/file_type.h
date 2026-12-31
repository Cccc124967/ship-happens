#pragma once

#include <string>
#include <string_view>

namespace station {

enum class FileKind {
    Other, Text, Code, Image, Video, Audio, Pdf, Document, Archive, Executable, Model, Font
};

// Hints for the v1.1 preview-url and thumb endpoints. The server still decides
// whether a particular request succeeds (including 415 and 204 respectively).
enum class ServerPreview { None, Image, Video, Pdf };

struct FileType {
    FileKind kind = FileKind::Other;
    ServerPreview preview = ServerPreview::None;
    bool thumbnail = false;
    std::string extension;  // Lowercase, no leading dot. Independent of badge width.

    const char* label() const noexcept;
    std::string badge() const;
    bool operator==(const FileType&) const = default;
};

// Classifies metadata only. An extension alone never enables a network preview.
FileType classify_file(std::string_view name, std::string_view content_type = {});

}  // namespace station
