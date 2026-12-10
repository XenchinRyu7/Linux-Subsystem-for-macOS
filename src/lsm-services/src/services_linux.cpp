#include "lsm/services.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <dlfcn.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
namespace lsm::services {
namespace {
bool has_cmd(const char* n){std::string p=std::getenv("PATH")?std::getenv("PATH"):"";size_t s=0;while(s<=p.size()){auto e=p.find(':',s);std::string d=p.substr(s,e==std::string::npos?std::string::npos:e-s);if(d.empty())d=".";if(::access((d+"/"+n).c_str(),X_OK)==0)return true;if(e==std::string::npos)break;s=e+1;}return false;}
bool run_stdin(const std::vector<std::string>& argv,const std::string& input){
 int pipefd[2];if(::pipe(pipefd)!=0)return false;pid_t pid=::fork();if(pid<0){::close(pipefd[0]);::close(pipefd[1]);return false;}
 if(pid==0){::dup2(pipefd[0],STDIN_FILENO);::close(pipefd[0]);::close(pipefd[1]);std::vector<char*> a;for(auto&s:argv)a.push_back(const_cast<char*>(s.c_str()));a.push_back(nullptr);::execvp(a[0],a.data());::_exit(127);}
 ::close(pipefd[0]);size_t off=0;while(off<input.size()){ssize_t n=::write(pipefd[1],input.data()+off,input.size()-off);if(n<=0)break;off+=static_cast<size_t>(n);}::close(pipefd[1]);
 int st=0;::waitpid(pid,&st,0);return WIFEXITED(st)&&WEXITSTATUS(st)==0;
}
bool run_capture(const std::vector<std::string>& argv,std::string& out){
 int pipefd[2];if(::pipe(pipefd)!=0)return false;pid_t pid=::fork();if(pid<0){::close(pipefd[0]);::close(pipefd[1]);return false;}
 if(pid==0){::dup2(pipefd[1],STDOUT_FILENO);::close(pipefd[0]);::close(pipefd[1]);std::vector<char*> a;for(auto&s:argv)a.push_back(const_cast<char*>(s.c_str()));a.push_back(nullptr);::execvp(a[0],a.data());::_exit(127);}
 ::close(pipefd[1]);char buf[4096];ssize_t n;out.clear();while((n=::read(pipefd[0],buf,sizeof(buf)))>0)out.append(buf,static_cast<size_t>(n));::close(pipefd[0]);
 int st=0;::waitpid(pid,&st,0);return WIFEXITED(st)&&WEXITSTATUS(st)==0;
}
}
// Native X11/Xwayland clipboard (selection owner + requester) via dlopen'd
// libX11, so clipboard sync works without wl-clipboard/xclip/xsel installed.
struct X11Clipboard {
    using Display = void; using Window = unsigned long; using Atom = unsigned long;
    struct XSelectionRequestEvent {int type;unsigned long serial;int send_event;Display* display;Window owner,requestor;Atom selection,target,property;unsigned long time;};
    struct XSelectionEvent {int type;unsigned long serial;int send_event;Display* display;Window requestor;Atom selection,target,property;unsigned long time;};
    union XEvent {int type;XSelectionRequestEvent xselectionrequest;XSelectionEvent xselection;long pad[24];};
    void* lib=nullptr; Display* dpy=nullptr; Window win=0;
    Atom clipboard=0, utf8=0, targets=0, prop=0, string_atom=0;
    Display* (*open_display)(const char*)=nullptr; int (*close_display)(Display*)=nullptr;
    int (*default_screen)(Display*)=nullptr; Window (*root_window)(Display*,int)=nullptr;
    Window (*create_simple_window)(Display*,Window,int,int,unsigned,unsigned,unsigned,unsigned long,unsigned long)=nullptr;
    Atom (*intern_atom)(Display*,const char*,int)=nullptr;
    int (*set_selection_owner)(Display*,Atom,Window,unsigned long)=nullptr;
    Window (*get_selection_owner)(Display*,Atom)=nullptr;
    int (*convert_selection)(Display*,Atom,Atom,Atom,Window,unsigned long)=nullptr;
    int (*get_window_property)(Display*,Window,Atom,long,long,int,Atom,Atom*,int*,unsigned long*,unsigned long*,unsigned char**)=nullptr;
    int (*change_property)(Display*,Window,Atom,Atom,int,int,const unsigned char*,int)=nullptr;
    int (*delete_property)(Display*,Window,Atom)=nullptr;
    int (*send_event)(Display*,Window,int,long,XEvent*)=nullptr;
    int (*pending)(Display*)=nullptr; int (*next_event)(Display*,XEvent*)=nullptr;
    int (*flush)(Display*)=nullptr; int (*free_fn)(void*)=nullptr;
    std::thread th; std::atomic<bool> running{false};
    std::mutex mu; std::condition_variable cv;
    std::string owned; bool have_owned=false;
    bool read_pending=false, read_done=false; std::string read_result;
    bool write_pending=false; std::string write_text; bool write_done=false;
    template<typename T> bool sym(T& fn,const char* n){fn=reinterpret_cast<T>(dlsym(lib,n));return fn!=nullptr;}
    bool open() {
        if (dpy) return true;
        if (!std::getenv("DISPLAY")) return false;
        lib=dlopen("libX11.so.6",RTLD_NOW|RTLD_LOCAL); if(!lib) return false;
        bool ok=sym(open_display,"XOpenDisplay")&&sym(close_display,"XCloseDisplay")&&
          sym(default_screen,"XDefaultScreen")&&sym(root_window,"XRootWindow")&&
          sym(create_simple_window,"XCreateSimpleWindow")&&sym(intern_atom,"XInternAtom")&&
          sym(set_selection_owner,"XSetSelectionOwner")&&sym(get_selection_owner,"XGetSelectionOwner")&&
          sym(convert_selection,"XConvertSelection")&&sym(get_window_property,"XGetWindowProperty")&&
          sym(change_property,"XChangeProperty")&&sym(delete_property,"XDeleteProperty")&&
          sym(send_event,"XSendEvent")&&sym(pending,"XPending")&&sym(next_event,"XNextEvent")&&
          sym(flush,"XFlush")&&sym(free_fn,"XFree");
        if(!ok) return false;
        dpy=open_display(nullptr); if(!dpy) return false;
        win=create_simple_window(dpy,root_window(dpy,default_screen(dpy)),0,0,1,1,0,0,0);
        clipboard=intern_atom(dpy,"CLIPBOARD",0); utf8=intern_atom(dpy,"UTF8_STRING",0);
        targets=intern_atom(dpy,"TARGETS",0); prop=intern_atom(dpy,"LSM_CLIPBOARD",0);
        string_atom=intern_atom(dpy,"STRING",0);
        running=true; th=std::thread([this]{loop();}); return true;
    }
    void handle_request(const XSelectionRequestEvent& req) {
        XEvent reply{}; reply.type=31; // SelectionNotify
        reply.xselection.requestor=req.requestor; reply.xselection.selection=req.selection;
        reply.xselection.target=req.target; reply.xselection.property=0; reply.xselection.time=req.time;
        std::string text; {std::lock_guard<std::mutex> lk(mu); text=owned;}
        Atom p=req.property?req.property:req.target;
        if (req.target==targets) {
            Atom list[3]={targets,utf8,string_atom};
            change_property(dpy,req.requestor,p,4 /*XA_ATOM*/,32,0 /*PropModeReplace*/,
                            reinterpret_cast<const unsigned char*>(list),3);
            reply.xselection.property=p;
        } else if (req.target==utf8||req.target==string_atom) {
            change_property(dpy,req.requestor,p,req.target,8,0,
                            reinterpret_cast<const unsigned char*>(text.data()),
                            static_cast<int>(text.size()));
            reply.xselection.property=p;
        }
        send_event(dpy,req.requestor,0,0,&reply); flush(dpy);
    }
    void do_read() {
        std::string result;
        if (get_selection_owner(dpy,clipboard)==win) {
            std::lock_guard<std::mutex> lk(mu); result=owned;
        } else {
            delete_property(dpy,win,prop);
            convert_selection(dpy,clipboard,utf8,prop,win,0 /*CurrentTime*/); flush(dpy);
            auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(700);
            while (std::chrono::steady_clock::now()<deadline) {
                if (pending(dpy)>0) {
                    XEvent ev{}; next_event(dpy,&ev);
                    if (ev.type==30) handle_request(ev.xselectionrequest);
                    else if (ev.type==31 && ev.xselection.property) {
                        Atom type=0; int fmt=0; unsigned long n=0,after=0; unsigned char* data=nullptr;
                        if (get_window_property(dpy,win,prop,0,1<<20,1,0,&type,&fmt,&n,&after,&data)==0&&data) {
                            result.assign(reinterpret_cast<const char*>(data),n); free_fn(data);
                        }
                        break;
                    } else if (ev.type==31) break;
                } else std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        {std::lock_guard<std::mutex> lk(mu); read_result=result; read_done=true;}
        cv.notify_all();
    }
    void loop() {
        while (running) {
            bool do_r=false,do_w=false; std::string wt;
            {std::lock_guard<std::mutex> lk(mu);
             if (read_pending){read_pending=false;do_r=true;}
             if (write_pending){write_pending=false;wt=write_text;do_w=true;}}
            if (do_w) {
                {std::lock_guard<std::mutex> lk(mu); owned=wt; have_owned=true;}
                set_selection_owner(dpy,clipboard,win,0); flush(dpy);
                {std::lock_guard<std::mutex> lk(mu); write_done=true;} cv.notify_all();
            }
            if (do_r) do_read();
            bool any=false;
            while (pending(dpy)>0) { any=true; XEvent ev{}; next_event(dpy,&ev);
                if (ev.type==30) handle_request(ev.xselectionrequest); }
            if (!any&&!do_r&&!do_w) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    bool read(std::string& out) {
        if (!open()) return false;
        std::unique_lock<std::mutex> lk(mu); read_done=false; read_pending=true;
        if (!cv.wait_for(lk,std::chrono::seconds(2),[this]{return read_done;})) return false;
        out=read_result; return true;
    }
    bool write(const std::string& text) {
        if (!open()) return false;
        std::unique_lock<std::mutex> lk(mu); write_text=text; write_done=false; write_pending=true;
        return cv.wait_for(lk,std::chrono::seconds(2),[this]{return write_done;});
    }
    ~X11Clipboard(){ running=false; if(th.joinable())th.join(); if(dpy)close_display(dpy); }
};
struct ClipboardBridge::Impl{
 X11Clipboard x11;
 TextCallback cb; std::atomic<bool> running{false}; std::thread th; mutable std::mutex mu; std::string last;
 static const char* find_qdbus(){
   if(has_cmd("qdbus6"))return "qdbus6";
   if(has_cmd("qdbus-qt6"))return "qdbus-qt6";
   if(has_cmd("qdbus"))return "qdbus";
   return nullptr;
 }
 std::string read_host() const {
   std::string out;
   if(std::getenv("WAYLAND_DISPLAY")&&has_cmd("wl-paste")&&run_capture({"wl-paste","--no-newline"},out))return out;
   if(const char* qdbus=find_qdbus();std::getenv("DBUS_SESSION_BUS_ADDRESS")&&qdbus&&run_capture({qdbus,"org.kde.klipper","/klipper","getClipboardContents"},out)){while(!out.empty()&&(out.back()=='\n'||out.back()=='\r'))out.pop_back();return out;}
   if(std::getenv("DISPLAY")&&has_cmd("xclip")&&run_capture({"xclip","-selection","clipboard","-o"},out))return out;
   if(std::getenv("DISPLAY")&&has_cmd("xsel")&&run_capture({"xsel","--clipboard","--output"},out))return out;
   if(const_cast<X11Clipboard&>(x11).read(out))return out;
   std::lock_guard<std::mutex> lk(mu);return last;
 }
 bool write_host(const std::string& text){
   bool ok=false;
   if(std::getenv("WAYLAND_DISPLAY")&&has_cmd("wl-copy"))ok=run_stdin({"wl-copy"},text);
   if(const char* qdbus=find_qdbus();!ok&&std::getenv("DBUS_SESSION_BUS_ADDRESS")&&qdbus){std::string ignored;ok=run_capture({qdbus,"org.kde.klipper","/klipper","setClipboardContents",text},ignored);}
   else if(std::getenv("DISPLAY")&&has_cmd("xclip"))ok=run_stdin({"xclip","-selection","clipboard","-i"},text);
   else if(std::getenv("DISPLAY")&&has_cmd("xsel"))ok=run_stdin({"xsel","--clipboard","--input"},text);
   if(!ok)ok=x11.write(text);
   std::lock_guard<std::mutex> lk(mu);last=text;return ok;
 }
};
ClipboardBridge::ClipboardBridge():impl_(std::make_unique<Impl>()){}
ClipboardBridge::~ClipboardBridge(){stop();}
bool ClipboardBridge::start(TextCallback cb){
 impl_->cb=std::move(cb);impl_->last=impl_->read_host();impl_->running=true;
 impl_->th=std::thread([this]{while(impl_->running){std::this_thread::sleep_for(std::chrono::milliseconds(500));std::string cur=impl_->read_host();bool changed=false;{std::lock_guard<std::mutex> lk(impl_->mu);if(cur!=impl_->last){impl_->last=cur;changed=true;}}if(changed&&impl_->cb)impl_->cb(cur);}});
 return true;
}
void ClipboardBridge::stop(){impl_->running=false;if(impl_->th.joinable())impl_->th.join();}
bool ClipboardBridge::set_host_text(const std::string& t){return impl_->write_host(t);}
std::string ClipboardBridge::get_host_text() const {return impl_->read_host();}

struct WasapiAudioBridge::Impl{
 int fd=-1;pid_t pid=-1;std::string device;bool init=false;uint32_t rate=48000;uint16_t channels=2;
};
WasapiAudioBridge::WasapiAudioBridge():impl_(std::make_unique<Impl>()){}
WasapiAudioBridge::~WasapiAudioBridge(){shutdown();}
bool WasapiAudioBridge::initialize(uint32_t sample_rate,uint16_t channels){
 shutdown();impl_->rate=sample_rate;impl_->channels=channels;
 std::vector<std::string> argv;
 if(has_cmd("pw-cat")){argv={"pw-cat","--playback","--format=f32","--rate="+std::to_string(sample_rate),"--channels="+std::to_string(channels),"-"};impl_->device="PipeWire (pw-cat)";}
 else if(has_cmd("pacat")){argv={"pacat","--playback","--format=float32le","--rate="+std::to_string(sample_rate),"--channels="+std::to_string(channels),"--latency-msec=20"};impl_->device="PulseAudio/PipeWire-Pulse (pacat)";}
 else return false;
 int pipefd[2];if(::pipe(pipefd)!=0)return false;pid_t pid=::fork();if(pid<0){::close(pipefd[0]);::close(pipefd[1]);return false;}
 if(pid==0){::dup2(pipefd[0],STDIN_FILENO);::close(pipefd[0]);::close(pipefd[1]);std::vector<char*> a;for(auto&s:argv)a.push_back(s.data());a.push_back(nullptr);::execvp(a[0],a.data());::_exit(127);}
 ::close(pipefd[0]);impl_->fd=pipefd[1];impl_->pid=pid;impl_->init=true;return true;
}
void WasapiAudioBridge::shutdown(){
 if(impl_->fd>=0)::close(impl_->fd);impl_->fd=-1;
 if(impl_->pid>0){int st=0;for(int i=0;i<20;++i){if(::waitpid(impl_->pid,&st,WNOHANG)==impl_->pid){impl_->pid=-1;break;}std::this_thread::sleep_for(std::chrono::milliseconds(50));}if(impl_->pid>0){::kill(impl_->pid,SIGTERM);::waitpid(impl_->pid,&st,0);impl_->pid=-1;}}
 impl_->init=false;
}
bool WasapiAudioBridge::write_float_pcm(const float* samples,uint32_t frame_count){
 if(!impl_->init||impl_->fd<0||!samples)return false;
 const char* p=reinterpret_cast<const char*>(samples);size_t bytes=static_cast<size_t>(frame_count)*impl_->channels*sizeof(float),off=0;
 while(off<bytes){ssize_t n=::write(impl_->fd,p+off,bytes-off);if(n<=0)return false;off+=static_cast<size_t>(n);}return true;
}
std::string WasapiAudioBridge::device_name() const {return impl_->device;}
bool WasapiAudioBridge::is_initialized() const noexcept {return impl_->init;}

bool SharedFolderManager::add_mapping(const SharedFolderMapping& m,std::string& err){
 if(m.id.empty()||m.host_path.empty()){err="mapping id and host_path are required";return false;}
 std::error_code ec;if(!std::filesystem::is_directory(m.host_path,ec)){err="host_path is not a directory: "+m.host_path;return false;}
 for(auto&x:mappings_)if(x.id==m.id){x=m;return true;}
 mappings_.push_back(m);return true;
}
bool SharedFolderManager::remove_mapping(const std::string& id){
 for(size_t i=0;i<mappings_.size();++i)if(mappings_[i].id==id){mappings_.erase(mappings_.begin()+static_cast<long>(i));return true;}return false;
}
std::vector<SharedFolderMapping> SharedFolderManager::list() const {return mappings_;}
bool SharedFolderManager::resolve_safe_host_path(const std::string& id,const std::string& rel,std::string& out) const {
 for(auto&m:mappings_)if(m.id==id){
   namespace fs=std::filesystem;std::error_code ec;
   fs::path base=fs::weakly_canonical(fs::path(m.host_path),ec);if(ec)return false;
   fs::path target=fs::weakly_canonical(base/fs::path(rel),ec);if(ec)return false;
   std::string b=base.string(),t=target.string();
   if(t!=b&&(t.rfind(b+"/",0)!=0))return false;
   out=t;return true;
 }
 return false;
}
} // namespace lsm::services
