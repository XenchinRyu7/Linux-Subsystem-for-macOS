#include "lsm/provisioner.hpp"
#include "lsm/app_registry.hpp"
#include "lsm/guest_app_sync.hpp"
#include "lsm/host_probe.hpp"
#include "lsm/qemu_extra_args.hpp"
#include "lsm/qmp_unix.hpp"
#include "lsm/recovery_script.hpp"
#include "lsm/setup_assistant.hpp"
#include "lsm/shell_integration.hpp"
#include "lsm/setup_options.hpp"
#include "lsm/smbios.hpp"
#include "lsm/tcc_grant.hpp"
#include "lsm/version.hpp"
#include "lsm/vm_import.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <cmath>
#include <cstring>
#include <ctime>
#include <sys/stat.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <netinet/in.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
namespace lsm::runtime {
namespace fs=std::filesystem;
namespace {
std::string esc(const std::string& s){std::string o;for(char c:s){if(c=='"'||c=='\\')o+='\\';if(c=='\n')o+="\\n";else o+=c;}return o;}
bool executable(const fs::path& p){return ::access(p.c_str(),X_OK)==0;}
std::string find_in_path(const char* name){
 const char* path=std::getenv("PATH");if(!path)return {};std::string p=path;size_t s=0;
 while(s<=p.size()){auto e=p.find(':',s);std::string d=p.substr(s,e==std::string::npos?std::string::npos:e-s);if(d.empty())d=".";fs::path c=fs::path(d)/name;if(executable(c))return c.string();if(e==std::string::npos)break;s=e+1;}
 return {};
}

std::string find_reims_ctl(const std::string& root){
 std::vector<fs::path> candidates={fs::path(root)/"cache"/"cargo"/"bin"/"reims-ctl",fs::path(root)/"runtime"/"reims-ctl"/"bin"/"reims-ctl",fs::path(root)/"bin"/"reims-ctl"};
 if(const char* home=std::getenv("HOME");home&&*home){candidates.push_back(fs::path(home)/".cargo"/"bin"/"reims-ctl");candidates.push_back(fs::path(home)/".local"/"bin"/"reims-ctl");}
 for(auto&c:candidates)if(executable(c))return c.string();
 return find_in_path("reims-ctl");
}

// reims-ctl places the QMP socket in $XDG_RUNTIME_DIR/reims-ctl/<vm>.qmp,
// not in the VM folder. Looking only for vm_dir/qmp.sock made vm_running()
// always false: installer screen capture never worked and the TCC csr
// restore ran while the VM was still up. Resolve env override, then the
// in-folder socket (direct QEMU), then the reims-ctl runtime socket.
std::string qmp_socket_for(const std::string& vm_dir){
 if(const char* e=std::getenv("LSM_QMP_SOCKET");e&&*e)return e;
 std::string local=vm_dir+"/qmp.sock";
 std::error_code ec;
 if(fs::exists(local,ec))return local;
 std::string vm=fs::path(vm_dir).filename().string();
 std::vector<std::string> dirs;
 if(const char* x=std::getenv("XDG_RUNTIME_DIR");x&&*x)dirs.push_back(x);
 dirs.push_back("/run/user/"+std::to_string(::getuid()));
 for(auto&d:dirs){
   std::string cand=d+"/reims-ctl/"+vm+".qmp";
   if(fs::exists(cand,ec))return cand;
 }
 // Neither exists yet (QEMU still starting): the in-folder socket is
 // where current reims-ctl puts it, and screendump/send-key must agree
 // on one path. Returning the runtime path here made picker send-key
 // connect to a socket that never appears while screendump (built a
 // moment later, local socket present) worked (Tahoe, 2026-12-08).
 return local;
}
int run_capture(const std::vector<std::string>& argv,std::string& out,const std::string& root=""){
 int pipefd[2];if(::pipe(pipefd)!=0)return 127;pid_t pid=::fork();if(pid<0){::close(pipefd[0]);::close(pipefd[1]);return 127;}
 if(pid==0){if(!root.empty()){::setenv("XDG_DATA_HOME",(root+"/runtime").c_str(),1);::setenv("XDG_CACHE_HOME",(root+"/cache").c_str(),1);
   {std::string ld=root+"/deps/usr/lib";if(const char* home=std::getenv("HOME");home&&*home)ld+=":"+std::string(home)+"/.local/opt/reims-deps/usr/lib";
    if(const char* old=std::getenv("LD_LIBRARY_PATH");old&&*old)ld+=":"+std::string(old);
    ::setenv("LD_LIBRARY_PATH",ld.c_str(),1);}
   std::string cfg=root+"/xdg-config";std::error_code ec;fs::create_directories(cfg,ec);::setenv("XDG_CONFIG_HOME",cfg.c_str(),1);}
   // lsmd is often started outside the graphical session. reims-ctl needs
   // the session bus/display to open the full-desktop window, so recover
   // the standard per-user runtime locations when they are absent.
   std::string runtime="/run/user/"+std::to_string(::getuid());
   if(::access(runtime.c_str(),F_OK)==0){
     if(!std::getenv("XDG_RUNTIME_DIR"))::setenv("XDG_RUNTIME_DIR",runtime.c_str(),1);
     if(!std::getenv("DBUS_SESSION_BUS_ADDRESS"))::setenv("DBUS_SESSION_BUS_ADDRESS",("unix:path="+runtime+"/bus").c_str(),1);
     if(!std::getenv("DISPLAY"))::setenv("DISPLAY",":0",1);
     if(!std::getenv("WAYLAND_DISPLAY")){
       std::error_code ec;
       for(auto& e:fs::directory_iterator(runtime,ec)){
         std::string n=e.path().filename().string();
         if(n.rfind("wayland-",0)==0&&n.find(".lock")==std::string::npos){::setenv("WAYLAND_DISPLAY",n.c_str(),1);break;}
       }
     }
     if(!std::getenv("XAUTHORITY")){
       std::error_code ec;
       for(auto& e:fs::directory_iterator(runtime,ec)){
         std::string n=e.path().filename().string();
         if(n.rfind("xauth_",0)==0){::setenv("XAUTHORITY",e.path().string().c_str(),1);break;}
       }
     }
   }
   if(const char* home=std::getenv("HOME");home&&*home){
     std::string deps=std::string(home)+"/.local/opt/reims-deps/usr/lib";
     if(::access(deps.c_str(),F_OK)==0){
       const char* old=std::getenv("LD_LIBRARY_PATH");
       ::setenv("LD_LIBRARY_PATH",(deps+(old&&*old?":"+std::string(old):"")).c_str(),1);}}
   core::apply_vulkan_device_env();
   ::dup2(pipefd[1],STDOUT_FILENO);::dup2(pipefd[1],STDERR_FILENO);int dn=::open("/dev/null",O_RDONLY);if(dn>=0)::dup2(dn,STDIN_FILENO);::close(pipefd[0]);::close(pipefd[1]);
   std::vector<char*> a;for(auto&s:argv)a.push_back(const_cast<char*>(s.c_str()));a.push_back(nullptr);::execvp(a[0],a.data());::_exit(127);}
 ::close(pipefd[1]);char buf[4096];ssize_t n;out.clear();while((n=::read(pipefd[0],buf,sizeof(buf)))>0){out.append(buf,static_cast<size_t>(n));if(out.size()>262144)out.erase(0,out.size()-262144);}
 ::close(pipefd[0]);int st=0;::waitpid(pid,&st,0);return WIFEXITED(st)?WEXITSTATUS(st):1;
}
bool tcp_open(uint16_t port){
 int s=::socket(AF_INET,SOCK_STREAM,0);if(s<0)return false;timeval tv{2,0};setsockopt(s,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));setsockopt(s,SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof(tv));
 sockaddr_in a{};a.sin_family=AF_INET;a.sin_port=htons(port);a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
 bool ok=::connect(s,reinterpret_cast<sockaddr*>(&a),sizeof(a))==0;::close(s);return ok;
}
void sleep_s(int s){std::this_thread::sleep_for(std::chrono::seconds(s));}
std::string read_all(const fs::path& p){std::ifstream f(p,std::ios::binary);return std::string((std::istreambuf_iterator<char>(f)),std::istreambuf_iterator<char>());}
fs::path exe_dir(){char buf[4096]{};ssize_t n=::readlink("/proc/self/exe",buf,sizeof(buf)-1);if(n<=0)return fs::current_path();return fs::path(std::string(buf,static_cast<size_t>(n))).parent_path();}
std::string find_stage_script(const std::string& root){
 std::vector<fs::path> cand;
 if(const char* e=(std::getenv("LSM_FRESH_INSTALL_ASSET_DIR")?std::getenv("LSM_FRESH_INSTALL_ASSET_DIR"):std::getenv("WSM_FRESH_INSTALL_ASSET_DIR"));e&&*e)cand.push_back(fs::path(e)/"guest/lsm-stage-installer.sh");
 cand.push_back(exe_dir()/".."/"share"/"lsm"/"guest"/"lsm-stage-installer.sh");
 cand.push_back(fs::path(root)/"share"/"lsm"/"guest"/"lsm-stage-installer.sh");
 if(const char* h=std::getenv("HOME");h&&*h)cand.push_back(fs::path(h)/".local"/"share"/"lsm"/"guest"/"lsm-stage-installer.sh");
 cand.push_back(fs::path(root)/"src"/"lsm-guest"/"provision"/"lsm-stage-installer.sh");
 cand.push_back(exe_dir()/".."/".."/"src"/"lsm-guest"/"provision"/"lsm-stage-installer.sh");
 cand.push_back(fs::current_path()/"src"/"lsm-guest"/"provision"/"lsm-stage-installer.sh");
 for(auto&c:cand){std::error_code ec;auto n=fs::weakly_canonical(c,ec);if(fs::is_regular_file(n,ec))return n.string();}
 return {};
}
enum class Verdict{None,Green,Red};
Verdict read_verdict(const std::vector<uint8_t>& px){
 size_t green=0,red=0,total=px.size()/3;if(!total)return Verdict::None;
 for(size_t i=0;i+2<px.size();i+=9){int r=px[i],g=px[i+1],b=px[i+2];
  if(g>120&&g>r+40&&g>b+40)++green;else if(r>140&&r>g+50&&r>b+50)++red;}
 double gf=static_cast<double>(green)/(total/3.0),rf=static_cast<double>(red)/(total/3.0);
 if(gf>0.04&&gf>rf)return Verdict::Green;
 if(rf>0.04)return Verdict::Red;
 return Verdict::None;
}
const char* kColourFns="G(){ printf '\\033[48;2;0;200;0m'; printf '\\033[2J\\033[3J\\033[H'; }; R(){ printf '\\033[48;2;220;0;0m'; printf '\\033[2J\\033[3J\\033[H'; };";
}
const char* prov_state_name(ProvState s){
 switch(s){case ProvState::Idle:return "idle";case ProvState::Preparing:return "preparing";case ProvState::Downloading:return "downloading";
 case ProvState::CreatingRuntime:return "creating";case ProvState::BootingRecovery:return "booting";case ProvState::PreparingDisk:return "preparing-disk";
 case ProvState::CopyingInstaller:return "copying";case ProvState::Installing:return "installing";case ProvState::FirstBoot:return "first-boot";
 case ProvState::Finishing:return "finishing";case ProvState::Ready:return "ready";case ProvState::Failed:return "failed";}return "idle";
}
Provisioner::Provisioner(std::string root):root_(std::move(root)){
 vm_dir_=core::resolve_vm_dir(root_);
 reims_ctl_=find_reims_ctl(root_);
 qemu_img_=find_in_path("qemu-img");
 share_dir_=root_+"/fs";
 refresh_initial_snapshot();
}
Provisioner::~Provisioner(){if(worker_.joinable())worker_.join();}
void Provisioner::refresh_initial_snapshot(){
 if(running_.load())return;
 bool disk=fs::exists(fs::path(vm_dir_)/"disk.qcow2")&&fs::exists(fs::path(vm_dir_)/"opencore.qcow2");
 FreshInstallState st;
 std::lock_guard<std::mutex> lk(mu_);
 snap_.stage="preflight";snap_.stage_index=1;snap_.stage_percent=-1;
 snap_.started_epoch=0;snap_.stage_started_epoch=0;snap_.resumable=false;
 if(disk&&load_fresh_install_state(root_,st)&&st.origin=="fresh"&&st.phase!="ready"){
   snap_.state=ProvState::Failed;snap_.percent=90;snap_.title="macOS setup needs your settings again";
   snap_.detail="Re-enter the account settings in LSM Manager to resume; the password is not stored.";
   snap_.error=snap_.detail;snap_.resumable=true;
 }else if(disk){
   snap_.state=ProvState::Ready;snap_.percent=100;snap_.title="macOS is ready";
   snap_.detail.clear();snap_.error.clear();
   snap_.stage="done";snap_.stage_index=10;snap_.stage_percent=100;
 }else{
   snap_.state=ProvState::Idle;snap_.percent=0;snap_.title="macOS setup required";
   snap_.detail=reims_ctl_.empty()?"Linux reims-ctl runtime component is missing":"Enter your macOS account and locale settings to install";
   snap_.error.clear();
 }
}
void Provisioner::set_vm_name(std::string vm){
 if(running_.load()||vm.empty()||vm==vm_)return;
 vm_=std::move(vm);vm_dir_=fs::path(root_)/"runtime"/"reims-ctl"/"vms"/vm_;
 // The constructor only saw the default VM name; without recomputing
 // here, an existing configured VM (e.g. an imported "Tahoe") kept the
 // constructor's idle/"setup required" snapshot, so the first Manager
 // launch after a reinstall showed the setup wizard.
 refresh_initial_snapshot();
}
void Provisioner::set_root(std::string root){
 if(running_.load()||root.empty())return;
 root_=std::move(root);
 vm_dir_=fs::path(root_)/"runtime"/"reims-ctl"/"vms"/vm_;
 reims_ctl_=find_reims_ctl(root_);
 share_dir_=root_+"/fs";
 refresh_initial_snapshot();
}
void Provisioner::log(const std::string& line) const {
 std::error_code ec;fs::create_directories(fs::path(root_)/"logs",ec);
 std::ofstream f(fs::path(root_)/"logs"/"provisioner.log",std::ios::app);f<<line<<"\n";
}
namespace {
void stage_for(ProvState s,const std::string& title,std::string& stage,int& index){
 switch(s){
  case ProvState::Idle: case ProvState::Preparing: stage="preflight";index=1;break;
  case ProvState::Downloading: stage="download";index=2;break;
  case ProvState::CreatingRuntime: stage="vm-create";index=3;break;
  case ProvState::BootingRecovery: case ProvState::PreparingDisk:
  case ProvState::CopyingInstaller: stage="installer-prep";index=4;break;
  case ProvState::Installing: stage="macos-install";index=5;break;
  case ProvState::FirstBoot:
   if(title.find("account")!=std::string::npos){stage="offline-provisioning";index=6;}
   else if(title.find("Checking")!=std::string::npos){stage="desktop-check";index=8;}
   else {stage="first-boot";index=7;}
   break;
  case ProvState::Finishing: stage="guest-sync";index=9;break;
  case ProvState::Ready: stage="done";index=10;break;
  case ProvState::Failed: break;  // keep the stage that failed
 }
}
uint64_t allocated_bytes(const fs::path& p){
 struct stat st{};if(::stat(p.c_str(),&st)!=0)return 0;
 return static_cast<uint64_t>(st.st_blocks)*512;
}
}  // namespace
void Provisioner::set(ProvState s,double pct,const std::string& title,const std::string& detail){
 std::lock_guard<std::mutex> lk(mu_);
 std::string stage=snap_.stage;int index=snap_.stage_index;
 stage_for(s,title,stage,index);
 if(stage!=snap_.stage){snap_.stage=stage;snap_.stage_index=index;
   snap_.stage_started_epoch=static_cast<int64_t>(std::time(nullptr));}
 snap_.state=s;snap_.title=title;snap_.detail=detail;
 // No fabricated percentages: only Ready is a measured 100%.
 snap_.percent=(s==ProvState::Ready)?100:-1;
 snap_.stage_percent=(s==ProvState::Ready)?100:-1;
 (void)pct;
 if(s!=ProvState::Failed){snap_.error.clear();snap_.resumable=false;}
}
void Provisioner::fail(const std::string& why){
 {std::lock_guard<std::mutex> lk(mu_);snap_.state=ProvState::Failed;snap_.error=why;snap_.title="macOS setup failed";snap_.detail=why;
  snap_.percent=-1;snap_.stage_percent=-1;snap_.resumable=true;}
 log("FAIL: "+why);
}
ProvSnapshot Provisioner::snapshot() const {std::lock_guard<std::mutex> lk(mu_);return snap_;}
std::string Provisioner::to_json() const {
 auto s=snapshot();FreshInstallState st;bool have=load_fresh_install_state(root_,st);
 // Measured download bytes: allocated size of the in-progress installer.
 uint64_t bytes=0;
 {
   std::error_code ec;fs::path dir=fs::path(root_)/"runtime"/"reims-ctl"/"installers";
   for(auto& e:fs::directory_iterator(dir,ec)){
     std::string name=e.path().filename().string();
     if(name.size()>5&&name.compare(name.size()-5,5,".part")==0)
       bytes=std::max(bytes,allocated_bytes(e.path()));
   }
   if(bytes==0&&s.stage_index>=4)bytes=allocated_bytes(fs::path(vm_dir_)/"disk.qcow2");
 }
 if(s.state==ProvState::Ready){s.stage="done";s.stage_index=10;s.stage_percent=100;s.percent=100;}
 int64_t now=static_cast<int64_t>(std::time(nullptr));
 int64_t elapsed=s.started_epoch?std::max<int64_t>(0,now-s.started_epoch):0;
 int64_t stage_elapsed=s.stage_started_epoch?std::max<int64_t>(0,now-s.stage_started_epoch):0;
 bool vm_exists=fs::exists(fs::path(vm_dir_)/"disk.qcow2");
 std::ostringstream o;
 o<<"{\"state\":\""<<prov_state_name(s.state)<<"\",\"percent\":"<<s.percent
  <<",\"stage\":\""<<s.stage<<"\",\"stage_index\":"<<s.stage_index
  <<",\"stage_count\":"<<s.stage_count<<",\"stage_percent\":"<<s.stage_percent
  <<",\"indeterminate\":"<<(s.stage_percent<0?"true":"false")
  <<",\"bytes_done\":"<<bytes
  <<",\"elapsed_sec\":"<<elapsed<<",\"stage_elapsed_sec\":"<<stage_elapsed
  <<",\"started_epoch\":"<<s.started_epoch
  <<",\"resumable\":"<<(s.resumable?"true":"false")
  <<",\"title\":\""<<esc(s.title)
  <<"\",\"detail\":\""<<esc(s.detail)<<"\",\"error\":\""<<esc(s.error)
  <<"\",\"busy\":"<<(busy()?"true":"false")<<",\"running\":"<<(busy()?"true":"false")
  <<",\"vm_exists\":"<<(vm_exists?"true":"false")
  <<",\"platform\":\"linux\",\"reims_ctl\":\""<<esc(reims_ctl_)<<"\",\"vm_dir\":\""<<esc(vm_dir_)
  <<"\",\"origin\":\""<<(have?esc(st.origin):"")<<"\",\"phase\":\""<<(have?esc(st.phase):"")
  <<"\",\"mode\":\"fresh\",\"csr_pending_restore\":"
  <<([this]{TemporaryCsrState c;return load_temporary_csr_state(root_,c)&&c.temporary;}()?"true":"false")<<"}";
 return o.str();
}
uint64_t Provisioner::runtime_free_bytes() const {
 std::error_code ec;fs::create_directories(root_,ec);struct statvfs sv{};if(::statvfs(root_.c_str(),&sv)!=0)return 0;
 return static_cast<uint64_t>(sv.f_bavail)*sv.f_frsize;
}
uint64_t Provisioner::disk_bytes() const {std::error_code ec;auto s=fs::file_size(fs::path(vm_dir_)/"disk.qcow2",ec);return ec?0:s;}
ProvPlan Provisioner::plan() const {
 ProvPlan p;p.whpx_ready=core::probe_kvm().accessible;p.free_bytes=runtime_free_bytes();p.drive=root_;p.drive_kind="unknown";p.minutes=60;
 fs::path inst=fs::path(root_)/"runtime"/"reims-ctl"/"installers";std::error_code ec;
 if(fs::is_directory(inst,ec))for(auto&e:fs::directory_iterator(inst,ec)){
   std::string n=e.path().filename().string();
   if(n.find("-offline-installer.img")!=std::string::npos&&n.find(".part")==std::string::npos&&e.is_regular_file(ec)&&e.file_size(ec)>1000000000){
     p.reuse_installer=true;p.installer_path=e.path().string();break;
   }
 }
 p.download_bytes=p.reuse_installer?0:19700000000ull;
 p.disk_needed_bytes=140ull*1024*1024*1024;
 return p;
}

bool Provisioner::ensure_runtime(std::string& err) const {
 std::string preferred;
 {
   std::ifstream f(fs::path(vm_dir_)/"lsm-vm.json");
   std::string text((std::istreambuf_iterator<char>(f)),std::istreambuf_iterator<char>());
   const std::string key="\"source_root\":\"";
   auto i=text.find(key);
   if(i!=std::string::npos){
     i+=key.size();auto j=text.find('"',i);
     if(j!=std::string::npos)preferred=text.substr(i,j-i);
   }
 }
 {
   std::lock_guard<std::mutex> lk(mu_);
   snap_.runtime_repairing=true;
   snap_.runtime_repair_error.clear();
   snap_.runtime_repair_detail="Repairing missing LSM runtime components…";
 }
 RuntimeAssetsStatus status;
 bool ok=ensure_reims_runtime_assets(root_,preferred,
   [this](const std::string& line){
     std::lock_guard<std::mutex> lk(mu_);
     snap_.runtime_repair_detail=line;
   },status,err);
 {
   std::lock_guard<std::mutex> lk(mu_);
   snap_.runtime_repairing=false;
   snap_.runtime_repair_detail=status.detail;
   snap_.runtime_repair_error=ok?"":err;
 }
 if(ok)const_cast<Provisioner*>(this)->reims_ctl_=find_reims_ctl(root_);
 log(std::string("runtime repair ")+(ok?"ok: ":"failed: ")+(ok?status.detail:err));
 return ok;
}
int Provisioner::reims_argv(const std::vector<std::string>& args,std::string* out) const {
 // Normal-start auto-boot guard: a picker left at the offline-repair
 // temporary value (ShowPicker=true, Timeout=0) waits forever, so a
 // plain start would sit at the OpenCore picker instead of booting
 // macOS (Tahoe, 2026-12-08). Restore it before starting. Skipped
 // while setup/repair is running: those flows show the picker on
 // purpose for the Recovery entry and restore it themselves.
 if(!running_.load()&&!args.empty()&&args[0]=="start"){
   std::string vm;
   for(auto&a:args)if(!a.empty()&&a[0]!='-')vm=a;
   if(!vm.empty()&&vm!="start"){
     std::string detail,perr;
     if(opencore_ensure_autoboot(root_,vm,detail,perr)){
       if(!detail.empty())log(detail);
     }else{
       log("OpenCore picker auto-boot check failed for "+vm+": "+perr+
           " (starting anyway; the picker may need a manual Return)");
     }
   }
 }
 // Runtime assets may be linked in after lsmd started (storage switch or
 // VM import from another LSM root); rediscover instead of failing with
 // an empty reason until the daemon is restarted.
 {
   std::string repair_error;
   if(!ensure_runtime(repair_error)){
     if(out)*out=repair_error;
     return 127;
   }
 }
 if(reims_ctl_.empty()){
   std::string why="LSM runtime component is missing in "+root_+
     " (expected cache/cargo/bin/reims-ctl plus runtime/reims-ctl/qemu and prebuilt). "+
     "Re-run the LSM installer, or import the VM from its LSM root so the runtime assets are carried over, then try again.";
   if(out)*out=why;
   log("LSM runtime unavailable: "+why);
   return 127;
 }
 std::vector<std::string> argv={reims_ctl_};argv.insert(argv.end(),args.begin(),args.end());
 std::string captured;int rc=run_capture(argv,captured,root_);
 if(rc!=0&&captured.empty())
   captured="reims-ctl exited with code "+std::to_string(rc)+" and produced no output (binary: "+reims_ctl_+", LSM root: "+root_+"). Check that the reims/QEMU runtime assets are installed in this LSM root, then try again.";
 if(out)*out=captured;
 std::string joined;for(auto&a:args)joined+=a+" ";
 log("lsm-runtime "+joined+"-> "+std::to_string(rc)+"\n"+captured);return rc;
}
int Provisioner::reims(const std::string& args,std::string* out) const {
 std::vector<std::string> argv;std::istringstream is(args);std::string tok;while(is>>tok)argv.push_back(tok);
 return reims_argv(argv,out);
}
bool Provisioner::vm_running() const {
 std::string resp;return core::QmpUnixClient(qmp_socket_for(vm_dir_)).execute("{\"execute\":\"query-status\"}",resp,1500);
}
bool Provisioner::screen_dump(std::vector<uint8_t>& rgb,int& w,int& h) const {
 std::string ppm=root_+"/cache/tmp/prov_screen.ppm",err;
 std::error_code ec;fs::create_directories(fs::path(ppm).parent_path(),ec);
 if(!core::QmpUnixClient(qmp_socket_for(vm_dir_)).capture_screendump_ppm(ppm,err))return false;
 std::ifstream f(ppm,std::ios::binary);std::string magic;int maxv=0;
 f>>magic>>w>>h>>maxv;f.get();
 if(magic!="P6"||w<=0||h<=0||maxv!=255)return false;
 rgb.resize(static_cast<size_t>(w)*h*3);
 f.read(reinterpret_cast<char*>(rgb.data()),static_cast<std::streamsize>(rgb.size()));
 return static_cast<size_t>(f.gcount())==rgb.size();
}
bool picker_selection_centroid_from_pixels(const std::vector<uint8_t>& px,
                                           int w,int h,double& cx){
 if(w<100||h<100||px.size()<static_cast<size_t>(w)*h*3)return false;
 size_t lit=0,n=0,gray=0;double sx=0;
 for(int y=0;y<h;y+=8)for(int x=0;x<w;x+=8,++n){
   const uint8_t* p=&px[(static_cast<size_t>(y)*w+x)*3];
   if(p[0]+p[1]+p[2]>60)++lit;
   if(x>=w/4&&x<3*w/4&&y>=h/3&&y<2*h/3&&
      p[0]>=80&&p[0]<=180&&std::abs(p[0]-p[1])<18&&
      std::abs(p[1]-p[2])<18){++gray;sx+=x;}
 }
 if(!n||lit*20>=n||gray<300)return false;
 cx=sx/static_cast<double>(gray)/w;
 return true;
}
bool Provisioner::picker_selection_centroid(double& cx) const {
 std::vector<uint8_t> px;int w=0,h=0;
 return screen_dump(px,w,h)&&picker_selection_centroid_from_pixels(px,w,h,cx);
}
// Picker/language key with diagnostics: log the QMP response and
// the socket actually used on failure (Tahoe 2026-12-08: send-key
// FAILED on every code-path attempt while the identical manual
// QMP JSON succeeded, and the log held no response to explain
// it). On send-key failure, fall back to input-send-event
// down/up held 200 ms with all modifiers released before and
// after, and log that result too.
bool Provisioner::send_picker_key(const char* label,const char* qcode) const {
 core::QmpUnixClient q(qmp_socket_for(vm_dir_));
 std::string resp;
 bool sent=q.send_key_qcode(qcode,resp);
 log(std::string(label)+" send-key "+(sent?"ok":"FAILED")+
     " socket="+q.socket_path()+" resp="+(resp.empty()?"(empty)":resp));
 if(sent)return true;
 auto release_modifiers=[&](const char* when){
   std::string r;
   bool ok=q.execute(core::build_input_key_event_cmd(
     {{"shift",false},{"shift_r",false},{"ctrl",false},{"ctrl_r",false},
      {"alt",false},{"alt_r",false},{"meta_l",false},{"meta_r",false}}),r,1000);
   log(std::string(label)+" fallback modifier release ("+when+") "+
       (ok?"ok":"FAILED")+" resp="+(r.empty()?"(empty)":r));
   return ok;
 };
 release_modifiers("before");
 std::string down_resp,up_resp;
 bool down=q.execute(core::build_input_key_event_cmd({{qcode,true}}),
                     down_resp,1000);
 std::this_thread::sleep_for(std::chrono::milliseconds(200));
 bool up=q.execute(core::build_input_key_event_cmd({{qcode,false}}),
                   up_resp,1000);
 if(!up){std::string r;q.execute(
   core::build_input_key_event_cmd({{qcode,false}}),r,1000);}
 release_modifiers("after");
 log(std::string(label)+" fallback input-send-event down="+
     (down?"ok":"FAILED")+" resp="+(down_resp.empty()?"(empty)":down_resp)+
     " up="+(up?"ok":"FAILED")+" resp="+(up_resp.empty()?"(empty)":up_resp)+
     " socket="+q.socket_path());
 return down&&up;
}
bool Provisioner::terminal_visible() const {
 std::vector<uint8_t> px;int w=0,h=0;if(!screen_dump(px,w,h))return false;
 size_t hit=0,n=0;
 for(int y=0;y<h;y+=6)for(int x=0;x<w;x+=6,++n){
   const uint8_t* p=&px[(static_cast<size_t>(y)*w+x)*3];
   if(std::abs(p[0]-38)<=9&&std::abs(p[1]-44)<=9&&std::abs(p[2]-56)<=9&&p[2]>=p[0]+10)++hit;
 }
 return n&&hit*20>n;
}
bool Provisioner::guest_shell(const std::string& cmd,const std::string& failure_log){
 core::QmpUnixClient q(qmp_socket_for(vm_dir_));
 std::string failure=failure_log.empty()?"R":"{ R; tail -n 20 '"+failure_log+"'; }";
 std::string line=std::string(kColourFns)+" printf '\\033[0m'; printf '\\033[2J\\033[3J\\033[H';\n( "+cmd+"\n) && G || "+failure;
 log("guest$ "+cmd);
 if(!q.type_ascii_text("\nprintf '\\033[0m\\033[2J\\033[3J\\033[H'\n"))return false;
 for(int i=0;i<60;++i){std::vector<uint8_t> px;int w=0,h=0;
   if(screen_dump(px,w,h)&&read_verdict(px)==Verdict::None)break;sleep_s(1);}
 return q.type_ascii_text(line+"\n");
}
namespace {
Verdict wait_verdict(const std::function<bool(std::vector<uint8_t>&,int&,int&)>& dump,int timeout_s){
 for(int t=0;t<timeout_s;t+=3){
   std::vector<uint8_t> px;int w=0,h=0;
   if(dump(px,w,h)){auto v=read_verdict(px);if(v!=Verdict::None)return v;}
   sleep_s(3);
 }
 return Verdict::None;
}
}
bool Provisioner::open_recovery_terminal(){
 core::QmpUnixClient q(qmp_socket_for(vm_dir_));
 for(int attempt=0;attempt<4;++attempt){
   q.send_key_qcode("esc");std::this_thread::sleep_for(std::chrono::milliseconds(800));
   q.send_key_combo({"shift","meta_l","t"},100);sleep_s(6);
   if(!terminal_visible()){
     q.send_mouse_click(static_cast<int>(122.0/872*32767),static_cast<int>(7.0/492*32767));
     std::this_thread::sleep_for(std::chrono::milliseconds(1200));
     q.send_mouse_click(static_cast<int>(125.0/872*32767),static_cast<int>(48.0/492*32767));
     sleep_s(5);
   }
   if(terminal_visible()){
     q.send_key_combo({"ctrl","c"},100);sleep_s(3);
     if(guest_shell("true")&&wait_verdict([this](std::vector<uint8_t>&px,int&w,int&h){return screen_dump(px,w,h);},30)==Verdict::Green)return true;
   }
   log("Recovery Terminal not confirmed, retrying");
   q.send_key_qcode("esc");sleep_s(5);
 }
 return false;
}
bool Provisioner::boot_into_recovery(){
 core::QmpUnixClient q(qmp_socket_for(vm_dir_));
 for(int attempt=0;attempt<4;++attempt){
   reims("stop "+vm_+" --force");
   for(int i=0;i<30&&vm_running();++i)sleep_s(1);
   sleep_s(3);
   if(reims("start --headless "+vm_)!=0)continue;
   for(int i=0;i<50;++i){std::string r;if(q.execute("{\"execute\":\"query-status\"}",r,500))break;
     std::this_thread::sleep_for(std::chrono::milliseconds(200));}
   // Two entry routes, interleaved:
   //  1. Hold Cmd+R in long stretches for OpenCore's action hotkey.
   //     Short taps can fall between PollAppleHotKeys samples.
   //  2. When the caller temporarily shows the picker with Timeout=0,
   //     detect the picker screen and select the Recovery entry
   //     directly (Right, then Return). Measured on Tahoe 2026-12-07:
   //     Cmd+R alone repeatedly sailed past Recovery into the normal
   //     desktop, while the picker showed macOS / Recovery / Reset
   //     NVRAM and Right+Return reached the Recovery Language picker.
   // Picker detection uses the measured screen shape: almost entirely
   // black (lit fraction < 5%) with a large neutral-gray selection
   // rectangle in the centre band. The selection centroid moves right
   // by ~0.04 of the width when Right lands, which is verified before
   // Return is sent; if the centroid already sits right of centre the
   // Recovery entry is taken as already selected and Right is skipped
   // (avoiding stepping onto a tool entry such as Reset NVRAM).
   auto picker_centroid=[this](double& cx)->bool{
     return picker_selection_centroid(cx);
   };
   log("boot_into_recovery attempt "+std::to_string(attempt+1)+
       ": Cmd+R hold + OpenCore picker Recovery selection");
   bool picker_selected=false,picker_seen=false;
   auto release_cmd_r=[&]{
     std::string r;
     q.execute(core::build_input_key_event_cmd(
       {{"r",false},{"meta_l",false},{"meta_r",false}}),r,1000);
     std::this_thread::sleep_for(std::chrono::milliseconds(500));
   };
   // Picker/language keys go through send_picker_key (logged QMP
   // response/socket, input-send-event fallback on failure).
   auto send_picker_key=[this](const char* label,const char* qcode)->bool{
     return Provisioner::send_picker_key(label,qcode);
   };
   auto t0=std::chrono::steady_clock::now();
   while(std::chrono::steady_clock::now()-t0<std::chrono::seconds(90)){
     double cx=0;
     if(picker_centroid(cx)){
       picker_seen=true;
       log("OpenCore picker detected (selection centroid x="+
           std::to_string(cx)+"); selecting Recovery entry");
       // The Cmd+R holds above go through input-send-event; if a
       // modifier release is missed by the firmware keyboard, the
       // picker sees Cmd+Right / Cmd+Return and ignores both
       // (measured Tahoe 2026-12-07: manual send-key Right moved the
       // selection, the interleaved code path never did). Release
       // explicitly, and stop Cmd+R once the picker is up.
       release_cmd_r();
       // On 1920x1080 with 2-3 OpenCanopy entries, the first entry
       // (Macintosh HD) has selection centroid ~0.43..0.471 (left of
       // centre 0.50); Recovery sits at >=0.50. Step right whenever the
       // selection is left of centre (<0.49).
       if(cx<0.49){
         for(int tries=0;tries<5&&!picker_selected;++tries){
           // send-key first (input-send-event alone never moved
           // the picker selection, Tahoe 2026-12-07); the helper
           // logs the QMP response/socket and tries the
           // input-send-event fallback only if send-key fails.
           send_picker_key("picker Right","right");
           sleep_s(2);
           double cx2=0;
           if(picker_centroid(cx2)&&cx2>cx+0.015){
             log("picker selection moved right (centroid x="+
                 std::to_string(cx2)+")");
             picker_selected=true;
           }else{
             log("picker selection did not move yet; retrying Right");
           }
         }
       }else{
         picker_selected=true;
       }
       if(picker_selected){
         release_cmd_r();
         send_picker_key("picker Return","ret");
         sleep_s(5);
         break;
       }
     }
     if(picker_seen){sleep_s(2);continue;}
     std::string r;
     q.execute(core::build_input_key_event_cmd({{"meta_l",true},{"r",true}}),r,1000);
     std::this_thread::sleep_for(std::chrono::milliseconds(2000));
     q.execute(core::build_input_key_event_cmd({{"r",false},{"meta_l",false}}),r,1000);
     std::this_thread::sleep_for(std::chrono::milliseconds(250));
   }
   // Wait for a settled, lit UI before typing anything. If the
   // picker is still up (selection never landed, Timeout=0), fail
   // this attempt fast instead of waiting out the full settle window
   // on a screen that will never change.
   uint64_t prev=0;int settled=0;bool picker_stuck=false;
   for(int t=0;t<300;t+=5){
     sleep_s(5);
     double pcx=0;
     if(picker_centroid(pcx)){picker_stuck=true;break;}
     std::vector<uint8_t> px;int w=0,h=0;
     if(!screen_dump(px,w,h)){settled=0;prev=0;continue;}
     uint64_t sig=1469598103934665603ull;size_t lit=0,n=0;
     for(int y=0;y<h;y+=8)for(int x=0;x<w;x+=8,++n){
       const uint8_t* p=&px[(static_cast<size_t>(y)*w+x)*3];
       sig=(sig^(p[0]>>3)^((p[1]>>3)<<5)^((p[2]>>3)<<10))*1099511628211ull;
       if(p[0]+p[1]+p[2]>60)++lit;
     }
     if(!n||lit*20<=n){settled=0;prev=0;continue;}
     settled=(sig==prev)?settled+1:0;prev=sig;
     if(settled>=3)break;
     if(t>=295)sig=0;
   }
   if(picker_stuck){
     log("OpenCore picker still shown; Recovery entry was not "
         "selected, retrying boot attempt");
     continue;
   }
   // Imported systems can stop at the Recovery Language picker (no menu
   // bar, so Utilities > Terminal is unreachable). English is preselected;
   // Return confirms it. Detect that screen (dark corners, blue selection
   // row in the centre) so Return is never sent to the main Recovery UI.
   for(int i=0;i<6;++i){
     std::vector<uint8_t> px;int w=0,h=0;
     if(!screen_dump(px,w,h)||w<100||h<100)break;
     auto at=[&](int x,int y){return &px[(static_cast<size_t>(y)*w+x)*3];};
     const uint8_t* c1=at(10,10);const uint8_t* c2=at(w-10,h-10);
     size_t blue=0,n=0;
     for(int y=h*2/5;y<h*3/5;y+=4)for(int x=w*2/5;x<w*3/5;x+=4,++n){
       const uint8_t* q=at(x,y);
       if(q[2]>140&&q[0]<90&&q[1]<140)++blue;
     }
     bool language=c1[0]+c1[1]+c1[2]<90&&c2[0]+c2[1]+c2[2]<90&&n&&blue*20>n;
     if(!language)break;
     log("Recovery Language picker detected; confirming preselected language");
     send_picker_key("Recovery Language Return","ret");sleep_s(10);
   }
   {
     std::vector<uint8_t> px;int w=0,h=0;
     if(screen_dump(px,w,h))
       log("Recovery boot attempt "+std::to_string(attempt+1)+
           " settled screen "+std::to_string(w)+"x"+std::to_string(h));
     else
       log("Recovery boot attempt "+std::to_string(attempt+1)+
           ": no screen dump (QMP screendump failed)");
   }
   if(open_recovery_terminal())return true;
   log("Recovery boot attempt failed");
 }
 return false;
}
bool Provisioner::begin(bool license_accepted,std::string& err){
 if(!license_accepted){err="Apple's license must be accepted before macOS can be installed.";return false;}
 FreshInstallState st;
 if(load_fresh_install_state(root_,st)&&st.origin=="fresh"&&st.phase!="ready"){
   err="Re-enter your macOS account and locale settings to resume setup; the password is not stored.";
   return false;
 }
 if(fs::exists(fs::path(vm_dir_)/"disk.qcow2")){
   err="A macOS disk already exists. Fresh-install settings apply only to a new install; imported disks use the manual guest-session steps.";
   return false;
 }
 err="Enter your macOS account name, display name, password, language, region, keyboard and time zone before installing.";
 return false;
}
bool Provisioner::begin(bool license_accepted,FreshInstallSettings settings,std::string& err){
 return begin(license_accepted,std::move(settings),CsrOptions{},err);
}
bool Provisioner::begin(bool license_accepted,FreshInstallSettings settings,CsrOptions csr,std::string& err){
 if(!license_accepted){settings.wipe_password();err="Apple's license must be accepted before macOS can be installed.";return false;}
 if(!validate_fresh_install_settings(settings,err)){settings.wipe_password();return false;}
 FreshInstallState st;bool have=load_fresh_install_state(root_,st);
 bool disk=fs::exists(fs::path(vm_dir_)/"disk.qcow2")&&fs::exists(fs::path(vm_dir_)/"opencore.qcow2");
 if(disk&&(!have||st.origin!="fresh")){
   settings.wipe_password();
   err="A macOS disk already exists and is not a LSM fresh install. It was not modified; imported disks use the manual guest-session steps.";
   return false;
 }
 if(disk&&have&&st.phase=="ready"){
   settings.wipe_password();set(ProvState::Ready,100,"macOS is ready");return true;
 }
 if(running_.exchange(true)){settings.wipe_password();err="macOS setup is already running";return false;}
 if(worker_.joinable())worker_.join();
 fresh_settings_=std::move(settings);csr_options_=std::move(csr);has_fresh_settings_=true;
 {std::lock_guard<std::mutex> lk(mu_);
  snap_.started_epoch=static_cast<int64_t>(std::time(nullptr));
  snap_.stage_started_epoch=snap_.started_epoch;snap_.resumable=false;}
 set(ProvState::Preparing,-1,"Checking this PC","KVM, storage and runtime components");
 worker_=std::thread([this]{run();running_=false;});
 return true;
}
namespace {
int ssh_run(const std::string& root,const std::string& user,int port,
            const std::string& remote,std::string& out){
 return run_capture({"ssh","-i",fresh_install_ssh_key_path(root),"-o","IdentitiesOnly=yes",
   "-o","BatchMode=yes","-o","StrictHostKeyChecking=no","-o","UserKnownHostsFile=/dev/null",
   "-o","LogLevel=ERROR","-o","ConnectTimeout=8","-p",std::to_string(port),
   user+"@127.0.0.1",remote},out);
}
bool hostfwd_add(const std::string& vm_dir,int ssh_port){
 // reims-ctl forwards SSH when configured; the guest-agent forward has no
 // reims option, so add both loopback forwards through QMP (duplicates
 // are harmless errors). Without this the agent never connects after a
 // plain vm/start.
 core::QmpUnixClient q(qmp_socket_for(vm_dir));std::string resp;
 auto add=[&](int host_port,int guest_port){
   return q.execute("{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"hostfwd_add net0 tcp:127.0.0.1:"
     +std::to_string(host_port)+"-:"+std::to_string(guest_port)+"\"}}",resp,1500);
 };
 bool ssh_ok=add(ssh_port,22);
 bool agent_ok=add(core::resolve_agent_port(),4445);
 return ssh_ok&&agent_ok;
}
bool ssh_desktop_ready(const std::string& root,const std::string& user,int port){
 std::string out;
 std::string remote="sudo -n true && [ \"$(stat -f %Su /dev/console)\" = "+user+
   " ] && pgrep -x Finder >/dev/null && ! pgrep -x 'Setup Assistant' >/dev/null";
 int rc=run_capture({"ssh","-i",fresh_install_ssh_key_path(root),"-o","IdentitiesOnly=yes",
   "-o","BatchMode=yes","-o","StrictHostKeyChecking=no","-o","UserKnownHostsFile=/dev/null",
   "-o","LogLevel=ERROR","-o","ConnectTimeout=8","-p",std::to_string(port),
   user+"@127.0.0.1",remote},out);
 return rc==0;
}
}
void Provisioner::run(){
 std::string grant_status;
 auto restore_csr=[&](const char* why)->bool{
   TemporaryCsrState st;
   if(!load_temporary_csr_state(root_,st)||!st.temporary)return true;
   if(vm_running()){reims("stop "+vm_+" --force");for(int i=0;i<30&&vm_running();++i)sleep_s(1);}
   std::string e;bool restored=false;
   bool ok=restore_temporary_csr(root_,e,restored);
   log(std::string("temporary csr restore (")+why+"): "+(ok?(restored?"restored":"kept by explicit choice"):"FAILED "+e));
   return ok;
 };
 auto finish_fail=[&](const std::string& why,const std::string& phase){
   restore_csr("setup failed");
   erase_fresh_install_payload(root_);
   if(has_fresh_settings_)fresh_settings_.wipe_password();
   FreshInstallState st;st.origin="fresh";st.phase=phase;
   if(has_fresh_settings_)st.settings=fresh_settings_;
   st.settings.password.clear();st.last_error=why;st.screen_recording=grant_status;
   std::string e;save_fresh_install_state(root_,st,e);
   fail(why);
 };
 if(!has_fresh_settings_){fail("Fresh-install settings are missing.");return;}
 FreshInstallState prior;bool have_prior=load_fresh_install_state(root_,prior);
 std::string resume_phase=have_prior?prior.phase:"";
 {
   FreshInstallState st;st.origin="fresh";
   st.phase=resume_phase.empty()?"prepared":resume_phase;
   st.settings=fresh_settings_;st.settings.password.clear();
   std::string e;if(!save_fresh_install_state(root_,st,e)){finish_fail(e,"failed");return;}
 }
 if(reims_ctl_.empty()){
   finish_fail("Linux Subsystem for macOS runtime components are missing. Run packaging/linux/install-lsm-runtime.sh, then retry.","needs-password");
   return;
 }
 auto host=core::probe_host_system(root_);
 if(!host.kvm.accessible){finish_fail("KVM is not accessible (/dev/kvm): "+host.kvm.error_detail,"needs-password");return;}
 bool disk_exists=fs::exists(fs::path(vm_dir_)/"disk.qcow2")&&fs::exists(fs::path(vm_dir_)/"opencore.qcow2");
 std::string out;
 if(!disk_exists){
   set(ProvState::Downloading,5,"Downloading macOS from Apple","Offline installer; your account and locale settings are already saved");
   uint32_t cpus=6,ram=8192;core::compute_recommended_guest_resources(cpus,ram);
   std::string prev_lang=fresh_settings_.language+":0";
   int rc=reims_argv({"create",vm_,"--macos","tahoe","--offline",
     "--prev-lang",prev_lang,"--memory",std::to_string(ram/1024)+"G",
     "--cpus",std::to_string(cpus),"--ssh-port",std::to_string(ssh_port_),
     "--network","false","--audio","false"},&out);
   if(rc!=0){finish_fail("LSM runtime create failed (code "+std::to_string(rc)+"). See logs/provisioner.log.","needs-password");return;}
   std::string meta_err;vm_write_metadata(vm_dir_,"fresh-install",meta_err);
 }
 // OpenCore csr/boot-args options chosen in the Manager. Applied only to
 // this fresh VM's OpenCore (never an existing VM), before the installer
 // boots. Temporary choices are restored after setup (or on failure);
 // keeping a relaxed value requires the explicit csr_temporary=false.
 {
   std::string oc=(fs::path(vm_dir_)/"opencore.qcow2").string();
   if(fs::exists(oc)){
     if(vm_running()){reims("stop "+vm_+" --force");for(int i=0;i<30&&vm_running();++i)sleep_s(1);}
     TemporaryCsrState cst;std::string cerr;
     if(!apply_temporary_csr(root_,vm_,oc,csr_options_,cst,cerr)){
       finish_fail("Could not apply the selected OpenCore csr options: "+cerr,"needs-password");return;
     }
     log("csr options applied: profile="+csr_options_.profile+
         (csr_options_.temporary?" (temporary; restored after setup)":" (kept by explicit choice)"));
   }
 }
 bool need_install=resume_phase.empty()||resume_phase=="prepared"||resume_phase=="installing"||resume_phase=="failed"||resume_phase=="needs-password";
 if(need_install){
   // If a previous run already reached Setup Assistant, skip reinstalling.
   bool setup_screen=false;
   if(disk_exists&&vm_running()){
     std::vector<uint8_t> px;int w=0,h=0;
     if(screen_dump(px,w,h)&&recognize_setup_assistant(px.data(),w,h).step!=SetupAssistantStep::Unknown)
       setup_screen=true;
   }
   if(!setup_screen){
     set(ProvState::BootingRecovery,42,"Starting the macOS installer");
     if(!vm_running()&&reims("start --headless "+vm_)!=0){finish_fail("The macOS installer didn't start.","needs-password");return;}
     // Wait for Recovery UI, then Terminal.
     bool terminal=false;
     for(int t=0;t<600&&!terminal;t+=5){
       std::vector<uint8_t> px;int w=0,h=0;
       if(screen_dump(px,w,h)){
         if(recognize_setup_assistant(px.data(),w,h).step!=SetupAssistantStep::Unknown){setup_screen=true;break;}
         size_t lit=0,n=0;
         for(size_t i=0;i+2<px.size();i+=3*97){++n;if(px[i]+px[i+1]+px[i+2]>60)++lit;}
         if(n&&lit*20>n){sleep_s(15);terminal=open_recovery_terminal();break;}
       }
       sleep_s(5);
     }
     if(!setup_screen&&!terminal){finish_fail("LSM couldn't take control of the macOS installer.","needs-password");return;}
     if(terminal){
       const std::string pick_target=
         "V=; for c in '/Volumes/Macintosh HD' /Volumes/MacintoshHD; do "
         "I=$(diskutil info -plist \"$c\" 2>/dev/null) || continue; "
         "M=$(printf '%s' \"$I\" | plutil -extract MountPoint raw -o - - 2>/dev/null); "
         "W=$(printf '%s' \"$I\" | plutil -extract WritableVolume raw -o - - 2>/dev/null); "
         "[ \"$M\" = \"$c\" ] && [ \"$W\" = true ] && V=$c; done; [ -n \"$V\" ]";
       set(ProvState::PreparingDisk,46,"Preparing the disk");
       if(!guest_shell("if ( "+pick_target+" ); then true; "
           "elif [ -e '/Volumes/Macintosh HD' ] || [ -e /Volumes/MacintoshHD ]; then false; else "
           "T=; for d in $(diskutil list internal physical | grep '^/dev/disk' | cut -d' ' -f1); do "
           "diskutil list $d | grep -qE 'OPENCORE|Installer|RECOVERY' || T=$d; done; "
           "[ -n \"$T\" ] && diskutil eraseDisk APFS 'Macintosh HD' GPT $T; fi")||
          wait_verdict([this](std::vector<uint8_t>&px,int&w,int&h){return screen_dump(px,w,h);},180)!=Verdict::Green){
         finish_fail("The disk for macOS couldn't be prepared.","needs-password");return;
       }
       std::string stage_path=find_stage_script(root_);
       std::string stage=read_all(stage_path);
       stage.erase(std::remove(stage.begin(),stage.end(),'\r'),stage.end());
       if(stage.empty()){finish_fail("The installer preparation script is missing. Reinstall LSM.","needs-password");return;}
       set(ProvState::CopyingInstaller,50,"Copying the installer","This takes a few minutes");
       if(!guest_shell("(\n"+pick_target+" &&\n"+recovery_script_transfer(stage,"/tmp/lsm-stage-installer.sh")+
             " &&\nsh /tmp/lsm-stage-installer.sh \"$V\"\n) > /tmp/lsm-copy.log 2>&1","/tmp/lsm-copy.log")||
          wait_verdict([this](std::vector<uint8_t>&px,int&w,int&h){return screen_dump(px,w,h);},7200)!=Verdict::Green){
         finish_fail("The macOS installer couldn't be copied to the disk.","needs-password");return;
       }
       {
         FreshInstallState st;st.origin="fresh";st.phase="installing";
         st.settings=fresh_settings_;st.settings.password.clear();
         std::string e;save_fresh_install_state(root_,st,e);
       }
       set(ProvState::Installing,58,"Installing macOS","Account, locale, auto-login and guest integration follow automatically");
       if(!guest_shell(pick_target+" && A=$(cat /tmp/lsm-installer-app 2>/dev/null); "
             "[ -x \"$A/Contents/Resources/startosinstall\" ] || A=$(ls -d \"$V\"/Applications/Install\\ macOS*.app | head -1); "
             "[ -n \"$A\" ] && { \"$A/Contents/Resources/startosinstall\" --agreetolicense --volume \"$V\" || "
             "{ case \"$A\" in \"$V\"/*) false;; esac && LSM_STAGE_COPY=1 sh /tmp/lsm-stage-installer.sh \"$V\" && "
             "A=$(cat /tmp/lsm-installer-app) && \"$A/Contents/Resources/startosinstall\" --agreetolicense --volume \"$V\"; }; } > /tmp/lsm-install.log 2>&1",
             "/tmp/lsm-install.log")){
         finish_fail("LSM couldn't start the macOS installation command.","needs-password");return;
       }
     }
   }
   // Wait for first-boot Setup Assistant (any recognised screen/card).
   set(ProvState::Installing,70,"Installing macOS","Waiting for first start");
   bool reached=false;
   for(int t=0;t<4*3600;t+=10){
     if(!vm_running()){reims("start --headless "+vm_);sleep_s(5);continue;}
     std::vector<uint8_t> px;int w=0,h=0;
     if(screen_dump(px,w,h)){
       auto step=recognize_setup_assistant(px.data(),w,h).step;
       if(step!=SetupAssistantStep::Unknown||setup_assistant_card_visible(px.data(),w,h)){
         sleep_s(2);
         std::vector<uint8_t> px2;int w2=0,h2=0;
         if(screen_dump(px2,w2,h2)&&(recognize_setup_assistant(px2.data(),w2,h2).step!=SetupAssistantStep::Unknown||
             setup_assistant_card_visible(px2.data(),w2,h2))){reached=true;break;}
       }
       if(read_verdict(px)==Verdict::Red){
         finish_fail("The macOS installer reported an error before first boot.","needs-password");return;
       }
     }
     {
       std::lock_guard<std::mutex> lk(mu_);
       snap_.percent=std::min(92.0,70.0+t/240.0);
       snap_.detail="macOS is installing and may restart several times; "+std::to_string(t/60)+" min elapsed.";
     }
     sleep_s(10);
   }
   if(!reached){finish_fail("Installing macOS took longer than 4 hours and was stopped.","needs-password");return;}
 }
 // Offline provisioning with the pre-entered settings.
 set(ProvState::FirstBoot,93,"Setting up your macOS account",
     "Account, language, region, keyboard, time zone, auto-login and guest integration");
 std::string payload,err;
 if(!prepare_fresh_install_payload(root_,fresh_settings_,payload,err)){
   finish_fail(err,"needs-password");return;
 }
 {
   FreshInstallState st;st.origin="fresh";st.phase="offline";
   st.settings=fresh_settings_;st.settings.password.clear();
   std::string e;save_fresh_install_state(root_,st,e);
 }
 reims("stop "+vm_+" --force");
 for(int i=0;i<30&&vm_running();++i)sleep_s(1);
 if(reims_argv({"set",vm_,"--extra-args",payload_extra_args(payload)},&out)!=0){
   finish_fail("LSM couldn't attach its setup files to Recovery.","needs-password");return;
 }
 // Temporarily show the OpenCore picker (ShowPicker=true, Timeout=0) for
 // the offline-provisioning Recovery boot, matching offline_repair: on
 // Tahoe, Cmd+R alone repeatedly sails past Recovery into Setup Assistant.
 // Original values are persisted and restored on every exit path.
 bool picker_changed=false;bool picker_orig_show=false;int picker_orig_timeout=5;
 auto restore_picker=[&]{
   if(!picker_changed||vm_running())return;
   std::string oc=(fs::path(vm_dir_)/"opencore.qcow2").string();
   std::string backup,perr;
   if(opencore_set_picker_qcow2(oc,picker_orig_show,picker_orig_timeout,backup,perr)){
     picker_changed=false;
     opencore_picker_state_clear(opencore_picker_state_path(root_,vm_));
     log("OpenCore picker restored (ShowPicker="+
         std::string(picker_orig_show?"true":"false")+" Timeout="+
         std::to_string(picker_orig_timeout)+")");
   }else{
     log("OpenCore picker restore FAILED: "+perr);
   }
 };
 {
   std::string oc=(fs::path(vm_dir_)/"opencore.qcow2").string();
   std::string perr;
   if(fs::exists(oc)&&opencore_read_picker_qcow2(oc,picker_orig_show,picker_orig_timeout,perr)){
     std::string state=opencore_picker_state_path(root_,vm_);
     if(opencore_picker_is_temporary(picker_orig_show,picker_orig_timeout)){
       bool saved_show=false;int saved_timeout=5;
       if(opencore_picker_state_load(state,saved_show,saved_timeout)&&
          !opencore_picker_is_temporary(saved_show,saved_timeout)){
         picker_orig_show=saved_show;picker_orig_timeout=saved_timeout;
       }else{
         picker_orig_show=false;picker_orig_timeout=5;
       }
       picker_changed=true;
       std::string serr;opencore_picker_state_save(state,picker_orig_show,picker_orig_timeout,serr);
     }else{
       std::string serr;opencore_picker_state_save(state,picker_orig_show,picker_orig_timeout,serr);
       std::string backup;
       if(opencore_set_picker_qcow2(oc,true,0,backup,perr)){
         picker_changed=true;
         log("OpenCore picker temporarily shown (Timeout=0) for fresh-install Recovery entry");
       }else{
         opencore_picker_state_clear(state);
         log("OpenCore picker edit failed, hotkey-only Recovery entry: "+perr);
       }
     }
   }
 }
 bool offline_ok=false;
 if(boot_into_recovery()){
   offline_ok=guest_shell("P=$(dirname \"$(ls /Volumes/*/lsm-offline-setup.sh | head -1)\") && "
       "{ sh \"$P/lsm-offline-setup.sh\" \"$P\" > /tmp/lsm-offline.log 2>&1 || "
       "{ tail -n 16 /tmp/lsm-offline.log; sleep 15; false; }; }")&&
     wait_verdict([this](std::vector<uint8_t>&px,int&w,int&h){return screen_dump(px,w,h);},300)==Verdict::Green;
 }
 if(offline_ok){
   guest_shell("sync; sync");sleep_s(10);
   core::QmpUnixClient q(qmp_socket_for(vm_dir_));std::string r;
   q.execute("{\"execute\":\"stop\"}",r,30000);
   q.execute("{\"execute\":\"quit\"}",r,30000);
   for(int i=0;i<60&&vm_running();++i)sleep_s(1);
 }
 reims("stop "+vm_+" --force");
 for(int i=0;i<30&&vm_running();++i)sleep_s(1);
 restore_picker();
 reims_argv({"set",vm_,"--extra-args",""},&out);
 erase_fresh_install_payload(root_);
 fresh_settings_.wipe_password();
 if(!offline_ok){
   finish_fail("macOS couldn't be set up with your pre-entered settings. Re-enter them to retry; the disk was preserved.","needs-password");
   return;
 }
 reims_argv({"set",vm_,"--network","true","--audio","true","--ssh-port",std::to_string(ssh_port_)},&out);
 {
   FreshInstallState st;st.origin="fresh";st.phase="first-boot";
   st.settings=fresh_settings_;st.settings.password.clear();
   std::string e;save_fresh_install_state(root_,st,e);
 }
 set(ProvState::FirstBoot,96,"Starting macOS","Auto-login to your desktop");
 if(reims("start --headless "+vm_)!=0){finish_fail("macOS didn't start after setup.","failed");return;}
 set(ProvState::FirstBoot,97,"Checking your desktop","Waiting for auto-login to the Finder desktop");
 bool desktop=false;
 for(int t=0;t<1800;t+=10){
   hostfwd_add(vm_dir_,ssh_port_);
   if(ssh_desktop_ready(root_,fresh_settings_.username,ssh_port_)){desktop=true;break;}
   if(!vm_running())reims("start --headless "+vm_);
   sleep_s(10);
 }
 if(!desktop){
   finish_fail("macOS did not reach your auto-logged-in desktop within 30 minutes.","failed");
   return;
 }
 // Screen Recording auto-grant. Order matters (measured 2026-12-06):
 // finalize the agent bundle identity first, then one temporary
 // csr-active-config=0x02 boot writes the TCC row with the correct csreq,
 // then csr is restored and the grant persists under SIP. Failure leaves
 // a needs_user state the Manager surfaces as the manual toggle.
 set(ProvState::Finishing,98,"Granting Screen Recording",
     "Finalizing the guest agent, then granting window capture automatically");
 {
   hostfwd_add(vm_dir_,ssh_port_);
   std::string user=fresh_settings_.username,out;
   int rc=ssh_run(root_,user,ssh_port_,
     "sh ~/.local/share/lsm/guest-agent/install-in-guest-linux.sh",out);
   log("guest-agent install rc="+std::to_string(rc)+"\n"+out);
   if(rc!=0||out.find("screen_recording_grant=granted")==std::string::npos){
     TccGrantHooks hooks;
     hooks.ssh=[&](const std::string& cmd,std::string& o){
       return ssh_run(root_,user,ssh_port_,cmd,o);};
     hooks.wait_guest_ready=[&](int timeout_s){
       for(int t=0;t<timeout_s;t+=5){
         hostfwd_add(vm_dir_,ssh_port_);
         if(ssh_desktop_ready(root_,user,ssh_port_))return true;
         if(!vm_running())reims("start --headless "+vm_);
         sleep_s(5);
       }
       return ssh_desktop_ready(root_,user,ssh_port_);
     };
     hooks.stop_vm=[&](int timeout_s){
       std::string o;ssh_run(root_,user,ssh_port_,"sudo -n shutdown -h now",o);
       for(int t=0;t<timeout_s&&vm_running();++t)sleep_s(1);
       if(vm_running())reims("stop "+vm_+" --force");
       for(int t=0;t<30&&vm_running();++t)sleep_s(1);
       return !vm_running();
     };
     hooks.start_vm=[&]{
       std::string o;
       reims_argv({"set",vm_,"--ssh-port",std::to_string(ssh_port_)},&o);
       if(reims("start --headless "+vm_)!=0)return false;
       for(int i=0;i<10;++i){hostfwd_add(vm_dir_,ssh_port_);sleep_s(1);}
       return true;
     };
     hooks.log=[this](const std::string& line){log(line);};
     auto grant=tcc_auto_grant(vm_dir_+"/opencore.qcow2",hooks);
     grant_status=tcc_grant_status_name(grant.status);
     log("tcc auto-grant: "+grant_status+" "+grant.detail);
     if(!grant.csr_restored){
       finish_fail("Screen Recording grant left csr-active-config unrestored. "+grant.detail,"failed");
       return;
     }
   }else{
     grant_status="granted";
   }
 }
 set(ProvState::Finishing,98,"Finishing touches","Syncing macOS apps");
 {
   // Persist the guest SSH target so Refresh apps works after fresh
   // install without environment variables (same file offline repair
   // writes for imported systems).
   std::error_code ec;
   fs::path cfg=fs::path(root_)/"runtime"/"config"/"guest-ssh.conf";
   fs::create_directories(cfg.parent_path(),ec);
   std::ofstream out(cfg);
   if(out){
     out<<"target="<<fresh_settings_.username<<"@127.0.0.1\n";
     out<<"key="<<fresh_install_ssh_key_path(root_)<<"\n";
     out<<"user="<<fresh_settings_.username<<"\n";
     out.close();
     fs::permissions(cfg,fs::perms::owner_read|fs::perms::owner_write,ec);
   }
 }
 {
   AppRegistry registry;int synced=0;std::string sync_err;
   if(sync_guest_apps(registry,ssh_port_,fresh_settings_.username+"@127.0.0.1",
                      fresh_install_ssh_key_path(root_),synced,sync_err))
     log("apps-sync: "+std::to_string(synced)+" apps");
   else
     log("apps-sync deferred: "+sync_err);
 }
 {
   // The LSM Manager shortcut lands on the Linux desktop as part of a
   // completed macOS installation (idempotent; failure never fails setup).
   std::string shortcut,shortcut_err;
   if(create_manager_desktop_shortcut(shortcut,shortcut_err))
     log("desktop shortcut: "+shortcut);
   else
     log("desktop shortcut deferred: "+shortcut_err);
 }
 {
   TemporaryCsrState cst;
   if(load_temporary_csr_state(root_,cst)&&cst.temporary&&
      (cst.applied_csr!=cst.original_csr||cst.applied_boot_args!=cst.original_boot_args)){
     set(ProvState::Finishing,99,"Restoring OpenCore security settings",
         "Returning csr-active-config and boot-args to their original values");
     std::string user=fresh_settings_.username,out;
     ssh_run(root_,user,ssh_port_,"sudo -n shutdown -h now",out);
     for(int t=0;t<120&&vm_running();++t)sleep_s(1);
     if(vm_running()){reims("stop "+vm_+" --force");for(int t=0;t<30&&vm_running();++t)sleep_s(1);}
     if(!restore_csr("setup complete")){
       finish_fail("Setup completed but restoring the original csr-active-config failed. The relaxed value is still applied; restore it from VM Settings before trusting this VM.","failed");
       return;
     }
     if(reims("start --headless "+vm_)!=0){
       finish_fail("macOS did not restart after restoring the original csr-active-config.","failed");return;
     }
     bool desktop2=false;
     for(int t=0;t<900;t+=10){
       hostfwd_add(vm_dir_,ssh_port_);
       if(ssh_desktop_ready(root_,user,ssh_port_)){desktop2=true;break;}
       if(!vm_running())reims("start --headless "+vm_);
       sleep_s(10);
     }
     if(!desktop2){
       finish_fail("macOS did not return to the desktop after restoring the original csr-active-config.","failed");
       return;
     }
   }else if(load_temporary_csr_state(root_,cst)&&!cst.temporary){
     std::string e;bool restored=false;restore_temporary_csr(root_,e,restored);
     log("csr options kept by explicit choice");
   }
 }
 {
   FreshInstallState st;st.origin="fresh";st.phase="ready";
   st.settings=fresh_settings_;st.settings.password.clear();
   st.screen_recording=grant_status;
   std::string e;save_fresh_install_state(root_,st,e);
 }
 has_fresh_settings_=false;
 set(ProvState::Ready,100,"macOS desktop is ready");
}
bool Provisioner::repair_first_boot(const std::string& vm,int ssh_port,std::string& err){
 FreshInstallState st;
 if(load_fresh_install_state(root_,st)&&st.origin=="fresh"){
   if(st.phase=="ready"){
     if(running_.exchange(true)){err="setup already running";return false;}
     if(worker_.joinable())worker_.join();
     worker_=std::thread([this,vm,ssh_port]{
       set(ProvState::FirstBoot,90,"Checking macOS sign-in");
       std::string out;reims("start --headless "+vm,&out);
       FreshInstallState s;load_fresh_install_state(root_,s);
       for(int i=0;i<60;++i){
         if(ssh_desktop_ready(root_,s.settings.username,ssh_port)){
           std::string shortcut,shortcut_err;
           create_manager_desktop_shortcut(shortcut,shortcut_err);
           set(ProvState::Ready,100,"macOS desktop is ready");running_=false;return;
         }
         sleep_s(5);
       }
       fail("macOS desktop did not become reachable over SSH.");
       running_=false;
     });
     return true;
   }
   err="Re-enter your macOS account and locale settings in LSM Manager to resume fresh-install setup; the password is not stored.";
   return false;
 }
 err="Imported/existing disks use the manual guest-session steps; see docs/LINUX.md.";
 return false;
}
bool Provisioner::offline_agent_repair(const std::string& vm,int ssh_port,
                                       const std::string& user_hint,std::string& err){
 if(!user_hint.empty()&&(user_hint.size()>64||
    user_hint.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")!=std::string::npos)){
   err="macOS user name contains unsupported characters.";return false;
 }
 if(running_.exchange(true)){err="macOS setup/repair is already running";return false;}
 if(worker_.joinable())worker_.join();
 {std::lock_guard<std::mutex> lk(mu_);
  snap_.started_epoch=static_cast<int64_t>(std::time(nullptr));
  snap_.stage_started_epoch=snap_.started_epoch;snap_.resumable=false;}
 set(ProvState::Preparing,-1,"Repairing guest integration",
     "Recovery will grant mouse/keyboard permission and enable app sync; no macOS password is needed");
 worker_=std::thread([this,vm,ssh_port,user_hint]{
  // Temporary OpenCore picker (ShowPicker + long Timeout) so the Cmd+R
  // hotkey window cannot be missed; original values restored before
  // macOS is started normally again, on every exit path.
  bool picker_changed=false;bool picker_orig_show=false;
  int picker_orig_timeout=5;
  auto restore_picker=[this,&picker_changed,&picker_orig_show,
                       &picker_orig_timeout]{
    if(!picker_changed||vm_running())return;
    std::string oc=(fs::path(vm_dir_)/"opencore.qcow2").string();
    std::string backup,perr;
    if(opencore_set_picker_qcow2(oc,picker_orig_show,picker_orig_timeout,
                                 backup,perr)){
      picker_changed=false;
      opencore_picker_state_clear(opencore_picker_state_path(root_,vm_));
      log("OpenCore picker restored (ShowPicker="+
          std::string(picker_orig_show?"true":"false")+" Timeout="+
          std::to_string(picker_orig_timeout)+")");
    }else{
      log("OpenCore picker restore FAILED: "+perr+
          " (picker stays visible; backup kept beside opencore.qcow2)");
    }
  };
  auto finish_fail=[this,&restore_picker,&picker_changed](
                       const std::string& why){
    // Always leave macOS running again for the user, even on failure.
    // If the picker was temporarily shown (Timeout=0) the VM may be
    // sitting in the picker or on the normal desktop; restore_picker
    // cannot edit opencore.qcow2 while it runs, so stop first, restore
    // the original picker values, then start normally. Without this
    // the picker stayed visible after a failed repair.
    std::string out;reims_argv({"set",vm_,"--extra-args",""},&out);
    if(picker_changed&&vm_running()){
      reims("stop "+vm_+" --force",&out);
      for(int i=0;i<30&&vm_running();++i)sleep_s(1);
    }
    restore_picker();
    if(!vm_running())reims("start --headless "+vm_,&out);
    // The restart above drops the QMP-added host forwards (the
    // guest-agent 4445 forward has no reims option): re-add them or
    // the agent stays disconnected after a failed repair (measured
    // Tahoe 2026-12-08, recovered only by a manual hostfwd_add).
    // Retry briefly while QMP comes up; duplicates are harmless.
    if(fs::exists(fs::path(vm_dir_)/"disk.qcow2")){
      for(int i=0;i<6;++i){
        if(vm_running()&&hostfwd_add(vm_dir_,ssh_port_))break;
        sleep_s(2);
      }
      log("offline repair failure path: hostfwd_add re-applied for ssh port "+
          std::to_string(ssh_port_)+" and guest agent port "+
          std::to_string(core::resolve_agent_port()));
    }
    fail(why);
  };
  vm_=vm;ssh_port_=ssh_port;
  vm_dir_=(fs::path(root_)/"runtime"/"reims-ctl"/"vms"/vm_).string();
  // User fallback: when the caller passes no hint, reuse the user a
  // previous repair/fresh install persisted in guest-ssh.conf. The
  // payload result file can fail to come back from Recovery (vvfat
  // mounts read-only there), and without a known user a completed
  // repair was reported as failed (Tahoe 2026-12-08: script finished
  // with user=hirata tcc=granted, provisioner still failed on the
  // empty user).
  std::string effective_user_hint=user_hint;
  if(effective_user_hint.empty()){
    fs::path cfg=fs::path(root_)/"runtime"/"config"/"guest-ssh.conf";
    std::istringstream in(read_all(cfg));std::string line;
    while(std::getline(in,line)){
      if(!line.empty()&&line.back()=='\r')line.pop_back();
      if(line.rfind("user=",0)==0){
        std::string cand=line.substr(5);
        if(!cand.empty()&&cand.size()<=64&&
           cand.find_first_not_of(
             "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")
             ==std::string::npos)
          effective_user_hint=cand;
        else
          log("guest-ssh.conf user= ignored (unsupported characters)");
        break;
      }
    }
    if(!effective_user_hint.empty())
      log("offline repair user from guest-ssh.conf: "+effective_user_hint);
  }
  if(!fs::exists(fs::path(vm_dir_)/"disk.qcow2")){
    finish_fail("VM "+vm_+" has no macOS disk to repair.");running_=false;return;
  }
  // Payload: repair script + current agent files + LSM SSH public key.
  fs::path payload=fs::path(root_)/"cache"/"tmp"/"lsm-repair-payload";
  std::error_code ec;fs::remove_all(payload,ec);fs::create_directories(payload,ec);
  ::chmod(payload.c_str(),0700);
  auto find_asset=[this](const std::vector<std::string>& rels)->fs::path{
    std::vector<fs::path> bases;
    bases.push_back(exe_dir()/".."/"share"/"lsm");
    bases.push_back(fs::path(root_)/"share"/"lsm");
    if(const char* h=std::getenv("HOME");h&&*h)
      bases.push_back(fs::path(h)/".local"/"share"/"lsm");
    bases.push_back(fs::path(root_)/"src");
    bases.push_back(exe_dir()/".."/".."/"src");
    bases.push_back(fs::current_path()/"src");
    for(auto&rel:rels)for(auto&b:bases){
      std::error_code e2;auto p=fs::weakly_canonical(b/rel,e2);
      if(fs::is_regular_file(p,e2))return p;
    }
    return {};
  };
  struct Asset{std::vector<std::string> rels;const char* name;bool required;};
  const Asset assets[]={
    {{"guest/lsm-offline-repair.sh","lsm-guest/provision/lsm-offline-repair.sh"},"lsm-offline-repair.sh",true},
    {{"guest-agent/lsm-guest-agent","lsm-guest-agent/prebuilt/lsm-guest-agent"},"lsm-guest-agent",false},
    {{"guest-agent/Info.plist","lsm-guest-agent/Info.plist"},"Info.plist",false},
    {{"guest-agent/com.lsm.guestagent.plist","lsm-guest-agent/com.lsm.guestagent.plist"},"com.lsm.guestagent.plist",false},
    {{"guest-agent/install-in-guest-linux.sh","lsm-guest-agent/install-in-guest-linux.sh"},"install-in-guest-linux.sh",false},
    {{"guest-agent/lsm_guest_agent.m","lsm-guest-agent/lsm_guest_agent.m"},"lsm_guest_agent.m",false},
    {{"guest/lsm-session-policy.sh","lsm-guest/agent/lsm-session-policy.sh"},"lsm-session-policy.sh",false},
    {{"guest/lsm-tcc-grant.sh","lsm-guest/agent/lsm-tcc-grant.sh"},"lsm-tcc-grant.sh",false},
    {{"guest-agent/lsm.png","manager/lsm.png"},"lsm.png",false},
  };
  for(auto&a:assets){
    fs::path src=find_asset(a.rels);
    if(src.empty()){
      if(a.required){finish_fail(std::string(a.name)+" was not found; reinstall LSM.");running_=false;return;}
      continue;
    }
    fs::copy_file(src,payload/a.name,fs::copy_options::overwrite_existing,ec);
    ::chmod((payload/a.name).c_str(),0755);
  }
  fs::path key=fresh_install_ssh_key_path(root_);
  fs::create_directories(key.parent_path(),ec);::chmod(key.parent_path().c_str(),0700);
  if(!fs::exists(key)||!fs::exists(key.string()+".pub")){
    std::string out;
    if(run_capture({"ssh-keygen","-q","-t","ed25519","-N","","-C","lsm-runtime",
                    "-f",key.string()},out)!=0){
      finish_fail("ssh-keygen is not available to create the LSM guest key.");
      running_=false;return;
    }
  }
  ::chmod(key.c_str(),0600);
  {std::ofstream f(payload/"authorized_keys",std::ios::trunc);
   f<<read_all(key.string()+".pub");}
  {std::ofstream f(payload/"VERSION.txt",std::ios::trunc);
   f<<"Linux Subsystem for macOS guest agent\nversion: "<<kLsmVersion<<"\n";}

  set(ProvState::BootingRecovery,-1,"Restarting macOS into Recovery",
      "Granting Accessibility/PostEvent and enabling Remote Login offline");
  if(vm_running()){
    std::string out;reims("stop "+vm_,&out);
    for(int i=0;i<90&&vm_running();++i)sleep_s(1);
    if(vm_running()){reims("stop "+vm_+" --force",&out);
      for(int i=0;i<30&&vm_running();++i)sleep_s(1);}
  }
  if(vm_running()){finish_fail("macOS did not stop for the Recovery repair.");running_=false;return;}
  {
    std::string out;
    if(reims_argv({"set",vm_,"--extra-args",payload_extra_args_rw(payload.string())},&out)!=0){
      finish_fail("LSM couldn't attach its repair files to Recovery: "+out);
      running_=false;return;
    }
  }
  {
    // Show the OpenCore picker with Timeout=0 (no auto-boot) for the
    // repair boot(s): boot_into_recovery detects the picker screen
    // and selects the Recovery entry with Right+Return. With
    // ShowPicker=false/Timeout=5, and even with Timeout=30, Cmd+R
    // repeatedly missed and the normal desktop booted instead
    // (measured Tahoe 2026-12-07); Timeout=0 also guarantees the VM
    // cannot auto-boot past the picker while selection is verified.
    // Original values are persisted before the edit and restored on
    // every exit path, so an interrupted repair cannot strand the
    // picker at true/0. Best effort: a picker edit failure still
    // tries the plain hotkey path.
    std::string oc=(fs::path(vm_dir_)/"opencore.qcow2").string();
    std::string perr;
    if(fs::exists(oc)&&
       opencore_read_picker_qcow2(oc,picker_orig_show,
                                  picker_orig_timeout,perr)){
      std::string state=opencore_picker_state_path(root_,vm_);
      if(opencore_picker_is_temporary(picker_orig_show,
                                       picker_orig_timeout)){
        // Leftover temporary value from an interrupted repair. It is
        // NOT the user's original setting: restore the persisted
        // original when known, else the auto-boot default, when this
        // repair finishes. Treating true/0 as the original is what
        // left normal starts stuck at the picker (Tahoe 2026-12-08).
        bool saved_show=false;int saved_timeout=5;
        if(opencore_picker_state_load(state,saved_show,saved_timeout)&&
           !opencore_picker_is_temporary(saved_show,saved_timeout)){
          picker_orig_show=saved_show;
          picker_orig_timeout=saved_timeout;
        }else{
          picker_orig_show=false;
          picker_orig_timeout=5;
        }
        picker_changed=true;
        std::string serr;
        if(!opencore_picker_state_save(state,picker_orig_show,
                                       picker_orig_timeout,serr))
          log("OpenCore picker state save failed: "+serr);
        log("OpenCore picker already at repair-temporary "
            "ShowPicker=true Timeout=0 (interrupted repair?); will "
            "restore ShowPicker="+
            std::string(picker_orig_show?"true":"false")+" Timeout="+
            std::to_string(picker_orig_timeout)+" after this repair");
      }else{
        std::string serr;
        if(!opencore_picker_state_save(state,picker_orig_show,
                                       picker_orig_timeout,serr))
          log("OpenCore picker state save failed: "+serr+
              " (restore still runs on every exit path)");
        std::string backup;
        if(opencore_set_picker_qcow2(oc,true,0,backup,perr)){
          picker_changed=true;
          log("OpenCore picker temporarily shown (Timeout=0) for "
              "Recovery entry; original ShowPicker="+
              std::string(picker_orig_show?"true":"false")+" Timeout="+
              std::to_string(picker_orig_timeout));
        }else{
          opencore_picker_state_clear(state);
          log("OpenCore picker edit failed, hotkey-only Recovery "
              "entry: "+perr);
        }
      }
    }else if(fs::exists(oc)){
      log("OpenCore picker read failed, hotkey-only Recovery entry: "+
          perr);
    }
  }
  bool ok=false;
  if(boot_into_recovery()){
    std::string cmd="{ ls /Volumes; ls /Volumes/*/lsm-offline-repair.sh; } > /tmp/lsm-repair.log 2>&1; "
      "P=$(ls -d /Volumes/*/lsm-offline-repair.sh 2>/dev/null | head -1); P=$(dirname \"$P\"); "
      "[ -f \"$P/lsm-offline-repair.sh\" ] && { sh \"$P/lsm-offline-repair.sh\" \"$P\"";
    if(!effective_user_hint.empty())cmd+=" '"+effective_user_hint+"'";
    cmd+=" >> /tmp/lsm-repair.log 2>&1; rc=$?; tail -n 20 /tmp/lsm-repair.log; "
         "cp /tmp/lsm-repair.log \"$P/lsm-repair.log\" 2>/dev/null; sleep 5; [ $rc -eq 0 ]; }";
    ok=guest_shell(cmd,"/tmp/lsm-repair.log")&&
       wait_verdict([this](std::vector<uint8_t>&px,int&w,int&h){return screen_dump(px,w,h);},300)==Verdict::Green;
  }
  if(!ok){
    // Keep the Recovery Terminal output for diagnosis: the tail of the
    // repair log is on screen when the verdict is red.
    std::vector<uint8_t> px;int w=0,h=0;
    if(screen_dump(px,w,h)){
      std::error_code ec2;fs::create_directories(fs::path(root_)/"logs",ec2);
      std::ofstream ppm(fs::path(root_)/"logs"/"repair-failure.ppm",std::ios::binary);
      ppm<<"P6\n"<<w<<" "<<h<<"\n255\n";
      ppm.write(reinterpret_cast<const char*>(px.data()),
                static_cast<std::streamsize>(px.size()));
      log("repair failure screen saved to logs/repair-failure.ppm");
    }
  }
  if(vm_running()){
    // Graceful QMP quit (not force stop) so the writable payload volume
    // flushes the result/log files back to the host directory.
    guest_shell("sync; sync");sleep_s(5);
    core::QmpUnixClient q(qmp_socket_for(vm_dir_));std::string r;
    q.execute("{\"execute\":\"stop\"}",r,30000);
    q.execute("{\"execute\":\"quit\"}",r,30000);
    for(int i=0;i<60&&vm_running();++i)sleep_s(1);
  }
  {std::string out;reims("stop "+vm_+" --force",&out);
   reims_argv({"set",vm_,"--extra-args",""},&out);}
  for(int i=0;i<30&&vm_running();++i)sleep_s(1);

  // Result written back through the payload volume.
  std::string result=read_all(payload/"lsm-repair-result.txt");
  std::string repair_log=read_all(payload/"lsm-repair.log");
  if(!repair_log.empty())log("offline repair log:\n"+repair_log);
  auto result_value=[&](const std::string& k)->std::string{
    std::istringstream in(result);std::string line;
    while(std::getline(in,line))
      if(line.rfind(k+"=",0)==0)return line.substr(k.size()+1);
    return {};
  };
  std::string user=result_value("user");
  if(user.empty())user=effective_user_hint;
  bool agent_updated=result_value("agent_updated")=="true";
  std::string tcc_status=result_value("tcc");
  // The payload volume can mount read-only in Recovery, so the result
  // file is best-effort: a green verdict (script exit 0) plus a known
  // user (result, hint, or guest-ssh.conf) is success even when the
  // payload result never came back; tcc/agent_updated are then
  // completed from ~/.local/share/lsm/repair-result.txt over SSH
  // below. A payload result that did come back with tcc!=granted
  // still fails here.
  if(!ok||(!result.empty()&&tcc_status!="granted")||user.empty()){
    std::string why="Offline repair did not complete";
    if(!result.empty())why+=" ("+result+")";
    why+=". If FileVault is on, Recovery needs your macOS password once: "
         "open the LSM_AGENT volume in macOS and run install.command, or "
         "allow lsm-guest-agent in Privacy & Security > Accessibility.";
    finish_fail(why);running_=false;return;
  }
  log("offline repair granted for user "+user+
      (agent_updated?" (agent updated in Recovery)":" (agent update continues over SSH)"));
  // Persist SSH target/key so Refresh apps works without env vars.
  {
    fs::path cfg=fs::path(root_)/"runtime"/"config"/"guest-ssh.conf";
    fs::create_directories(cfg.parent_path(),ec);
    std::ofstream f(cfg,std::ios::trunc);
    f<<"target="<<user<<"@127.0.0.1\nkey="<<key.string()<<"\nuser="<<user<<"\n";
    ::chmod(cfg.c_str(),0600);
  }
  set(ProvState::FirstBoot,-1,"Starting macOS","Waiting for Remote Login and the guest agent");
  restore_picker();
  {
    std::string out;
    reims_argv({"set",vm_,"--ssh-port",std::to_string(ssh_port_)},&out);
    if(reims("start --headless "+vm_,&out)!=0){
      finish_fail("macOS did not restart after repair: "+out);running_=false;return;
    }
  }
  bool ssh_ready=false;
  // Measured on Tahoe (2026-12-08): after restore_picker the normal
  // restart still stopped at the OpenCore picker and did not
  // auto-boot even with Timeout=5; a manual Return on the macOS
  // entry (leftmost, already selected) was required. While waiting
  // for SSH, watch for the picker screen (same centroid detection
  // as the Recovery entry) and confirm the leftmost macOS entry
  // with Return, at most 5 times. If the selection is not leftmost
  // (centroid right of the macOS position, i.e. Recovery/tool),
  // step Left instead of booting the wrong entry, also bounded.
  int picker_returns=0,picker_lefts=0;
  bool picker_exhausted_logged=false;
  for(int t=0;t<900&&!ssh_ready;t+=5){
    hostfwd_add(vm_dir_,ssh_port_);
    std::string out;
    if(ssh_run(root_,user,ssh_port_,"true",out)==0)ssh_ready=true;
    else{
      double cx=0;
      if(picker_selection_centroid(cx)){
        if(cx<0.46&&picker_returns<5){
          ++picker_returns;
          log("OpenCore picker shown after repair (selection centroid x="+
              std::to_string(cx)+", macOS entry leftmost); sending Return ("+
              std::to_string(picker_returns)+"/5) to boot macOS");
          send_picker_key("post-repair picker Return","ret");
        }else if(cx>=0.46&&picker_lefts<5){
          ++picker_lefts;
          log("OpenCore picker shown after repair but selection is not "+
              std::string("the leftmost macOS entry (centroid x=")+
              std::to_string(cx)+"); sending Left ("+
              std::to_string(picker_lefts)+"/5) instead of Return");
          send_picker_key("post-repair picker Left","left");
        }else if(!picker_exhausted_logged){
          picker_exhausted_logged=true;
          log("OpenCore picker still shown after repair but picker key "+
              std::string("budget is exhausted (returns=")+
              std::to_string(picker_returns)+" lefts="+
              std::to_string(picker_lefts)+", centroid x="+
              std::to_string(cx)+"); waiting for SSH only");
        }
      }
      sleep_s(5);
    }
  }
  if(!ssh_ready){
    finish_fail("macOS restarted but Remote Login did not answer. "
                "Accessibility was granted; enable Remote Login in macOS "
                "Settings > General > Sharing, then use Refresh apps.");
    running_=false;return;
  }
  {
    // Complete tcc/agent_updated from the copy of the result the
    // repair script writes into the user's home; this is the only
    // copy when the payload volume mounted read-only in Recovery
    // and no result came back through it.
    std::string remote_result;
    if(ssh_run(root_,user,ssh_port_,
               "cat ~/.local/share/lsm/repair-result.txt 2>/dev/null",
               remote_result)==0&&!remote_result.empty()){
      auto remote_value=[&](const std::string& k)->std::string{
        std::istringstream in(remote_result);std::string line;
        while(std::getline(in,line)){
          if(!line.empty()&&line.back()=='\r')line.pop_back();
          if(line.rfind(k+"=",0)==0)return line.substr(k.size()+1);
        }
        return {};
      };
      log("offline repair result from guest home:\n"+remote_result);
      if(tcc_status.empty())tcc_status=remote_value("tcc");
      if(remote_value("agent_updated")=="true")agent_updated=true;
      std::string remote_user=remote_value("user");
      if(!remote_user.empty()&&remote_user!=user)
        log("offline repair result user="+remote_user+
            " differs from SSH user="+user+"; keeping the SSH user");
      log("offline repair completed fields: tcc="+
          (tcc_status.empty()?"unknown":tcc_status)+
          " agent_updated="+(agent_updated?"true":"false"));
    }else{
      log("offline repair result not readable from guest home; "
          "continuing with payload fields tcc="+
          (tcc_status.empty()?"unknown":tcc_status)+
          " agent_updated="+(agent_updated?"true":"false"));
    }
  }
  // Agent update over SSH (user-level bundle, no sudo): sign with the same
  // identifier-only requirement the TCC rows key on, switch the LaunchAgent,
  // and roll back automatically if the new agent does not report granted
  // permissions after the host reconnects.
  if(!agent_updated){
    set(ProvState::Finishing,-1,"Updating the guest agent",
        "Installing the current agent for "+user+" over SSH (no sudo)");
    const std::string remote_update=
      "set -u; D=\"$HOME/.local/share/lsm/guest-agent\"; "
      "B=\"$HOME/.local/share/lsm/lsm-guest-agent.app\"; "
      "command -v codesign >/dev/null 2>&1 || { echo agent_update=skipped-no-codesign; exit 0; }; "
      "[ -f \"$D/lsm-guest-agent\" ] || { echo agent_update=skipped-no-payload; exit 0; }; "
      "rm -rf \"$B.new\"; mkdir -p \"$B.new/Contents/MacOS\" \"$B.new/Contents/Resources\"; "
      "cp \"$D/lsm-guest-agent\" \"$B.new/Contents/MacOS/lsm-guest-agent\"; "
      "chmod 755 \"$B.new/Contents/MacOS/lsm-guest-agent\"; "
      "[ -f \"$D/Info.plist\" ] && cp \"$D/Info.plist\" \"$B.new/Contents/Info.plist\"; "
      "[ -f \"$D/lsm.png\" ] && cp \"$D/lsm.png\" \"$B.new/Contents/Resources/lsm.png\"; "
      "chmod 644 \"$B.new/Contents/Info.plist\" 2>/dev/null; "
      "codesign --force --deep --sign - --identifier com.lsm.guestagent "
      "\"-r=designated => identifier \\\"com.lsm.guestagent\\\"\" \"$B.new\" >/dev/null 2>&1 || "
      "{ echo agent_update=sign-failed; exit 0; }; "
      "codesign --verify --deep --strict \"$B.new\" >/dev/null 2>&1 || "
      "{ echo agent_update=verify-failed; exit 0; }; "
      "PLIST=\"$HOME/Library/LaunchAgents/com.lsm.guestagent.plist\"; "
      "cp \"$PLIST\" \"$PLIST.lsm-backup\" 2>/dev/null; "
      "rm -rf \"$B.old\"; [ -d \"$B\" ] && mv \"$B\" \"$B.old\"; mv \"$B.new\" \"$B\"; "
      // BTM advisory: rewriting the plist (even identical) or
      // bootout/bootstrap on every update invalidates the background-item
      // registration and macOS re-posts the background-activity
      // notification. Stage the plist, compare, and only re-register when
      // the content actually changes; otherwise kickstart in place.
      "cat > \"$PLIST.new\" <<EOF\n"
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
      "<plist version=\"1.0\"><dict>\n"
      "<key>Label</key><string>com.lsm.guestagent</string>\n"
      "<key>ProgramArguments</key><array><string>$B/Contents/MacOS/lsm-guest-agent</string><string>4445</string></array>\n"
      "<key>RunAtLoad</key><true/><key>KeepAlive</key><true/>\n"
      "<key>StandardOutPath</key><string>/tmp/lsm-guest-agent.log</string>\n"
      "<key>StandardErrorPath</key><string>/tmp/lsm-guest-agent.err</string>\n"
      "</dict></plist>\n"
      "EOF\n"
      ": > /tmp/lsm-guest-agent.err; "
      "if [ -f \"$PLIST\" ] && cmp -s \"$PLIST.new\" \"$PLIST\"; then rm -f \"$PLIST.new\"; "
      "launchctl kickstart -k \"gui/$(id -u)/com.lsm.guestagent\" >/dev/null 2>&1 || "
      "launchctl bootstrap \"gui/$(id -u)\" \"$PLIST\" 2>/dev/null || launchctl load -w \"$PLIST\"; "
      "else mv \"$PLIST.new\" \"$PLIST\"; "
      "launchctl bootout \"gui/$(id -u)/com.lsm.guestagent\" >/dev/null 2>&1; "
      "launchctl bootstrap \"gui/$(id -u)\" \"$PLIST\" 2>/dev/null || launchctl load -w \"$PLIST\"; fi; "
      "for i in 1 2 3 4 5 6 7 8 9 10 11 12; do sleep 2; "
      "grep -q 'accessibility=granted' /tmp/lsm-guest-agent.err 2>/dev/null && break; done; "
      "if grep -q 'accessibility=granted' /tmp/lsm-guest-agent.err 2>/dev/null && "
      "grep -q 'screen_recording=granted' /tmp/lsm-guest-agent.err 2>/dev/null; then "
      "echo agent_update=ok; grep 'lsm-guest-agent]' /tmp/lsm-guest-agent.err | tail -2; "
      "else echo agent_update=rollback; "
      "if [ -f \"$PLIST.lsm-backup\" ] && ! cmp -s \"$PLIST.lsm-backup\" \"$PLIST\"; then "
      "cp \"$PLIST.lsm-backup\" \"$PLIST\"; "
      "launchctl bootout \"gui/$(id -u)/com.lsm.guestagent\" >/dev/null 2>&1; "
      "launchctl bootstrap \"gui/$(id -u)\" \"$PLIST\" 2>/dev/null || launchctl load -w \"$PLIST\"; "
      "else launchctl kickstart -k \"gui/$(id -u)/com.lsm.guestagent\" >/dev/null 2>&1; fi; fi";
    std::string out;
    int rc=ssh_run(root_,user,ssh_port_,remote_update,out);
    log("agent update rc="+std::to_string(rc)+"\n"+out);
  }
  set(ProvState::Finishing,-1,"Syncing installed apps",
      "Fetching the macOS app list and icons");
  {
    AppRegistry registry;int synced=0;std::string sync_err;
    if(sync_guest_apps(registry,ssh_port_,user+"@127.0.0.1",key.string(),synced,sync_err))
      log("apps-sync: "+std::to_string(synced)+" apps");
    else
      log("apps-sync deferred: "+sync_err);
  }
  set(ProvState::Ready,100,"Guest integration repaired",
      "Accessibility/PostEvent granted, Remote Login on, apps synced for "+user);
  running_=false;
 });
 return true;
}
} // namespace lsm::runtime
