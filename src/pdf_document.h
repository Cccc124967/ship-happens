#pragma once

#include "pdf_ink.h"

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace relaypdf {

enum class Kind { Box, Oval, Text, Arrow };

// Page index starts at zero. Geometry is relative to the displayed page,
// including its built-in rotation, with (0,0) at the top left. For arrows,
// (x,y) is the tail and (w,h) is the signed displacement to the tip.
struct Mark {
    int page = 0;
    Kind kind = Kind::Box;
    float x = 0, y = 0, w = 0, h = 0;
    std::string text;  // UTF-8
    int color = 0;
    bool operator==(const Mark&) const = default;
};

struct Bitmap {
    int width = 0, height = 0;
    std::vector<unsigned char> pixels;  // tightly packed RGBA8
};

// A standalone text mark rendered against a transparent background.
Bitmap text_layer(const Mark& mark, int width, int height);

class Document {
public:
    Document();
    ~Document();
    Document(const Document&) = delete;
    Document& operator=(const Document&) = delete;
    bool open(const std::filesystem::path& file, const std::string& password = {});
    bool needs_password() const;
    bool read_only() const;
    int count() const;
    float aspect(int page) const; // width / height
    Bitmap render(int page, int width, const std::vector<Mark>& pending = {});

    // A successful save becomes the new base. Only pass unsaved marks.
    // On failure both the current base and any existing file are preserved.
    bool save(const std::filesystem::path& file, const std::vector<Mark>& marks);
    std::string error() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::string error_;
    bool needs_password_ = false;
};

} // namespace relaypdf
