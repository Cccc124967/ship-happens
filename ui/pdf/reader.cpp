#include "reader.h"
#include "window_chrome.h"
#include "public_platform.h"
#include <windows.h>
#include <shellapi.h>

namespace relaypdf {
namespace {
thread_local std::weak_ptr<bool> active_editor;
std::string name_of(const Path& path) {
    return ship_platform::wide_to_utf8(path.filename().wstring());
}
bool sample(const Path& file) {
    std::error_code ec;
    return !file.empty() && std::filesystem::equivalent(file,sample_path(),ec);
}
float relative(float p, float origin, float span) {
    return std::clamp((p-origin)/span,0.f,1.f);
}
}
Path startup() {
    int count=0;
    auto args=CommandLineToArgvW(GetCommandLineW(),&count);
    Path startup;
    if(args && count>1 && _wcsicmp(Path(args[1]).extension().c_str(),L".pdf")==0)
        startup=args[1];
    if(args) LocalFree(args);
    return startup.empty()?sample_path():startup;
}
Path suggested(const std::string& filename) {
    auto name=std::filesystem::u8path(filename).filename().wstring();
    for(auto& c:name) if(c<32 || wcschr(L"<>:\"/\\|?*",c)) c=L'_';
    if(name.empty() || name==L"." || name==L"..") name=L"文档";
    return Path(name).replace_extension(L".pdf");
}
bool confirm_exit() {
    if(picker_active())return false;
    const auto changed=active_editor.lock();
    if(!changed || !*changed) return true;
    return MessageBoxW(GetActiveWindow(),L"仍有未保存的 PDF 标注。要放弃标注并关闭窗口吗？",
        L"什么寄吧 · PDF",MB_YESNO|MB_ICONWARNING|MB_DEFBUTTON2)==IDYES;
}
void Reader::guard() {
    if(close_guard) *close_guard=dirty() || (panel==type_note && !field.empty());
}
void Reader::start(const Path& file,const std::string& remote_title) {
    preview_title=remote_title;
    preview_path=remote_title.empty() ? Path{} : file;
    started=true;
    close_guard=std::make_shared<bool>(false);
    active_editor=close_guard;
    open(file,{});
}
void Reader::open(const Path& file,const std::string& pass) {
    if(file.empty())return;
    auto next_doc=std::make_shared<Document>();
    ++focus;
    if(!next_doc->open(file,pass)){
        field.clear();
        if(next_doc->needs_password()){
            if(pass.empty())attempt=0;
            else ++attempt;
            candidate=file;
            panel=password;
            message=pass.empty()?"":"密码不正确，请重试";
        }else{
            panel=none;
            message=next_doc->error();
            candidate.clear();
        }
        return;
    }
    if(panel==password){
        field.clear();
        message.clear();
        unlocked=std::move(next_doc);
        ++attempt;
        return;
    }
    activate(std::move(next_doc),file);
}
void Reader::finish_unlock(){
    if(unlocked && panel==password)activate(std::move(unlocked),candidate);
}
void Reader::activate(std::shared_ptr<Document> next_doc,Path file){
    reset_motion();
    cancel_drag();moves.clear();selected=-1;palette=false;
    doc=std::move(next_doc);path=file;example=sample(file);
    name=temporary() ? preview_title : name_of(path);candidate.clear();edits.clear();field.clear();
    page=0;count=doc->count();tool=hand;zoom=1;vx=vy=0;
    panel=none;message.clear();drag={};guard();
    repaint();
}
int Reader::render_width() const {
    // Bound both axes even on unusually tall scanned pages.
    return int(std::clamp(std::max(1600.f,1.65f*width()),1.f,3200.f*std::min(1.f,ratio)));
}
bool Reader::repaint() {
    ++epoch;
    image={};
    if(!doc)return false;
    ratio=doc->aspect(page);
    if(!(ratio>.005f && ratio<200.f)){ratio=1;message="页面尺寸异常";return false;}
    const auto px=render_width();
    auto bitmap=doc->render(page,px,edits);
    if(bitmap.width<=0 || bitmap.height<=0 || bitmap.pixels.empty()){
        message=doc->error().empty()?"此页无法渲染":doc->error();return false;
    }
    raster_width=px;
    image=Image::rgba8(bitmap.width,bitmap.height,bitmap.pixels);
    return true;
}
std::string Reader::status() const {
    if(!message.empty())return message;
    if(!doc)return "选择本机 PDF 文件";
    if(!writable())return "只读 · 受保护的文档";
    const std::string prefix=dirty() ? "未保存 · "+std::to_string(edits.size())+" 处标注" : "";
    if(selected>=0)return prefix+" · 拖动文字调整位置";
    if(dirty())return prefix;
    if(tool==arrow)return "从箭尾拖向箭头所指的位置";
    if(shape())return "在纸面上拖动，松开完成标注";
    if(tool==text)return "点击添加文字，拖动文字调整位置";
    if(temporary())return "云端预览 · 标注保存到本机";
    return example?"示例文档 · 修改后另存为":"本地 PDF";
}
std::string Reader::scale_label() const {return std::to_string(std::lround(100*zoom))+"%";}
std::string Reader::page_label() const {return std::to_string(doc?page+1:0)+" / "+std::to_string(count);}
void Reader::size(float w,float h) {
    if(drag.held && (w!=cw || h!=ch))cancel_drag();
    const auto old=base_width();
    cw=std::max(1.f,w);ch=std::max(1.f,h);
    ++resize_epoch;
    // Preserve the point at the middle of the canvas during window flights.
    const auto scale=base_width()/old;
    auto resize=[&](Pose& p){ p.vx*=scale;p.vy*=scale; };
    resize(*this);
    if(scaling.ms){ resize(scaling.from);resize(scaling.to); }
    if(turn.ms){
        const auto prior_width=prior.base_width();
        prior.cw=cw;prior.ch=ch;
        prior.vx*=prior.base_width()/prior_width;
        prior.vy*=prior.base_width()/prior_width;
    }
}
void Reader::reset_motion() {
    scroll={};scaling={};turn={};queued=-1;previous={};
}
bool Reader::needs_refine() const {
    return image && !leaving && !drag.held && panel==none && !animating() && render_width()>raster_width*1.1f;
}
void Reader::refine() {
    // Animate the existing texture and rasterize at most once after settling.
    if(!needs_refine())return;
    auto fallback=image;
    if(!repaint())image=std::move(fallback);
}
void Reader::zoom_to(float level,float x,float y) {
    if(!image)return;
    if(queued>=0)turn_to(queued);
    scaling.begin(*this,level,x,y,Clock::now(),station::viewer_motion_ms()*220/500);
    if(!scaling.ms)refine();
}
void Reader::turn_to(int index) {
    queued=-1;
    if(index==page)return;
    selected=-1;
    const int direction=index>page?1:-1;
    prior=*this;
    previous=image;
    zoom=target_zoom();scaling={};
    page=index;vx=vy=0;
    repaint();
    vy=direction*std::max(0.f,(height()-ch)*.5f);
    const int duration=previous && image ? station::viewer_motion_ms()*260/500 : 0;
    turn.begin(ch,direction,Clock::now(),duration);
    if(!turn.ms)previous={};
}
void Reader::step(int offset) {
    const int index=std::clamp(target_page()+offset,0,count-1);
    // Coalesce a burst into one destination instead of decoding every scan.
    if(turn.ms && turn.progress<.87f)queued=index==page ? -1 : index;
    else turn_to(index);
}
void Reader::wheel(Wheel e) {
    if(!doc || leaving || palette || request.active() || panel!=none || drag.held || e.x<0 || e.y<0 || e.x>=cw || e.y>=ch){
        scroll={};return;
    }
    const int offset=scroll.pages(e);
    if(e.control){
        const float ticks=float(std::clamp(e.delta/120.,-8.,8.));
        zoom_to(target_zoom()*std::pow(1.25f,ticks),e.x,e.y);
    }else if(offset){
        message.clear();
        step(offset);
    }
}
void Reader::advance(){
    ++frame;
    const auto now=Clock::now();
    if(turn.ms){
        turn.sample(now);
        if(!turn.ms)previous={};
        if(queued>=0 && turn.progress>=.87f)turn_to(queued);
    }
    if(scaling.ms){
        scaling.sample(*this,now);
        if(!scaling.ms)refine();
    }
}
bool Reader::on_paper(float x,float y) const {
    return image && !turn.ms && !request.active() && !palette && !leaving && panel==none &&
        x>=left() && x<=left()+width() && y>=top() && y<=top()+height();
}
int Reader::note_at(float x,float y) const {
    if((tool!=hand && tool!=text) || !on_paper(x,y))return -1;
    for(int i=int(edits.size())-1;i>=0;--i){
        const auto& mark=edits[i];
        if(mark.page!=page || mark.kind!=Kind::Text)continue;
        const float dx=x-left()-mark.x*width(),dy=y-top()-mark.y*height();
        if(dx>=-4 && dx<=mark.w*width()+4 && dy>=-4 && dy<=mark.h*height()+4)return i;
    }
    return -1;
}
Bounds Reader::note_bounds() const {
    if(selected<0 || selected>=int(edits.size()))return {};
    const auto& mark=edits[selected];
    const float w=mark.w*width(),h=mark.h*height();
    float x=mark.x*width(),y=mark.y*height();
    if(floating_text){
        x=std::clamp(x+drag.dx-drag.x,0.f,width()-w);
        y=std::clamp(y+drag.dy-drag.y,0.f,height()-h);
    }
    return {left()+x,top()+y,w,h};
}
void Reader::choose_ink(int index){
    if(index>=0 && index<ink_count)ink=index;
    palette=false;
    ++focus;
}
void Reader::down(float x,float y) {
    if(!on_paper(x,y) || (tool!=hand && !writable()))return;
    scaling.ms=0;
    selected=note_at(x,y);
    ++focus;message.clear();drag={true,x,y,x,y,selected};
}
// Render the paper without this note once. During a drag only the small
// transparent text layer moves, even on a large scanned drawing.
bool Reader::lift_text(){
    const auto& note=edits[drag.note];
    const float px=float(render_width());
    const int w=std::max(1,int(std::round(px*note.w)));
    const int h=std::max(1,int(std::round(px*note.h/ratio)));
    auto label=text_layer(note,w,h);
    if(label.pixels.empty())return false;
    auto remaining=edits;
    remaining.erase(remaining.begin()+drag.note);
    auto paper=doc->render(page,raster_width,remaining);
    if(paper.pixels.empty())return false;
    original_page=image;
    image=Image::rgba8(paper.width,paper.height,paper.pixels);
    floating_text=Image::rgba8(label.width,label.height,label.pixels);
    return true;
}
void Reader::cancel_drag(){
    if(original_page)image=std::move(original_page);
    original_page={};floating_text={};drag={};
}
void Reader::move(float x,float y){
    if(!drag.held)return;
    if(drag.note>=0){
        if(!floating_text && std::hypot(x-drag.x,y-drag.y)>2.f && !lift_text()){
            cancel_drag();message="无法移动文字";return;
        }
        drag.dx=x;drag.dy=y;
    }else if(tool==hand){
        pan(x-drag.dx,y-drag.dy);
        drag.dx=x;drag.dy=y;
    }else{
        drag.dx=std::clamp(x,left(),left()+width());
        drag.dy=std::clamp(y,top(),top()+height());
    }
}
void Reader::place_text(){
    if(!floating_text){cancel_drag();return;}
    const auto bounds=note_bounds();
    const auto index=size_t(drag.note);
    cancel_drag();
    auto& note=edits[index];
    const float x=std::clamp((bounds.x-left())/width(),0.f,1.f-note.w);
    const float y=std::clamp((bounds.y-top())/height(),0.f,1.f-note.h);
    if(std::abs(note.x-x)<1.e-6f && std::abs(note.y-y)<1.e-6f)return;
    const TextMove previous{edits.size(),index,note.x,note.y};
    note.x=x;note.y=y;
    const auto fallback=image;
    if(repaint())moves.push_back(previous);
    else {note.x=previous.x;note.y=previous.y;image=fallback;}
}
void Reader::up(float x,float y){
    if(!drag.held)return;
    move(x,y);
    if(!drag.held)return;
    if(drag.note>=0){place_text();return;}
    drag.held=false;
    if(tool==hand)return;
    if(tool==text){
        anchor_x=relative(drag.x,left(),width());
        anchor_y=relative(drag.y,top(),height());
        field.clear();panel=type_note;return;
    }
    if(tool==arrow){
        if(std::hypot(drag.width(),drag.height())<5.f)return;
        commit({page,Kind::Arrow,relative(drag.x,left(),width()),relative(drag.y,top(),height()),
                (drag.dx-drag.x)/width(),(drag.dy-drag.y)/height(),{},ink});
        return;
    }
    if(drag.width()<4 || drag.height()<4)return;
    commit({page,tool==box?Kind::Box:Kind::Oval,relative(drag.left(),left(),width()),
            relative(drag.top(),top(),height()),drag.width()/width(),drag.height()/height(),{},ink});
}
void Reader::commit(Mark mark){
    edits.push_back(std::move(mark));guard();message.clear();
    if(!repaint()){
        edits.pop_back();guard();repaint();
    }else if(edits.back().kind==Kind::Text)selected=int(edits.size())-1;
}
void Reader::undo_edit(){
    reset_motion();
    selected=-1;
    int target=edits.back().page;
    // A move belongs between two additions. Later additions must go first.
    if(!moves.empty() && moves.back().count==edits.size()){
        const auto move=moves.back();moves.pop_back();
        auto& note=edits[move.index];
        note.x=move.x;note.y=move.y;
        target=note.page;
        if(tool==text || tool==hand)selected=int(move.index);
    }else edits.pop_back();
    if(page!=target)vx=vy=0;
    page=target;guard();repaint();
}
void Reader::submit(const std::string& value){
    if(unlocking())return;
    if(panel==password){
        // Clear the input immediately after the open attempt. No password
        // is retained in the document state, preferences or history.
        const auto file=candidate;
        open(file,value);
        field.clear();
    }else if(panel==type_note){
        if(value.find_first_not_of(" \t\r\n")==std::string::npos)return;
        const auto wide=std::filesystem::u8path(value).wstring();
        float units=.35f;
        for(wchar_t c:wide)units+=c<128?.6f:1.f;
        const float font=std::min({.026f,.047f/ratio,.95f/units});
        const float w=std::min(.98f,units*font), h=font*1.28f*ratio;
        Mark mark{page,Kind::Text,std::min(anchor_x,1.f-w),std::min(anchor_y,1.f-h),w,h,value,ink};
        field.clear();panel=none;++focus;commit(std::move(mark));
    }
}
void Reader::write(const Path& target){
    std::error_code ec;
    if(!preview_path.empty() && std::filesystem::equivalent(target,preview_path,ec)){
        message="请选择临时预览以外的保存位置";
        return;
    }
    if(sample(target)){message="示例文件受保护，请另选文件名";return;}
    if(!doc->save(target,edits)){message=doc->error();return;}
    edits.clear();moves.clear();selected=-1;path=target;example=false;name=name_of(path);guard();
    message="已保存到本机";repaint();
    if(panel==unsaved)proceed(pending);
}
void Reader::picked(const PickResult& result){
    if(!request.active())return;
    const bool saving=request.saving();
    request={};
    ++focus;
    if(result.failed){message="文件选择失败，请重试";return;}
    // Cancel keeps both the current annotations and any pending save prompt.
    // Only activate() can retire the old document after a successful open.
    if(result.file.empty())return;
    if(saving)write(result.file);
    else open(result.file,{});
}
void Reader::proceed(int id){
    pending=-1;panel=none;
    if(id==back){leaving=true;if(close_guard)*close_guard=false;}
    else if(id==folder)request=pick_open();
}
void Reader::discard(){
    if(panel==unsaved && !request.active())proceed(pending);
}
void Reader::cancel(){
    if(unlocking() || request.active())return;
    if(panel!=none){panel=none;pending=-1;field.clear();message.clear();candidate.clear();guard();++focus;}
    else if(palette)palette=false;
    else if(drag.held)cancel_drag();
    else if(selected>=0)selected=-1;
    else if(tool!=hand)action(hand);
    else action(back);
}
void Reader::action(int id){
    if(request.active() || leaving)return;
    cancel_drag();palette=false;
    ++focus;
    if(id==save || id==save_as){
        if(!writable() || (panel!=none && panel!=unsaved))return;
        // The cache is not a save destination. A successful first save
        // switches path to the chosen local file, including on pending exit.
        if(temporary()){
            auto hint=suggested(preview_title);
            if(dirty())hint=hint.stem().wstring()+L" - 标注.pdf";
            request=pick_save(hint);
        }else if(id==save_as || example){
            const auto hint=path.stem().wstring()+L" - 标注.pdf";
            request=pick_save(example ? Path(hint) : path.parent_path()/hint);
        }else write(path);
        return;
    }
    if(panel!=none)return;
    message.clear();
    if(id==back || id==folder){
        reset_motion();
        if(dirty()){pending=id;panel=unsaved;}
        else proceed(id);
        return;
    }
    if(!doc)return;
    if(id>=hand && id<=text){
        if(id==hand || writable()){tool=id;selected=-1;}
    }else if(id==undo && dirty()){
        undo_edit();
    }else if(id==prev || id==next){
        step(id==next?1:-1);
    }else if(id==minus || id==plus || id==fit){
        zoom_to(id==fit ? 1.f : target_zoom()*(id==plus?1.25f:.8f),cw*.5f,ch*.5f);
    }
}
} // namespace relaypdf
