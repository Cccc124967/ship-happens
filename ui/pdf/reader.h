#pragma once
#include "pdf_document.h"
#include "pdf_dialogs.h"
#include "svg_icon.h"
#include "page_motion.h"
#include <algorithm>
#include <cmath>

namespace relaypdf {
using Path = std::filesystem::path;
using Image = saya::jmn::ImageSource;

enum Action {
    hand, box, oval, arrow, text, undo, prev, next, minus, plus, fit,
    folder, save, save_as, back, expand, shrink, minimize, close
};
enum Panel { none, type_note, password, unsaved };
const Image& glyph(int id, bool dark);
Path startup();
Path suggested(const std::string& filename);
bool confirm_exit();

struct Drag {
    bool held = false;
    float x = 0, y = 0, dx = 0, dy = 0;
    int note=-1;
    float left() const { return std::min(x,dx); }
    float top() const { return std::min(y,dy); }
    float width() const { return std::abs(x-dx); }
    float height() const { return std::abs(y-dy); }
    bool operator==(const Drag&) const = default;
};
struct Bounds {
    float x=0, y=0, w=0, h=0;
};

struct TextMove {
    size_t count, index;
    float x, y;
    bool operator==(const TextMove&) const = default;
};

struct Reader : Viewport {
    Path path, candidate;
    Path preview_path;
    std::string preview_title;
    bool temporary() const { return !preview_path.empty() && path==preview_path; }
    PickRequest request;
    std::shared_ptr<Document> doc;
    // Hold the validated handle off-screen until the padlock has opened.
    std::shared_ptr<Document> unlocked;
    int attempt = 0;
    bool unlocking() const { return bool(unlocked); }
    void finish_unlock();
    Image image, previous;
    Viewport prior;
    Zoom scaling;
    PageTurn turn;
    WheelSteps scroll;
    int frame=0, queued=-1, raster_width=0;
    int resize_epoch=0;
    std::vector<Mark> edits;
    std::vector<TextMove> moves;
    Image original_page, floating_text;
    int selected=-1, ink=0;
    bool palette=false;
    std::shared_ptr<bool> close_guard;
    int page = 0, count = 0, tool = hand, panel = none, pending = -1;
    int focus = 0, epoch = 0;
    bool started = false, leaving = false, example = false;
    std::string name, message, field;
    float anchor_x = 0, anchor_y = 0;
    Drag drag;
    bool operator==(const Reader&) const = default;
    bool dirty() const { return !edits.empty(); }
    bool writable() const { return doc && !doc->read_only(); }
    bool shape() const { return tool==box || tool==oval || tool==arrow; }
    bool drawing() const { return drag.held && shape(); }
    bool on_paper(float x,float y) const;
    int note_at(float x,float y) const;
    Bounds note_bounds() const;
    Bounds preview() const;
    void choose_ink(int index);
    void cancel_drag();
    bool animating() const { return turn.ms || scaling.ms; }
    float target_zoom() const { return scaling.ms ? scaling.to.zoom : zoom; }
    int target_page() const { return queued<0 ? page : queued; }
    float stroke() const { return std::max(1.f,width()*.003f); }
    std::string status() const;
    std::string scale_label() const;
    std::string page_label() const;
    void start(const Path& file, const std::string& remote_title = {});
    void size(float w,float h);
    void wheel(Wheel event);
    void advance();
    bool needs_refine() const;
    void refine();
    void down(float x,float y);
    void move(float x,float y);
    void up(float x,float y);
    void action(int id);
    void cancel();
    void submit(const std::string& value);
    void discard();
    void picked(const PickResult& result);
    void guard();
private:
    bool lift_text();
    void place_text();
    void undo_edit();
    int render_width() const;
    void reset_motion();
    void turn_to(int index);
    void step(int offset);
    void zoom_to(float level,float x,float y);
    void open(const Path& file, const std::string& pass);
    void activate(std::shared_ptr<Document> next, Path file);
    void write(const Path& target);
    bool repaint();
    void commit(Mark mark);
    void proceed(int id);
};
Image outline(const Reader& reader);
} // namespace relaypdf
