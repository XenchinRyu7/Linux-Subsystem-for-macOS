// LSM Linux daemon: Manager HTTP API + VM/QMP/guest-bridge/WebDAV ownership.
#include "lsm/app_registry.hpp"
#include "lsm/compositor.hpp"
#include "lsm/guest_bridge.hpp"
#include "lsm/host_probe.hpp"
#include "lsm/paths.hpp"
#include "lsm/provisioner.hpp"
#include "lsm/fresh_install.hpp"
#include "lsm/qmp_unix.hpp"
#include "lsm/services.hpp"
#include "lsm/shell_integration.hpp"
#include "lsm/disk_import.hpp"
#include "lsm/vm_import.hpp"
#include "lsm/guest_session_policy.hpp"
#include "lsm/guest_app_sync.hpp"
#include "lsm/setup_options.hpp"
#include "lsm/smbios.hpp"
#include "lsm/updater.hpp"
#include "lsm/usb_devices_linux.hpp"
#include "lsm/version.hpp"
#include "lsm/vm_manager.hpp"
#include "lsm/webdav_server.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <random>
#include <set>
#include <sstream>
#include <sched.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>
namespace fs=std::filesystem;
namespace {
std::atomic<bool> g_stop{false};
// First SIGINT/SIGTERM asks the accept and idle loops to stop; a
// second one exits immediately, so a daemon stuck in a blocking call
// (measured 2026-12-07: idle thread parked in poll, main thread in
// join, SIGTERM never took effect) can always be terminated.
void on_signal(int){if(g_stop.exchange(true))std::_Exit(0);}
std::string esc(const std::string& s){std::string o;for(char c:s){if(c=='"'||c=='\\')o+='\\';if(c=='\n')o+="\\n";else if(c=='\r')o+="\\r";else o+=c;}return o;}
std::string ok_json(bool ok,const std::string& extra=""){return std::string("{\"ok\":")+(ok?"true":"false")+extra+"}";}
std::string err_json(const std::string& e){return "{\"ok\":false,\"error\":\""+esc(e)+"\"}";}
// User-facing text carries the LSM name only: upstream runtime
// output quoted into an error is rebranded on the way out (the raw
// output stays in the logs for diagnosis).
std::string rebrand_display(std::string s){
 const std::pair<const char*,const char*> kMap[]={
  {"Reims vGPU","Linux Subsystem for macOS"},{"reims-vgpu","LSM"},
  {"ReimsGraphics","LSMGraphics"},{"reims-ctl","LSM runtime"},
  {"reims-util","LSM runtime"},{"reims","LSM"},{"Reims","LSM"}};
 for(auto&[from,to]:kMap){
   std::string::size_type p=0;
   while((p=s.find(from,p))!=std::string::npos){s.replace(p,std::string(from).size(),to);p+=std::string(to).size();}
 }
 return s;
}
std::string failure_detail(const std::string& out,int rc,const std::string& what){
 std::string detail=rebrand_display(out);
 while(!detail.empty()&&(detail.back()=='\n'||detail.back()=='\r'||detail.back()==' '))detail.pop_back();
 if(!detail.empty())return detail;
 return what+" exited with code "+std::to_string(rc)+" and produced no output. "+
        "Check that the LSM/QEMU runtime assets are installed in the current LSM root, then try again.";
}
std::string read_file(const fs::path& p){std::ifstream f(p,std::ios::binary);return std::string(std::istreambuf_iterator<char>(f),std::istreambuf_iterator<char>());}
std::string url_decode(const std::string& s){std::string o;for(size_t i=0;i<s.size();++i){if(s[i]=='%'&&i+2<s.size()&&std::isxdigit((unsigned char)s[i+1])&&std::isxdigit((unsigned char)s[i+2])){o+=static_cast<char>(std::stoi(s.substr(i+1,2),nullptr,16));i+=2;}else if(s[i]=='+')o+=' ';else o+=s[i];}return o;}
std::string query_get(const std::string& q,const std::string& key){
 for(size_t s=0;s<=q.size();){auto e=q.find('&',s);std::string part=q.substr(s,e==std::string::npos?std::string::npos:e-s);auto eq=part.find('=');
  if(eq!=std::string::npos&&part.substr(0,eq)==key)return url_decode(part.substr(eq+1));if(e==std::string::npos)break;s=e+1;}return {};
}
std::string json_string(const std::string& body,const std::string& key){
 std::string pat="\""+key+"\"";size_t p=body.find(pat);if(p==std::string::npos)return {};
 p=body.find(':',p+pat.size());if(p==std::string::npos)return {};++p;
 while(p<body.size()&&(body[p]==' '||body[p]=='\t'||body[p]=='\n'||body[p]=='\r'))++p;
 if(p>=body.size()||body[p]!='"')return {};std::string o;
 for(++p;p<body.size();++p){char c=body[p];if(c=='"')return o;
  if(c=='\\'&&p+1<body.size()){char n=body[++p];
   if(n=='n')o+='\n';else if(n=='t')o+='\t';else if(n=='r')o+='\r';
   else if(n=='u'&&p+4<body.size()){unsigned cp=0;bool ok=true;
     for(int i=1;i<=4;++i){char h=body[p+i];cp<<=4;
       if(h>='0'&&h<='9')cp+=h-'0';else if(h>='a'&&h<='f')cp+=h-'a'+10;
       else if(h>='A'&&h<='F')cp+=h-'A'+10;else ok=false;}
     p+=4;if(ok){if(cp<0x80)o+=static_cast<char>(cp);
       else if(cp<0x800){o+=static_cast<char>(0xC0|(cp>>6));o+=static_cast<char>(0x80|(cp&63));}
       else{o+=static_cast<char>(0xE0|(cp>>12));o+=static_cast<char>(0x80|((cp>>6)&63));o+=static_cast<char>(0x80|(cp&63));}}}
   else o+=n;}
  else o+=c;}
 return o;
}
bool json_bool(const std::string& body,const std::string& key,bool fallback){
 std::string pat="\""+key+"\"";size_t p=body.find(pat);if(p==std::string::npos)return fallback;
 p=body.find(':',p+pat.size());if(p==std::string::npos)return fallback;
 std::string rest=body.substr(p+1,16);
 if(rest.find("true")!=std::string::npos&&rest.find("true")<4)return true;
 if(rest.find("false")!=std::string::npos&&rest.find("false")<4)return false;
 return fallback;
}
long long json_ll(const std::string& body,const std::string& key,long long fallback){
 std::string pat="\""+key+"\"";size_t p=body.find(pat);if(p==std::string::npos)return fallback;
 p=body.find(':',p+pat.size());if(p==std::string::npos)return fallback;
 try{return std::stoll(body.substr(p+1));}catch(...){return fallback;}
}
bool send_all(int s,const std::string& d){size_t o=0;while(o<d.size()){ssize_t n=::send(s,d.data()+o,d.size()-o,MSG_NOSIGNAL);if(n<=0)return false;o+=static_cast<size_t>(n);}return true;}
std::string http_resp(int code,const std::string& body,const std::string& type="application/json; charset=utf-8"){
 std::ostringstream o;o<<"HTTP/1.1 "<<code<<" X\r\nContent-Length: "<<body.size()<<"\r\nContent-Type: "<<type
  <<"\r\nAccess-Control-Allow-Origin: http://127.0.0.1:"<<lsm::core::resolve_manager_port()<<"\r\nAccess-Control-Allow-Methods: GET, POST, OPTIONS\r\nAccess-Control-Allow-Headers: Content-Type\r\nConnection: close\r\n\r\n"<<body;return o.str();
}
bool has_cmd(const char* n){const char*p=std::getenv("PATH");if(!p)return false;std::string s=p;size_t b=0;while(b<=s.size()){auto e=s.find(':',b);std::string d=s.substr(b,e==std::string::npos?std::string::npos:e-b);if(d.empty())d=".";if(::access((d+"/"+n).c_str(),X_OK)==0)return true;if(e==std::string::npos)break;b=e+1;}return false;}
int run_argv(const std::vector<std::string>& argv,std::string* out=nullptr){
 int pipefd[2]={-1,-1};if(out&&::pipe(pipefd)!=0)return 127;
 pid_t pid=::fork();if(pid<0)return 127;
 if(pid==0){if(out){::dup2(pipefd[1],STDOUT_FILENO);::dup2(pipefd[1],STDERR_FILENO);::close(pipefd[0]);::close(pipefd[1]);}
  std::vector<char*> a;for(auto&s:argv)a.push_back(const_cast<char*>(s.c_str()));a.push_back(nullptr);::execvp(a[0],a.data());::_exit(127);}
 if(out){::close(pipefd[1]);char buf[4096];ssize_t n;out->clear();while((n=::read(pipefd[0],buf,sizeof(buf)))>0)out->append(buf,static_cast<size_t>(n));::close(pipefd[0]);}
 int st=0;::waitpid(pid,&st,0);return WIFEXITED(st)?WEXITSTATUS(st):1;
}
void spawn_detached(const std::vector<std::string>& argv){
 pid_t pid=::fork();if(pid!=0)return;::setsid();pid_t p2=::fork();if(p2!=0)_exit(0);
 std::vector<char*> a;for(auto&s:argv)a.push_back(const_cast<char*>(s.c_str()));a.push_back(nullptr);::execvp(a[0],a.data());::_exit(127);
}
fs::path exe_dir(){char buf[4096]{};ssize_t n=::readlink("/proc/self/exe",buf,sizeof(buf)-1);if(n<=0)return fs::current_path();return fs::path(std::string(buf,static_cast<size_t>(n))).parent_path();}
std::string find_ui_dir(const std::string& root){
 std::vector<fs::path> c;
 if(const char*e=(std::getenv("LSM_MANAGER_DIR")?std::getenv("LSM_MANAGER_DIR"):std::getenv("WSM_MANAGER_DIR"));e&&*e)c.emplace_back(e);
 c.push_back(fs::path(root)/"ui");c.push_back(fs::path(root)/"share"/"lsm"/"manager");
 c.push_back(exe_dir()/".."/"share"/"lsm"/"manager");c.push_back(exe_dir()/".."/".."/"src"/"lsm-manager");
 c.push_back(fs::current_path()/"src"/"lsm-manager");c.push_back(fs::path(root)/"src"/"lsm-manager");
 for(auto&p:c){std::error_code ec;auto n=fs::weakly_canonical(p,ec);if(fs::exists(n/"index.html"))return n.string();}
 return (fs::path(root)/"ui").string();
}
std::string vm_state_name(lsm::core::VmState s){
 using namespace lsm::core;switch(s){case VmState::NotInstalled:return "not_installed";case VmState::Stopped:return "stopped";
 case VmState::Starting:return "starting";case VmState::Booting:return "booting";case VmState::WaitingForGuest:return "waiting_for_guest";
 case VmState::Ready:return "ready";case VmState::Paused:return "paused";case VmState::Stopping:return "stopping";case VmState::Crashed:return "crashed";}return "stopped";
}
struct Settings{
 uint32_t cpus=6,ram_mb=8192;std::string ui_scale="auto";bool idle_shutdown=false,auto_start=false;
 std::string display_mode="window"; // window=rootless apps, desktop=full macOS desktop
 std::string rootless_backend="auto"; // auto, x11, wayland (native)
 std::string rootless_scale="auto"; // auto (host monitor DPI) or manual multiplier
 std::string guest_performance="balanced"; // off, balanced, performance (guest visual effects)
 bool cpu_pinning=true; // pin QEMU vCPU threads to host cores (rootless FPS)
 std::string current_vm; // imported VM chosen in setup; empty = env/default
 std::vector<std::string> preserved_lines; // unknown keys/comments from newer/older versions
};
struct InstallJob{
 std::mutex mu;int job=0;bool running=false,done=false,ok=false,opens=true;int percent=0;std::string stage,file,error;
 std::vector<lsm::runtime::AppBundleInfo> apps;
};
struct ExportJob{
 std::mutex mu;bool active=false,running=false,failed=false,ready=false;
 int64_t started=0;std::string title,detail,error,vm_name,dest_dir;
};
struct ImportJob{
 std::mutex mu;bool active=false,running=false,failed=false,ready=false,resumable=false;
 int stage_index=1;int64_t started=0,stage_started=0;
 std::string state="idle",stage="preflight",title,detail,error,vm_name,dest_dir,source_kind;
};
struct Daemon{
 std::string root,ui_dir;
 lsm::core::VmManager vm;lsm::core::VmConfig cfg;
 lsm::runtime::Provisioner provisioner;lsm::runtime::Updater updater;lsm::runtime::AppRegistry apps;
 lsm::compositor::RootlessCompositor compositor;lsm::services::ClipboardBridge clipboard;lsm::services::WasapiAudioBridge audio;
 lsm::runtime::GuestBridge bridge;std::unique_ptr<lsm::runtime::WebDavServer> webdav;
 Settings settings;InstallJob install;ImportJob import_job;std::thread import_thread;ExportJob export_job;std::thread export_thread;
 std::atomic<int> next_job{1};
 std::mutex mu;
 // USB passthrough: persistent selection (key -> display name),
 // devices currently added to the running QEMU (key -> qid), the
 // last attach error per key, and per-key retry backoff so a device
 // that cannot be claimed is not retried (and re-claimed from the
 // host) every tick.
 std::map<std::string,std::string> usb_selected;
 std::map<std::string,std::string> usb_attached;
 std::map<std::string,std::string> usb_errors;
 std::map<std::string,std::chrono::steady_clock::time_point> usb_retry_after;
 std::mutex usb_mu;
 std::mutex compositor_mu; // serializes ensure_compositor (tick vs HTTP)
 std::atomic<int64_t> last_sim_tune_ms_{0};
 std::chrono::steady_clock::time_point last_window_seen=std::chrono::steady_clock::now();
 explicit Daemon(std::string r):root(std::move(r)),ui_dir(find_ui_dir(root)),provisioner(root),updater(root),bridge(compositor,clipboard,audio){
   load_settings();build_cfg();load_usb_selection();
 }
 fs::path config_dir()const{return fs::path(root)/"runtime"/"config";}
 void load_settings(){
   settings.preserved_lines.clear();
   std::ifstream f(config_dir()/"linux-settings.txt");std::string line;
   while(std::getline(f,line)){
     auto eq=line.find('=');
     if(eq==std::string::npos){if(!line.empty())settings.preserved_lines.push_back(line);continue;}
     std::string k=line.substr(0,eq),v=line.substr(eq+1);
     bool known=true;
     try{if(k=="cpus")settings.cpus=std::stoul(v);else if(k=="ram_mb")settings.ram_mb=std::stoul(v);
     else if(k=="ui_scale")settings.ui_scale=v;else if(k=="idle_shutdown")settings.idle_shutdown=(v=="on");
     else if(k=="auto_start")settings.auto_start=(v=="on");
     else if(k=="display_mode"&&(v=="window"||v=="desktop"))settings.display_mode=v;
     else if(k=="rootless_backend"&&(v=="auto"||v=="x11"||v=="wayland"))settings.rootless_backend=v;
     else if(k=="rootless_scale"&&(v=="auto"||(std::atof(v.c_str())>=0.5&&std::atof(v.c_str())<=3)))settings.rootless_scale=v;
     else if(k=="current_vm")settings.current_vm=v;
     else if(k=="guest_performance"&&(v=="off"||v=="balanced"||v=="performance"))settings.guest_performance=v;
     else if(k=="cpu_pinning"&&(v=="on"||v=="off"))settings.cpu_pinning=(v=="on");
     else if(k=="settings_version"){}
     else known=false;}catch(...){known=false;}
     // Reinstall/update and format migration must not discard settings
     // this build does not understand.
     if(!known)settings.preserved_lines.push_back(line);
   }
 }
 void save_settings(){
   std::error_code ec;fs::create_directories(config_dir(),ec);
   fs::path file=config_dir()/"linux-settings.txt";
   // One-time backup when migrating a pre-versioned settings file.
   if(fs::exists(file,ec)){
     std::ifstream in(file);std::string all((std::istreambuf_iterator<char>(in)),std::istreambuf_iterator<char>());
     fs::path backup=config_dir()/"linux-settings.txt.bak-before-v1";
     if(all.find("settings_version=")==std::string::npos&&!fs::exists(backup,ec))
       fs::copy_file(file,backup,ec);
   }
   fs::path tmp=file;tmp+=".tmp-lsm";
   {std::ofstream f(tmp,std::ios::trunc);if(!f)return;
    f<<"settings_version=1\ncpus="<<settings.cpus<<"\nram_mb="<<settings.ram_mb<<"\nui_scale="<<settings.ui_scale
     <<"\nidle_shutdown="<<(settings.idle_shutdown?"on":"off")<<"\nauto_start="<<(settings.auto_start?"on":"off")
     <<"\ndisplay_mode="<<settings.display_mode
     <<"\nrootless_backend="<<settings.rootless_backend
     <<"\nrootless_scale="<<settings.rootless_scale
     <<"\ncurrent_vm="<<settings.current_vm
     <<"\nguest_performance="<<settings.guest_performance
     <<"\ncpu_pinning="<<(settings.cpu_pinning?"on":"off")<<"\n";
    for(auto&line:settings.preserved_lines)f<<line<<"\n";
    f.close();if(!f){fs::remove(tmp,ec);return;}}
   fs::rename(tmp,file,ec);
   if(ec){fs::remove(tmp,ec);}
 }
 void build_cfg(){
   cfg=lsm::core::VmConfig{};cfg.vcpus=settings.cpus;cfg.ram_mb=settings.ram_mb;
   cfg.name=(!settings.current_vm.empty()&&settings.current_vm.size()<=63&&
     settings.current_vm.front()!='-'&&settings.current_vm.front()!='.'&&
     settings.current_vm.find("..")==std::string::npos&&
     settings.current_vm.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")==std::string::npos)
     ?settings.current_vm:lsm::core::resolve_vm_name();
   provisioner.set_vm_name(cfg.name);cfg.ssh_forward_port=lsm::core::resolve_ssh_port();cfg.agent_port=lsm::core::resolve_agent_port();
   {std::string vd=(fs::path(root)/"runtime"/"reims-ctl"/"vms"/cfg.name).string();cfg.ovmf_code_path=vd+"/OVMF_CODE.fd";cfg.ovmf_vars_path=vd+"/OVMF_VARS.fd";
    cfg.opencore_disk=vd+"/opencore.qcow2";cfg.system_disk=vd+"/disk.qcow2";cfg.qmp_socket=vd+"/qmp.sock";
    cfg.qemu_binary=root+"/runtime/reims-ctl/qemu/current/bin/qemu-system-x86_64";
    cfg.reims_rom_path=root+"/runtime/reims-ctl/prebuilt/ReimsGraphics-4da5fbb5f7090a4f.rom";
    {std::error_code ec;fs::path prebuilt=fs::path(root)/"runtime"/"reims-ctl"/"prebuilt";
     std::vector<std::string> roms;
     if(fs::is_directory(prebuilt,ec)){
       for(auto& e:fs::directory_iterator(prebuilt,ec)){
         std::string fn=e.path().filename().string();
         if(fn.rfind("ReimsGraphics-",0)==0&&e.path().extension()==".rom")roms.push_back(e.path().string());
       }
     }
     std::sort(roms.begin(),roms.end());
     if(!roms.empty())cfg.reims_rom_path=roms.front();}
    cfg.shared_dir=root+"/fs";cfg.log_dir=root+"/logs";}
   auto env=[&](const char* k,std::string& dst){const char*v=std::getenv(k);if(v&&*v)dst=v;};
   env("LSM_QEMU_BINARY",cfg.qemu_binary);env("LSM_SYSTEM_DISK",cfg.system_disk);env("LSM_OPENCORE_DISK",cfg.opencore_disk);
   env("LSM_OVMF_CODE",cfg.ovmf_code_path);env("LSM_OVMF_VARS",cfg.ovmf_vars_path);env("LSM_QMP_SOCKET",cfg.qmp_socket);
   env("LSM_DISPLAY",cfg.display_backend);env("LSM_AUDIO",cfg.audio_backend);
   if(const char*v=(std::getenv("LSM_GPU")?std::getenv("LSM_GPU"):(std::getenv("LSM_REIMS_VGPU")?std::getenv("LSM_REIMS_VGPU"):std::getenv("WSM_REIMS_VGPU"))))cfg.enable_reims_vgpu=std::string(v)!="0";
   if(const char*v=(std::getenv("LSM_HEADLESS")?std::getenv("LSM_HEADLESS"):std::getenv("WSM_HEADLESS")))cfg.headless=std::string(v)!="0";
   // Standard QEMU from PATH when the bundled custom QEMU is absent.
   if(!fs::exists(cfg.qemu_binary)&&has_cmd("qemu-system-x86_64"))cfg.qemu_binary="qemu-system-x86_64";
 }
 // ---- USB passthrough (see usb_devices_linux.hpp) ----
 fs::path usb_selection_file()const{return config_dir()/"usb-passthrough.txt";}
 void load_usb_selection(){
   usb_selected=lsm::runtime::usb_selection_parse(read_file(usb_selection_file()));
 }
 void save_usb_selection_locked(){
   std::error_code ec;fs::create_directories(config_dir(),ec);
   fs::path file=usb_selection_file();fs::path tmp=file;tmp+=".tmp-lsm";
   {std::ofstream f(tmp,std::ios::trunc);if(!f)return;
    f<<lsm::runtime::usb_selection_serialize(usb_selected);f.close();if(!f){fs::remove(tmp,ec);return;}}
   fs::rename(tmp,file,ec);if(ec)fs::remove(tmp,ec);
 }
 bool usb_qmp(const std::string& cmd,std::string& resp){
   build_cfg();
   lsm::core::QmpUnixClient qmp(cfg.qmp_socket);
   return qmp.execute(cmd,resp,5000);
 }
 bool usb_vm_running(){
   std::string resp;
   return usb_qmp("{\"execute\":\"query-status\"}",resp);
 }
 // Reconcile usb_attached with the running QEMU (lsmd may have been
 // restarted while the guest kept the device). HMP "info usb" lists
 // each usb-host device with its id.
 void usb_reconcile_locked(){
   std::string resp;
   if(!usb_qmp("{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"info usb\"}}",resp)){
     usb_attached.clear();return;
   }
   std::map<std::string,std::string> now;
   for(auto&[key,name]:usb_selected){
     (void)name;std::string qid=lsm::runtime::usb_qid_for_key(key);
     if(resp.find(qid)!=std::string::npos)now[key]=qid;
   }
   usb_attached=now;
 }
 bool usb_attach_device_locked(const lsm::runtime::UsbHostDevice& d,std::string& err){
   if(usb_attached.count(d.key))return true;
   if(!d.writable){
     err="No permission to open this USB device. Use 'Allow USB access' in LSM Manager "
         "(or run: lsm usb grant-permission), then reconnect the device.";
     usb_errors[d.key]=err;return false;
   }
   std::string cmd="{\"execute\":\"device_add\",\"arguments\":{\"driver\":\"usb-host\","
     "\"bus\":\"xhci.0\",\"id\":\""+d.qid+"\",\"hostbus\":"+std::to_string(d.bus)+
     ",\"hostaddr\":"+std::to_string(d.address)+
     ",\"vendorid\":"+std::to_string(d.vendor)+
     ",\"productid\":"+std::to_string(d.product)+"}}";
   std::string resp;
   if(usb_qmp(cmd,resp)){
     // device_add also succeeds when libusb cannot claim the device
     // (QEMU then waits as a dummy device; measured on Arch with a
     // root-owned /dev/bus/usb node). A real claim detaches the host
     // kernel driver, so verify that before reporting success.
     std::this_thread::sleep_for(std::chrono::milliseconds(300));
     if(lsm::runtime::usb_host_driver_bound(d.sysfs_name)){
       std::string ignored;
       usb_qmp("{\"execute\":\"device_del\",\"arguments\":{\"id\":\""+d.qid+"\"}}",ignored);
       err="QEMU could not claim the device (the Linux driver is still bound). "
           "This is usually permission: use 'Allow USB access' in LSM Manager "
           "(or: lsm usb grant-permission), then reconnect the device.";
       usb_errors[d.key]=err;return false;
     }
     usb_attached[d.key]=d.qid;usb_errors.erase(d.key);
     daemon_log("usb: attached "+d.key+" ("+d.name+") to macOS");
     return true;
   }
   err=resp.empty()?"macOS/QEMU is not running":resp;
   if(err.find("permission")!=std::string::npos||err.find("Permission")!=std::string::npos||
      err.find("LIBUSB_ERROR_ACCESS")!=std::string::npos)
     err+=" — use 'Allow USB access' in LSM Manager (or: lsm usb grant-permission), then reconnect the device.";
   usb_errors[d.key]=err;
   return false;
 }
 bool usb_detach_key_locked(const std::string& key,std::string& err){
   auto it=usb_attached.find(key);
   if(it==usb_attached.end())return true;
   std::string resp;
   bool ok=usb_qmp("{\"execute\":\"device_del\",\"arguments\":{\"id\":\""+it->second+"\"}}",resp);
   // Device already gone from QEMU (unplugged, VM restarted) is the
   // desired end state, not an error worth keeping the selection for.
   if(ok||resp.find("not found")!=std::string::npos||resp.empty()){
     usb_attached.erase(it);usb_errors.erase(key);
     daemon_log("usb: detached "+key+" from macOS");
     return true;
   }
   err=resp;return false;
 }
 // Periodic: attach selected devices that are present (VM start,
 // replug), clean up after unplug. Never touches unselected devices.
 void usb_tick(){
   std::lock_guard<std::mutex> lk(usb_mu);
   if(usb_selected.empty())return;
   if(!usb_vm_running()){usb_attached.clear();return;}
   usb_reconcile_locked();
   auto devices=lsm::runtime::enumerate_usb_devices();
   auto now=std::chrono::steady_clock::now();
   for(auto&[key,name]:usb_selected){
     (void)name;
     const lsm::runtime::UsbHostDevice* found=nullptr;
     for(auto&d:devices)if(d.key==key){found=&d;break;}
     if(!found){
       if(usb_attached.count(key)){std::string err;usb_detach_key_locked(key,err);}
       continue;
     }
     if(usb_attached.count(key))continue;
     auto retry=usb_retry_after.find(key);
     if(retry!=usb_retry_after.end()&&now<retry->second)continue;
     std::string err;
     if(!usb_attach_device_locked(*found,err))
       usb_retry_after[key]=now+std::chrono::seconds(30);
   }
 }
 std::string usb_devices_json(){
   std::lock_guard<std::mutex> lk(usb_mu);
   bool running=usb_vm_running();
   if(running)usb_reconcile_locked();else usb_attached.clear();
   auto devices=lsm::runtime::enumerate_usb_devices();
   std::ostringstream o;
   o<<"{\"ok\":true,\"vm_running\":"<<(running?"true":"false")<<",\"devices\":[";
   bool first=true;bool any_unwritable_selected=false;
   for(auto&d:devices){
     bool selected=usb_selected.count(d.key)!=0;
     if(selected&&!d.writable)any_unwritable_selected=true;
     if(!first)o<<',';first=false;
     o<<"{\"bus\":"<<d.bus<<",\"address\":"<<d.address
      <<",\"vendor\":"<<d.vendor<<",\"product\":"<<d.product
      <<",\"kind\":\""<<esc(d.kind)<<"\""
      <<",\"name\":\""<<esc(d.name)<<"\",\"manufacturer\":\""<<esc(d.manufacturer)<<"\""
      <<",\"serial\":\""<<esc(d.serial)<<"\",\"speed\":\""<<esc(d.speed)<<"\""
      <<",\"port\":\""<<esc(d.sysfs_name)<<"\",\"key\":\""<<esc(d.key)<<"\""
      <<",\"writable\":"<<(d.writable?"true":"false")
      <<",\"selected\":"<<(selected?"true":"false")
      <<",\"attached\":"<<(usb_attached.count(d.key)?"true":"false");
     auto e=usb_errors.find(d.key);
     if(e!=usb_errors.end())o<<",\"error\":\""<<esc(e->second)<<"\"";
     o<<"}";
   }
   // Selected devices that are not plugged in right now stay visible
   // so the user can see (and remove) the remembered selection.
   for(auto&[key,name]:usb_selected){
     bool present=false;for(auto&d:devices)if(d.key==key)present=true;
     if(present)continue;
     if(!first)o<<',';first=false;
     unsigned v=lsm::runtime::usb_parse_hex(key.substr(0,4));
     unsigned p=lsm::runtime::usb_parse_hex(key.substr(5,4));
     o<<"{\"bus\":0,\"address\":0,\"vendor\":"<<v<<",\"product\":"<<p
      <<",\"kind\":\"other\",\"name\":\""<<esc(name)<<"\",\"manufacturer\":\"\""
      <<",\"serial\":\"\",\"speed\":\"\",\"port\":\"\",\"key\":\""<<esc(key)<<"\""
      <<",\"writable\":false,\"selected\":true,\"attached\":false,\"present\":false}";
   }
   o<<"],\"permission_needed\":"<<(any_unwritable_selected?"true":"false")<<"}";
   return o.str();
 }
 // Resolve an attach/detach request body to a device: the persistent
 // key, "vvvv:pppp", "bus:address", or the legacy
 // "<bus> <address> <product> [vendor]" form.
 bool usb_resolve(const std::string& body,lsm::runtime::UsbHostDevice& out,std::string& err){
   std::string want=lsm::runtime::usb_trim(body);
   auto devices=lsm::runtime::enumerate_usb_devices();
   for(auto&d:devices)if(d.key==want){out=d;return true;}
   // Selected-but-absent device (detach): synthesize from the key.
   if(usb_selected.count(want)){
     out=lsm::runtime::UsbHostDevice{};
     out.vendor=lsm::runtime::usb_parse_hex(want.substr(0,4));
     out.product=lsm::runtime::usb_parse_hex(want.substr(5,4));
     out.key=want;out.qid=lsm::runtime::usb_qid_for_key(want);
     out.name=usb_selected[want];return true;
   }
   std::vector<const lsm::runtime::UsbHostDevice*> matches;
   for(auto&d:devices){
     std::string vp=lsm::runtime::usb_hex4(d.vendor)+":"+lsm::runtime::usb_hex4(d.product);
     std::string ba=std::to_string(d.bus)+":"+std::to_string(d.address);
     if(want==vp||want==ba)matches.push_back(&d);
   }
   if(matches.size()==1){out=*matches[0];return true;}
   if(matches.size()>1){err="More than one USB device matches '"+want+"'; use the full key from 'lsm usb list'.";return false;}
   unsigned bus=0,addr=0,product=0,vendor=0;std::istringstream in(want);
   if(in>>bus>>addr>>product){
     if(!(in>>vendor))vendor=0x05ac;
     for(auto&d:devices)
       if(d.bus==bus&&d.address==addr&&d.product==product&&d.vendor==vendor){out=d;return true;}
   }
   err="USB device not found: "+want+" (see 'lsm usb list')";
   return false;
 }
 std::string usb_attach(const std::string& body,int& code){
   std::lock_guard<std::mutex> lk(usb_mu);
   lsm::runtime::UsbHostDevice d;std::string err;
   if(!usb_resolve(body,d,err)){code=404;return err_json(err);}
   if(d.bus==0){code=409;return err_json("That USB device is not plugged in right now.");}
   std::string name=d.manufacturer.empty()?d.name:(d.name.empty()?d.manufacturer:d.manufacturer+" "+d.name);
   usb_selected[d.key]=name;save_usb_selection_locked();
   usb_retry_after.erase(d.key);
   if(!usb_vm_running())
     return ok_json(true,",\"selected\":true,\"attached\":false,\"pending\":true,"
       "\"message\":\"Selected. It will be connected to macOS when the VM starts.\"");
   usb_reconcile_locked();
   if(usb_attach_device_locked(d,err))
     return ok_json(true,",\"selected\":true,\"attached\":true");
   code=409;
   return err_json("Selected, but connecting now failed: "+err+
     " LSM will keep retrying while macOS is running.");
 }
 std::string usb_detach(const std::string& body,int& code){
   std::lock_guard<std::mutex> lk(usb_mu);
   lsm::runtime::UsbHostDevice d;std::string err;
   if(!usb_resolve(body,d,err)){code=404;return err_json(err);}
   usb_selected.erase(d.key);save_usb_selection_locked();
   usb_retry_after.erase(d.key);usb_errors.erase(d.key);
   if(usb_vm_running())usb_reconcile_locked();
   if(!usb_detach_key_locked(d.key,err)){code=409;return err_json("USB disconnect failed: "+err);}
   return ok_json(true,",\"selected\":false,\"attached\":false");
 }
 // Install udev rules for the selected devices via pkexec (one GUI
 // password prompt; never silent). The rule grants the seat user an
 // ACL on exactly the selected vendor:product pairs.
 std::string usb_grant_permission(int& code){
   std::string rules;
   {std::lock_guard<std::mutex> lk(usb_mu);
    if(usb_selected.empty()){code=409;return err_json("Select a USB device first, then allow access for it.");}
    rules=lsm::runtime::usb_udev_rules(usb_selected);}
   if(!has_cmd("pkexec")){code=409;return err_json(
     "pkexec is not available. Run 'lsm usb grant-permission' in a terminal instead.");}
   std::error_code ec;fs::create_directories(config_dir(),ec);
   fs::path staged=config_dir()/"70-lsm-usb-passthrough.rules";
   {std::ofstream f(staged,std::ios::trunc);f<<rules;if(!f){code=500;return err_json("Could not stage the udev rule.");}}
   std::string script="install -m 0644 \"$1\" /etc/udev/rules.d/70-lsm-usb-passthrough.rules && "
     "udevadm control --reload-rules && udevadm trigger --subsystem-match=usb --action=change";
   std::string out;
   int rc=run_argv({"pkexec","/bin/sh","-c",script,"lsm-usb",staged.string()},&out);
   if(rc!=0){code=409;return err_json("Installing the USB permission rule failed or was cancelled: "+out);}
   daemon_log("usb: udev permission rule installed for selected devices");
   return ok_json(true,",\"message\":\"USB access allowed for the selected devices. "
     "If a device still cannot connect, unplug and replug it.\"");
 }
 bool vm_exists()const{return fs::exists(cfg.system_disk);}
 std::string webdav_token(){
   fs::path p=config_dir()/"webdav-token.txt";std::string t=read_file(p);
   while(!t.empty()&&(t.back()=='\n'||t.back()=='\r'||t.back()==' '))t.pop_back();
   if(t.size()>=16)return t;
   std::random_device rd;std::ostringstream o;for(int i=0;i<4;++i)o<<std::hex<<rd();t=o.str();
   std::error_code ec;fs::create_directories(config_dir(),ec);std::ofstream f(p,std::ios::trunc);f<<t<<"\n";::chmod(p.c_str(),0600);return t;
 }
 void daemon_log(const std::string& line){
   std::error_code ec;fs::create_directories(fs::path(root)/"logs",ec);
   std::ofstream f(fs::path(root)/"logs"/"lsmd.log",std::ios::app);
   if(f)f<<line<<"\n";
   std::cerr<<"[lsmd] "<<line<<"\n";
 }
 void recover_graphical_env(){
   // lsmd is often detached from the graphical session (no DISPLAY), which
   // used to leave the rootless compositor unstarted forever: guest frames
   // arrived but no Linux window was ever created.
   std::string runtime="/run/user/"+std::to_string(::getuid());
   std::error_code ec;
   if(!fs::exists(runtime,ec))return;
   if(!std::getenv("XDG_RUNTIME_DIR"))::setenv("XDG_RUNTIME_DIR",runtime.c_str(),1);
   if(!std::getenv("DBUS_SESSION_BUS_ADDRESS"))
     ::setenv("DBUS_SESSION_BUS_ADDRESS",("unix:path="+runtime+"/bus").c_str(),1);
   if(!std::getenv("DISPLAY")&&fs::exists("/tmp/.X11-unix/X0",ec))
     ::setenv("DISPLAY",":0",1);
   if(!std::getenv("WAYLAND_DISPLAY")){
     for(auto& e:fs::directory_iterator(runtime,ec)){
       std::string n=e.path().filename().string();
       if(n.rfind("wayland-",0)==0&&n.find(".lock")==std::string::npos){
         ::setenv("WAYLAND_DISPLAY",n.c_str(),1);break;}
     }
   }
   if(!std::getenv("XAUTHORITY")){
     fs::path newest;fs::file_time_type newest_time{};
     for(auto& e:fs::directory_iterator(runtime,ec)){
       std::string n=e.path().filename().string();
       if(n.rfind("xauth_",0)!=0)continue;
       auto t=fs::last_write_time(e.path(),ec);
       if(!ec&&(newest.empty()||t>newest_time)){newest=e.path();newest_time=t;}
       ec.clear();
     }
     if(!newest.empty())::setenv("XAUTHORITY",newest.string().c_str(),1);
   }
 }
 bool ensure_compositor(){
   if(settings.display_mode!="window"){
     // Desktop mode: rootless windows must not be shown, and the
     // compositor must not be (re)started behind the desktop.
     compositor.set_windows_visible(false);
     return false;
   }
   compositor.set_windows_visible(true);
   // The daemon tick and HTTP handlers both call this; concurrent
   // stop/start raced on the compositor pump thread assignment and
   // terminated the daemon on backend switch.
   std::lock_guard<std::mutex> compositor_lk(compositor_mu);
   recover_graphical_env();
   compositor.set_backend_pref(settings.rootless_backend);
   compositor.set_scale_pref(settings.rootless_scale);
   if(compositor.is_running()){
     if(compositor.started_pref()==settings.rootless_backend){compositor.refresh_windows();return true;}
     // Backend switch applies immediately: host windows are recreated on
     // the new backend from the tracked guest windows; the VM is untouched.
     daemon_log("compositor: switching rootless backend to "+settings.rootless_backend);
     compositor.stop();
   }
   bool want_wayland=settings.rootless_backend=="wayland"||
     (settings.rootless_backend=="auto"&&std::getenv("WAYLAND_DISPLAY")&&
      *std::getenv("WAYLAND_DISPLAY"));
   if(!want_wayland&&!std::getenv("DISPLAY")){
     daemon_log("compositor: no DISPLAY/Xwayland found; rootless windows cannot be shown yet");
     return false;
   }
   if(want_wayland&&!std::getenv("WAYLAND_DISPLAY")&&!std::getenv("DISPLAY")){
     daemon_log("compositor: no Wayland or X11 display found; rootless windows cannot be shown yet");
     return false;
   }
   lsm::compositor::InputCallbacks cb;
   cb.on_key=[this](const lsm::proto::InputKeyEvent& e){bridge.send_frame(lsm::proto::Channel::Window,lsm::proto::MsgType::InputKey,&e,sizeof(e));};
   cb.on_mouse_move=[this](const lsm::proto::InputMouseMoveEvent& e){bridge.send_frame(lsm::proto::Channel::Window,lsm::proto::MsgType::InputMouseMove,&e,sizeof(e));};
   cb.on_mouse_button=[this](const lsm::proto::InputMouseButtonEvent& e){bridge.send_frame(lsm::proto::Channel::Window,lsm::proto::MsgType::InputMouseButton,&e,sizeof(e));};
   cb.on_scroll=[this](const lsm::proto::InputScrollEvent& e){bridge.send_frame(lsm::proto::Channel::Window,lsm::proto::MsgType::InputScroll,&e,sizeof(e));};
   cb.on_window_action=[this](const lsm::proto::WindowActionEvent& e){bridge.send_frame(lsm::proto::Channel::Window,lsm::proto::MsgType::WindowAction,&e,sizeof(e));};
   cb.on_focus_lost=[this](uint64_t){};
   cb.on_input_text=[this](uint64_t,const std::string& text){
     bridge.send_frame(lsm::proto::Channel::Window,lsm::proto::MsgType::InputText,
                       text.data(),static_cast<uint32_t>(text.size()));};
   std::string err;
   if(!compositor.start(cb,err)){
     daemon_log("compositor start failed: "+err);
     return false;
   }
   daemon_log("compositor started: backend="+compositor.active_backend()+
     " pref="+settings.rootless_backend+
     (compositor.backend_note().empty()?"":" ("+compositor.backend_note()+")"));
   return true;
 }
 void start_services(){
   std::error_code ec;fs::create_directories(fs::path(root)/"logs",ec);fs::create_directories(fs::path(root)/"fs"/"Applications",ec);
   apps.load();
   std::string err;
   compositor.set_windows_visible(settings.display_mode=="window");
   ensure_compositor();
   clipboard.start([this](const std::string& text){bridge.send_frame(lsm::proto::Channel::Clipboard,lsm::proto::MsgType::ClipboardData,text.data(),static_cast<uint32_t>(text.size()));});
   audio.initialize(48000,2);
   bridge.set_on_window_bundle([this](const std::string& bundle){
     if(bundle=="com.apple.iphonesimulator")trigger_sim_tune_async();
   });
   bridge.start("127.0.0.1",cfg.agent_port);
   webdav=std::make_unique<lsm::runtime::WebDavServer>(lsm::core::resolve_webdav_port(),webdav_token());
   if(fs::exists(config_dir()/"share-off"))webdav->set_enabled(false);
   if(!webdav->start(err))std::cerr<<"[lsmd] webdav: "<<err<<"\n";
 }
 std::string apps_json(){
   std::lock_guard<std::mutex> lk(mu);apps.load();return apps.to_json();
 }
 std::string apps_status_json(){
   std::lock_guard<std::mutex> lk(mu);apps.load();
   std::string last;int icons=0;
   for(auto&app:apps.list()){
     if(app.last_synced_at>last)last=app.last_synced_at;
     if(!app.icon_path.empty()&&fs::exists(app.icon_path))++icons;
   }
   std::ostringstream o;
   o<<"{\"ok\":true,\"count\":"<<apps.list().size()
    <<",\"icon_count\":"<<icons
    <<",\"last_synced_at\":\""<<esc(last)<<"\""
    <<",\"guest_connected\":"<<(bridge.is_connected()?"true":"false")
    <<",\"cache_available\":"<<(apps.list().empty()?"false":"true")<<"}";
   return o.str();
 }
 std::string icon_png(const std::string& id){
   lsm::runtime::AppBundleInfo info;bool found=false;
   {std::lock_guard<std::mutex> lk(mu);apps.load();found=apps.find(id,info);}
   fs::path out=fs::path(apps.icon_cache_dir())/(id+".png");
   if(found&&!info.icon_path.empty()&&fs::exists(info.icon_path)){
     if(fs::path(info.icon_path).extension()==".png")return read_file(info.icon_path);
     if(!fs::exists(out))lsm::runtime::convert_icns_to_ico(info.icon_path,out.string());
   }
   return read_file(out);
 }
 bool add_hostfwds(){
   build_cfg();
   lsm::core::QmpUnixClient qmp(cfg.qmp_socket);std::string resp;
   if(!qmp.execute("{\"execute\":\"query-status\"}",resp,1500))return false;
   // reims-ctl only forwards SSH when configured at create/set time and has
   // no guest-agent forward option. Add both loopback forwards to the
   // running user-netdev through QMP; duplicates are harmless errors.
   // Measured 2026-12-06: vm/start without this left the agent unreachable
   // (only SSH forwarded) until a manual hostfwd_add.
   auto hostfwd=[&](int host_port,int guest_port){
     std::string cmd="{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"hostfwd_add net0 tcp:127.0.0.1:"
       +std::to_string(host_port)+"-:"+std::to_string(guest_port)+"\"}}";
     qmp.execute(cmd,resp,1500);
   };
   hostfwd(cfg.ssh_forward_port,22);
   hostfwd(cfg.agent_port,4445);
   return true;
 }
 bool ensure_hostfwds(int seconds=20){
   for(int i=0;i<seconds;++i){
     if(add_hostfwds())return true;
     std::this_thread::sleep_for(std::chrono::seconds(1));
   }
   return add_hostfwds();
 }
 void wake_vm_best_effort(){
   build_cfg();
   lsm::core::QmpUnixClient qmp(cfg.qmp_socket);std::string resp;
   qmp.execute("{\"execute\":\"cont\"}",resp,1500);
   qmp.execute("{\"execute\":\"system_wakeup\"}",resp,1500);
   add_hostfwds();
 }
 bool stop_current_vm(int timeout_s=100){
   build_cfg();
   compositor.clear_windows();
   bool reims_running=show_running(vm_show(cfg.name));
   if(reims_running){
     std::string out;
     provisioner.reims("stop "+cfg.name,&out);
     if(!wait_vm_stopped(cfg.name,timeout_s)){
       provisioner.reims("stop "+cfg.name+" --force",&out);
       if(!wait_vm_stopped(cfg.name,30))return false;
     }
   }
   // QEMU started directly by this daemon (fallback path) is not known
   // to reims-ctl; stop it through VmManager as well.
   if(vm.status().pid!=0&&!vm.stop_graceful(15000))return false;
   compositor.clear_windows();
   return true;
 }
 std::string find_guest_agent_script(const std::string& name) const {
   std::vector<fs::path> cand;
   char exe[4096]{}; ssize_t n=::readlink("/proc/self/exe",exe,sizeof(exe)-1);
   if(n>0){
     fs::path bin=fs::path(std::string(exe,static_cast<size_t>(n))).parent_path();
     cand.push_back(bin/".."/"share"/"lsm"/"guest"/name);
     cand.push_back(bin/".."/".."/"src"/"lsm-guest"/"agent"/name);
   }
   cand.push_back(fs::path(root)/"share"/"lsm"/"guest"/name);
   if(const char* h=std::getenv("HOME");h&&*h)
     cand.push_back(fs::path(h)/".local"/"share"/"lsm"/"guest"/name);
   cand.push_back(fs::path(root)/"src"/"lsm-guest"/"agent"/name);
   cand.push_back(fs::current_path()/"src"/"lsm-guest"/"agent"/name);
   for(const auto& c:cand){
     std::error_code ec; auto p=fs::weakly_canonical(c,ec);
     if(fs::is_regular_file(p,ec))return p.string();
   }
   return {};
 }
 bool resolve_guest_ssh_target(std::string& target,std::string& key_path,int& port) const {
   port=cfg.ssh_forward_port;
   key_path=lsm::runtime::fresh_install_ssh_key_path(root);
   if(!fs::exists(key_path))key_path.clear();
   if(const char* env_t=(std::getenv("LSM_GUEST_SSH_TARGET")?std::getenv("LSM_GUEST_SSH_TARGET"):std::getenv("WSM_GUEST_SSH_TARGET"));env_t&&*env_t){
     target=env_t; return true;
   }
   auto hs=lsm::runtime::guest_session_host_status(root,port);
   if(hs.ssh_target_configured&&!hs.ssh_target.empty()){
     target=hs.ssh_target; port=hs.ssh_port; return true;
   }
   lsm::runtime::FreshInstallState st;
   if(lsm::runtime::load_fresh_install_state(root,st)&&!st.settings.username.empty()){
     target=st.settings.username+"@127.0.0.1"; return true;
   }
   return false;
 }
 int guest_ssh_exec(const std::string& remote_cmd,std::string* out=nullptr) const {
   std::string target,key; int port=2222;
   if(!resolve_guest_ssh_target(target,key,port))return 127;
   std::vector<std::string> a={"ssh","-o","BatchMode=yes","-o","ConnectTimeout=8",
     "-o","StrictHostKeyChecking=no","-o","UserKnownHostsFile=/dev/null","-o","LogLevel=ERROR",
     "-p",std::to_string(port)};
   if(!key.empty()){a.push_back("-i");a.push_back(key);a.push_back("-o");a.push_back("IdentitiesOnly=yes");}
   a.push_back(target); a.push_back(remote_cmd);
   return run_argv(a,out);
 }
 int guest_scp_to(const std::string& local_path,const std::string& remote_rel,std::string* out=nullptr) const {
   std::string target,key; int port=2222;
   if(!resolve_guest_ssh_target(target,key,port))return 127;
   std::vector<std::string> a={"scp","-q","-o","BatchMode=yes","-o","ConnectTimeout=8",
     "-o","StrictHostKeyChecking=no","-o","UserKnownHostsFile=/dev/null","-o","LogLevel=ERROR",
     "-P",std::to_string(port)};
   if(!key.empty()){a.push_back("-i");a.push_back(key);a.push_back("-o");a.push_back("IdentitiesOnly=yes");}
   a.push_back(local_path); a.push_back(target+":"+remote_rel);
   return run_argv(a,out);
 }
 bool run_sim_tune_once(std::string& out,std::string& err){
   build_cfg();
   std::string script=find_guest_agent_script("lsm-sim-tune.sh");
   if(script.empty()){err="lsm-sim-tune.sh is not installed; rebuild/reinstall LSM.";return false;}
   add_hostfwds();
   std::string mk_out;
   if(guest_ssh_exec("mkdir -p ~/Library/Caches/LSM",&mk_out)!=0){
     err="Could not connect to macOS guest over SSH (is macOS running?): "+mk_out;return false;
   }
   std::string scp_out;
   if(guest_scp_to(script,"Library/Caches/LSM/lsm-sim-tune.sh",&scp_out)!=0){
     err="Could not copy lsm-sim-tune.sh to macOS guest: "+scp_out;return false;
   }
   int rc=guest_ssh_exec("zsh ~/Library/Caches/LSM/lsm-sim-tune.sh",&out);
   if(rc!=0){err="lsm-sim-tune.sh exited with code "+std::to_string(rc)+": "+out;return false;}
   return true;
 }
 bool run_app_check_once(const std::string& target,std::string& resolved_path,std::string& out,std::string& err){
   build_cfg();
   std::string script=find_guest_agent_script("lsm-app-check.sh");
   if(script.empty()){err="lsm-app-check.sh is not installed; rebuild/reinstall LSM.";return false;}
   resolved_path=target;
   while(!resolved_path.empty()&&(resolved_path.back()=='\r'||resolved_path.back()=='\n'||resolved_path.back()==' '))resolved_path.pop_back();
   if(resolved_path.empty()){err="app bundle path or bundle id is required.";return false;}
   if(resolved_path[0]!='/'){
     for(const auto& a:apps.list()){
       if(a.id==resolved_path||a.name==resolved_path){
         if(!a.bundle_path.empty()){resolved_path=a.bundle_path;break;}
       }
     }
   }
   add_hostfwds();
   std::string mk_out;
   if(guest_ssh_exec("mkdir -p ~/Library/Caches/LSM",&mk_out)!=0){
     err="Could not connect to macOS guest over SSH (is macOS running?): "+mk_out;return false;
   }
   std::string scp_out;
   if(guest_scp_to(script,"Library/Caches/LSM/lsm-app-check.sh",&scp_out)!=0){
     err="Could not copy lsm-app-check.sh to macOS guest: "+scp_out;return false;
   }
   std::string quoted="'";
   for(char c:resolved_path){if(c=='\'')quoted+="'\\''";else quoted+=c;}
   quoted+="'";
   int rc=guest_ssh_exec("zsh ~/Library/Caches/LSM/lsm-app-check.sh "+quoted,&out);
   while(!out.empty()&&(out.back()=='\r'||out.back()=='\n'))out.pop_back();
   if(rc!=0){err="lsm-app-check.sh exited with code "+std::to_string(rc)+": "+out;return false;}
   return true;
 }
 void trigger_sim_tune_async(){
   // Ported from WSM 0.2.6 WindowStreamer::tune_simulators: when an iOS
   // Simulator window appears, tune booted devices once (and retry every
   // 30 s while a device is still booting, for up to 15 minutes).
   auto now_ms=std::chrono::duration_cast<std::chrono::milliseconds>(
     std::chrono::steady_clock::now().time_since_epoch()).count();
   int64_t prev=last_sim_tune_ms_.load();
   if(now_ms-prev<20000)return;
   if(!last_sim_tune_ms_.compare_exchange_strong(prev,now_ms))return;
   std::thread([this]{
     for(int round=0;round<30&&!g_stop;++round){
       for(int s=0;s<(round?30:5)&&!g_stop;++s)
         std::this_thread::sleep_for(std::chrono::seconds(1));
       if(g_stop)return;
       std::string out,err;
       if(!run_sim_tune_once(out,err)){
         daemon_log("sim-tune: "+err);
         return;
       }
       if(!out.empty())daemon_log("sim-tune: "+out);
       if(out.find("BOOTING")==std::string::npos)return;
     }
   }).detach();
 }
 bool verify_guest_session(std::string& err){
   // A connected guest agent runs inside the logged-in Aqua session.
   if(bridge.is_connected())return true;
   auto hs=lsm::runtime::guest_session_host_status(root,cfg.ssh_forward_port);
   if(!hs.ssh_target_configured){
     err="macOS guest agent is not connected and LSM_GUEST_SSH_TARGET is not set; cannot verify a logged-in session before launch.";
     return false;
   }
   std::string user;
   if(const char*u=(std::getenv("LSM_GUEST_USER")?std::getenv("LSM_GUEST_USER"):std::getenv("WSM_GUEST_USER"));u&&*u)user=u;
   if(!user.empty()&&!lsm::runtime::valid_guest_session_user(user)){
     err="LSM_GUEST_USER is not a valid macOS user name.";return false;
   }
   std::string out;
   int rc=run_argv(lsm::runtime::guest_session_ssh_argv(hs,"verify-session",user,false,false),&out);
   if(rc==0)return true;
   err="macOS is not in a logged-in Finder session, so the app was not launched. "
       "Fresh installs configure this automatically; for an imported disk, finish login and run 'lsm guest-session enable' once. Guest check: "+out;
   return false;
 }
 bool send_launch_app(const lsm::runtime::AppBundleInfo& info){
   std::string payload=info.id+"\n"+info.bundle_path;
   return bridge.send_frame(lsm::proto::Channel::Control,
       lsm::proto::MsgType::LaunchApp,payload.data(),
       static_cast<uint32_t>(payload.size()));
 }
 void prepare_xcode_first_launch(){
   // Ported from WSM 0.2.6 WindowStreamer::launch_app: Xcode's first launch
   // (and after each update) installs system components and asks for an admin
   // password dialog. The LSM guest account has passwordless sudo, so finish
   // it silently over SSH (~0.2 s when already done; ~30 s once) before opening.
   add_hostfwds();
   std::string out;
   int rc=guest_ssh_exec(
     "xcodebuild -checkFirstLaunchStatus >/dev/null 2>&1 || "
     "{ sudo -n xcodebuild -license accept; sudo -n xcodebuild -runFirstLaunch; } >/dev/null 2>&1",
     &out);
   if(rc!=0)daemon_log("xcode first-launch check rc="+std::to_string(rc)+(out.empty()?"":": "+out));
 }
 bool launch_app(const std::string& id,std::string& err,std::string& hint){
   lsm::runtime::AppBundleInfo info;bool found=false;
   {std::lock_guard<std::mutex> lk(mu);apps.load();found=apps.find(id,info);}
   if(!found){err="App is not registered: "+id+". Use Refresh apps in Mac Apps to fetch the installed list.";return false;}
   build_cfg();
   settings.display_mode=vm_display_mode(cfg.name,false,settings.display_mode=="window");
   if(settings.display_mode=="window"&&!ensure_compositor()){
     err="Window mode cannot show macOS apps because no Linux display (Wayland/X11) was found for the LSM daemon. Log in to the graphical desktop, then try again.";
     return false;
   }
   wake_vm_best_effort();
   // agent_ready(), not is_connected(): QEMU hostfwd accepts TCP while
   // macOS is still booting, and cumulative frames_received stays >0
   // across VM restarts, so the old check sent the launch into the void
   // after a VM stop (measured 2026-12-08: sent, no window, agent
   // connected later with nothing opened).
   if(bridge.agent_ready()){
     if(info.id=="com.apple.dt.Xcode"){
       hint="Preparing Xcode components if needed, then opening Xcode.";
       std::thread([this,info]{
         prepare_xcode_first_launch();
         if(!send_launch_app(info))daemon_log("launch_app: failed to send "+info.id+" after Xcode first-launch prep");
       }).detach();
       return true;
     }
     if(send_launch_app(info))return true;
   }

   bool running=show_running(vm_show(cfg.name));
   if(!running){
     if(!fs::exists(cfg.system_disk)||!fs::exists(cfg.opencore_disk)){
       err="macOS is not installed yet. Finish setup before opening "+info.name+".";
       return false;
     }
     std::string sip_err;
     if(!apply_pending_sip(cfg.name,sip_err)){
       err="Queued SIP settings could not be applied before starting "+cfg.name+": "+sip_err;
       return false;
     }
     std::string ignored;
     provisioner.reims("set "+cfg.name+" --ssh-port "+std::to_string(cfg.ssh_forward_port),&ignored);
     std::string out;
     // Always with the desktop window so Desktop/Window switching
     // never needs a VM restart; Window mode minimizes it.
     std::string args="start "+cfg.name;
     int rc=provisioner.reims(args,&out);
     if(rc!=0){
       err="Could not start macOS to open "+info.name+": "+failure_detail(out,rc,"LSM runtime start");
       return false;
     }
     compositor.clear_windows();
   }
   // Wait in the background for the logged-in guest agent, then launch.
   // The shortcut/Manager click must not need a second click after boot.
   hint="macOS is starting; "+info.name+" will open when the guest agent connects.";
   std::thread([this,info]{
     auto deadline=std::chrono::steady_clock::now()+std::chrono::minutes(4);
     while(std::chrono::steady_clock::now()<deadline){
       if(settings.display_mode=="window")ensure_compositor();
       add_hostfwds();
       if(bridge.agent_ready()){
         if(info.id=="com.apple.dt.Xcode")prepare_xcode_first_launch();
         if(send_launch_app(info)){
           daemon_log("launch_app: sent "+info.id+" after guest agent connected");
           return;
         }
       }
       std::this_thread::sleep_for(std::chrono::seconds(2));
     }
     daemon_log("launch_app: guest agent did not connect within 4 minutes for "+info.id+
                "; check auto-login and Screen Recording permission in macOS");
   }).detach();
   return true;
 }
 void install_async(const std::string& path,bool builtin){
   int job=next_job++;
   {std::lock_guard<std::mutex> lk(install.mu);install.job=job;install.running=true;install.done=false;install.ok=false;install.percent=5;
    install.stage="Getting ready";install.file=fs::path(path).filename().string();install.error.clear();install.apps.clear();install.opens=!builtin;}
   std::thread([this,path,builtin,job]{
     lsm::runtime::AppBundleInfo info;std::string err;bool ok=false;
     if(builtin){
       info.bundle_path=path;info.name=fs::path(path).stem().string();info.id=builtin_id_for_path(path);
       if(info.id.empty())info.id="local.builtin."+info.name;
       info.source="builtin";
       fs::path cached=fs::path(apps.icon_cache_dir())/(info.id+".png");
       if(fs::exists(cached)){info.icon_path=cached.string();info.icon_source="guest";}
       {std::lock_guard<std::mutex> lk(mu);apps.load();apps.upsert(info);ok=apps.save();}
       if(!ok)err="could not save app registry";
     }else{
       {std::lock_guard<std::mutex> lk(install.mu);install.percent=35;install.stage="Installing";}
       {std::lock_guard<std::mutex> lk(mu);apps.load();ok=apps.register_app(path,info,err);}
     }
     if(ok){
       std::string icon=(fs::path(apps.icon_cache_dir())/(info.id+".png")).string();
       if(!info.icon_path.empty())lsm::runtime::convert_icns_to_ico(info.icon_path,icon);
       // No desktop shortcut on install/launch either: only the
       // Manager's per-app "Create desktop shortcut" creates one.
     }
     std::lock_guard<std::mutex> lk(install.mu);
     if(install.job==job){install.running=false;install.done=true;install.ok=ok;install.percent=100;install.stage=ok?"Done":"Failed";install.error=err;if(ok)install.apps={info};}
   }).detach();
 }
 std::string builtin_id_for_path(const std::string& path){
   // Explicit table: scraping app.js matched the previous SYSTEM_APPS
   // entry (App Store was registered as com.apple.Dictionary).
   static const std::pair<const char*,const char*> kBuiltins[]={
     {"/Applications/Safari.app","com.apple.Safari"},
     {"/System/Applications/App Store.app","com.apple.AppStore"},
     {"/System/Library/CoreServices/Finder.app","com.apple.finder"},
   };
   for(auto&[p,id]:kBuiltins)if(path==p)return id;
   return {};
 }
 std::string install_status_json(){
   std::lock_guard<std::mutex> lk(install.mu);std::ostringstream o;
   o<<"{\"job\":"<<install.job<<",\"running\":"<<(install.running?"true":"false")<<",\"done\":"<<(install.done?"true":"false")
    <<",\"ok\":"<<(install.ok?"true":"false")<<",\"opens\":"<<(install.opens?"true":"false")<<",\"percent\":"<<install.percent
    <<",\"stage\":\""<<esc(install.stage)<<"\",\"file\":\""<<esc(install.file)<<"\",\"error\":\""<<esc(install.error)<<"\",\"apps\":[";
   for(size_t i=0;i<install.apps.size();++i){if(i)o<<',';o<<"{\"id\":\""<<esc(install.apps[i].id)<<"\",\"name\":\""<<esc(install.apps[i].name)<<"\"}";}
   o<<"]}";return o.str();
 }
 std::string pick_path(bool directory){
   // lsmd is often started outside the graphical session; without
   // DISPLAY/WAYLAND_DISPLAY zenity/kdialog exit instantly and the
   // button looks dead. Recover the standard per-user locations.
   recover_graphical_env();
   std::string out;
   if(has_cmd("zenity")){
     std::vector<std::string> a={"zenity","--file-selection",directory?"--directory":"--title=Choose a Mac app"};
     if(run_argv(a,&out)==0){while(!out.empty()&&(out.back()=='\n'||out.back()=='\r'))out.pop_back();return out;}
   }
   if(has_cmd("kdialog")){
     std::vector<std::string> a={"kdialog",directory?"--getexistingdirectory":"--getopenfilename",core_home()};
     if(run_argv(a,&out)==0){while(!out.empty()&&(out.back()=='\n'||out.back()=='\r'))out.pop_back();return out;}
   }
   return {};
 }
 static std::string core_home(){return lsm::core::linux_home_dir();}
 std::string diagnostics(){
   std::error_code ec;fs::create_directories(fs::path(root)/"logs",ec);
   auto now=std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
   fs::path out=fs::path(root)/"logs"/("diagnostics-"+std::to_string(now)+".txt");
   std::ofstream f(out);auto host=lsm::core::probe_host_system(root);auto st=vm.status(bridge.is_connected());
   f<<"LSM Linux diagnostics\nversion="<<lsm::kLsmVersion<<"\nroot="<<root<<"\nui_dir="<<ui_dir<<"\n"
    <<lsm::core::host_report_to_json(host)<<"\nvm_state="<<vm_state_name(st.state)<<"\nvm_pid="<<st.pid
    <<"\nqmp_reachable="<<st.qmp_reachable<<"\nguest_connected="<<bridge.is_connected()
    <<"\nprovision="<<provisioner.to_json()<<"\nqemu_cmdline="<<vm.build_qemu_command(cfg)
    <<"\nqemu_log_tail:\n"<<vm.read_qemu_log_tail(50)<<"\n";
   return out.string();
 }
 static bool valid_vm_name(const std::string& s){
   if(s.empty()||s.size()>63||s.front()=='-'||s.front()=='.'||s.find("..")!=std::string::npos)return false;
   for(unsigned char c:s)if(!(std::isalnum(c)||c=='-'||c=='_'||c=='.'))return false;
   return true;
 }
 fs::path vm_dir_for(const std::string& name)const{
   return fs::path(root)/"runtime"/"reims-ctl"/"vms"/name;
 }
 std::map<std::string,std::string> parse_kv(const std::string& body)const{
   std::map<std::string,std::string> kv;std::istringstream is(body);std::string line;
   while(std::getline(is,line)){
     if(!line.empty()&&line.back()=='\r')line.pop_back();
     auto eq=line.find('=');if(eq!=std::string::npos)kv[line.substr(0,eq)]=line.substr(eq+1);
   }
   return kv;
 }
 static bool parse_ll(const std::string& s,long long& out){
   try{size_t used=0;out=std::stoll(s,&used);return used==s.size();}catch(...){return false;}
 }
 std::string vm_display_mode(const std::string& name,bool current,bool headless)const{
   if(current)return settings.display_mode;
   std::string saved=read_file(vm_dir_for(name)/"lsm-settings.conf");
   std::istringstream is(saved);std::string line;
   while(std::getline(is,line)){
     if(line.rfind("display_mode=",0)==0){
       std::string mode=line.substr(13);
       if(mode=="window"||mode=="desktop")return mode;
     }
   }
   return headless?"window":"desktop";
 }
 bool save_vm_display_mode(const std::string& name,const std::string& mode){
   std::error_code ec;fs::create_directories(vm_dir_for(name),ec);
   std::ofstream f(vm_dir_for(name)/"lsm-settings.conf",std::ios::trunc);
   if(!f)return false;
   f<<"display_mode="<<mode<<"\n";
   return static_cast<bool>(f);
 }
 // Seamless Desktop/Window switching: the VM always starts with
 // its desktop window (never headless outside fresh
 // install), and mode switches only hide/show host windows --
 // Desktop mode materialises the "Linux Subsystem for macOS"
 // window (unminimize,
 // restore taskbar/pager/switcher presence, activate) and hides
 // rootless windows; Window mode hides the desktop window
 // completely (minimized plus skip-taskbar/pager/switcher, so it
 // does not linger in the taskbar) and shows rootless windows.
 // No VM restart, so guest windows, focus, input and clipboard
 // are preserved. The desktop window only appears when the user
 // asks for the macOS Desktop.
 bool desktop_window_set_visible(bool visible){
   // KWin (Wayland) via a one-shot script; X11 tools as fallback.
   // Arch ships qdbus6, Fedora ships qdbus-qt6 (qt6-qttools).
   const char* qdbus=has_cmd("qdbus6")?"qdbus6":(has_cmd("qdbus-qt6")?"qdbus-qt6":(has_cmd("qdbus")?"qdbus":nullptr));
   if(qdbus){
     std::error_code ec;
     fs::path dir=fs::path(root)/"runtime"/"config";
     fs::create_directories(dir,ec);
     fs::path script=dir/"lsm-kwin-desktop.js";
     {std::ofstream f(script,std::ios::trunc);
      f<<"for (const w of workspace.windowList()) {\n"
       // Caption is the LSM window title (lsm-window-title.patch);
       // the old caption and the internal resource class stay as
       // matches so an unpatched runtime still switches.
       <<"  if (w.resourceClass === 'reims-vgpu' || w.caption.startsWith('Linux Subsystem for macOS') || w.caption.startsWith('Reims vGPU')) {\n"
       <<"    w.skipTaskbar = "<<(visible?"false":"true")<<";\n"
       <<"    w.skipPager = "<<(visible?"false":"true")<<";\n"
       <<"    w.skipSwitcher = "<<(visible?"false":"true")<<";\n"
       <<"    w.minimized = "<<(visible?"false":"true")<<";\n";
      if(visible)f<<"    workspace.activeWindow = w;\n";
      f<<"  }\n}\n";}
     if(!std::getenv("DBUS_SESSION_BUS_ADDRESS")){
       std::string bus="unix:path=/run/user/"+
         std::to_string(static_cast<long long>(::getuid()))+"/bus";
       ::setenv("DBUS_SESSION_BUS_ADDRESS",bus.c_str(),0);
     }
     std::string name="lsm-desktop-"+std::to_string(
       static_cast<long long>(::getpid()))+"-"+
       std::to_string(static_cast<long long>(std::time(nullptr)));
     std::string out;
     if(run_argv({qdbus,"org.kde.KWin","/Scripting",
                  "org.kde.kwin.Scripting.loadScript",
                  script.string(),name},&out)!=0)return false;
     while(!out.empty()&&(out.back()=='\n'||out.back()=='\r'||out.back()==' '))
       out.pop_back();
     bool ok=run_argv({qdbus,"org.kde.KWin","/Scripting/Script"+out,
                       "org.kde.kwin.Script.run"})==0;
     run_argv({qdbus,"org.kde.KWin","/Scripting",
               "org.kde.kwin.Scripting.unloadScript",name});
     if(ok)return true;
   }
   // Window title (lsm-window-title.patch); the old title stays in
   // the pattern so an unpatched runtime still switches.
   const char* title_re="^(Linux Subsystem for macOS|Reims vGPU)";
   if(has_cmd("xdotool")){
     // X11: unmap hides the window completely (no taskbar entry);
     // map + activate materialises it again for Desktop mode.
     if(!visible)
       return run_argv({"xdotool","search","--name",title_re,
                        "windowunmap"})==0;
     if(run_argv({"xdotool","search","--name",title_re,
                  "windowmap"})!=0)return false;
     return run_argv({"xdotool","search","--name",title_re,
                      "windowactivate"})==0;
   }
   if(has_cmd("kdotool")){
     return run_argv({"kdotool","search","--name",title_re,
                      visible?"windowactivate":"windowminimize"})==0;
   }
   if(has_cmd("wmctrl")){
     for(const char* title:{"Linux Subsystem for macOS","Reims vGPU"}){
       if(visible){if(run_argv({"wmctrl","-a",title})==0)return true;}
       else if(run_argv({"wmctrl","-r",title,"-b",
                         "add,skip_taskbar,skip_pager,hidden"})==0)return true;
     }
     return false;
   }
   return false;
 }
 void set_display_mode(const std::string& mode){
   // Global settings and the per-VM file must never disagree.
   build_cfg();
   settings.display_mode=mode;save_settings();
   save_vm_display_mode(cfg.name,mode);
   // Applies to rootless visibility immediately, even while the VM
   // keeps running: Desktop mode hides every rootless window and
   // blocks new ones; Window mode re-shows the tracked windows.
   // (The QEMU display itself still switches at next start /
   // desktop-open, as before.)
   if(mode=="desktop"){
     compositor.set_windows_visible(false);
     desktop_window_set_visible(true);
   }else{
     desktop_window_set_visible(false);
     ensure_compositor();
   }
   send_rootless_visible();
 }
 bool wait_vm_stopped(const std::string& name,int seconds=100){
   for(int i=0;i<seconds;++i){
     if(!show_running(vm_show(name)))return true;
     std::this_thread::sleep_for(std::chrono::seconds(1));
   }
   return !show_running(vm_show(name));
 }
 std::string vm_show(const std::string& name,int* rc_out=nullptr){
   std::string out;int rc=provisioner.reims("show "+name,&out);if(rc_out)*rc_out=rc;return out;
 }
 static bool show_running(const std::string& show){
   return show.find("state         running")!=std::string::npos||show.find("state running")!=std::string::npos;
 }
 static std::string toml_value(const std::string& text,const std::string& key){
   std::istringstream is(text);std::string line;
   while(std::getline(is,line)){
     auto eq=line.find('=');if(eq==std::string::npos)continue;
     std::string k=line.substr(0,eq);
     while(!k.empty()&&(k.back()==' '||k.back()=='\t'))k.pop_back();
     if(k!=key)continue;
     std::string v=line.substr(eq+1);
     size_t b=v.find_first_not_of(" \t\"");size_t e=v.find_last_not_of(" \t\"\r");
     return b==std::string::npos?"":v.substr(b,e-b+1);
   }
   return {};
 }

 static std::string csr_hex(uint32_t v){
   char buf[16];snprintf(buf,sizeof buf,"0x%X",v);return buf;
 }
 static std::string csr_profile_for(uint32_t v){
   if(v==0)return "sip";if(v==0x2)return "minimal";if(v==0xFFF)return "oclp";
   return "custom";
 }
 // Current SIP/OpenCore csr state of one VM for VM Settings. Reading the
 // OpenCore image is safe while the VM runs (same as the SMBIOS read).
 std::string sip_status_json(const std::string& name,bool running){
   fs::path oc=vm_dir_for(name)/"opencore.qcow2";
   uint32_t csr=0;bool present=false;std::string boot_args,err;
   bool ok=lsm::runtime::opencore_read_csr_qcow2(oc.string(),csr,present,err);
   bool boot_present=false;
   if(ok)ok=lsm::runtime::opencore_read_boot_args_qcow2(
       oc.string(),boot_args,boot_present,err);
   lsm::runtime::TemporaryCsrState st;
   bool have_state=lsm::runtime::load_temporary_csr_state(root,name,st);
   std::string backup=have_state?st.backup_path:"";
   if(backup.empty()||!fs::exists(backup)){
     // Fall back to the newest whole-image backup beside opencore.qcow2.
     std::error_code ec;std::string newest;fs::file_time_type newest_time{};
     for(auto& e:fs::directory_iterator(vm_dir_for(name),ec)){
       std::string fn=e.path().filename().string();
       if(fn.rfind("opencore.qcow2.bak",0)!=0)continue;
       auto t=e.last_write_time(ec);if(ec)continue;
       if(newest.empty()||t>newest_time){newest=e.path().string();newest_time=t;}
     }
     backup=newest;
   }
   lsm::runtime::CsrOptions cur;
   cur.profile=csr_profile_for(csr);cur.value=csr;
   cur.temporary=have_state?st.temporary:true;
   cur.boot_args=boot_args;cur.boot_args_set=true;
   std::ostringstream o;
   o<<"{\"ok\":"<<(ok?"true":"false")
    <<",\"error\":\""<<esc(ok?"":err)<<"\""
    <<",\"csr_value\":"<<csr<<",\"csr_value_hex\":\""<<csr_hex(csr)<<"\""
    <<",\"csr_present\":"<<(present?"true":"false")
    <<",\"profile\":\""<<csr_profile_for(csr)<<"\""
    <<",\"boot_args\":\""<<esc(boot_args)<<"\""
    <<",\"running\":"<<(running?"true":"false")
    <<",\"temporary_active\":"<<(have_state&&st.temporary&&!st.pending_apply?"true":"false")
    <<",\"pending_apply\":"<<(have_state&&st.pending_apply?"true":"false")
    <<",\"pending_restore\":"<<(have_state&&st.pending_restore?"true":"false")
    <<",\"pending_csr_hex\":\""<<(have_state&&st.pending_apply?csr_hex(st.pending_csr):"")<<"\""
    <<",\"original_csr_hex\":\""<<(have_state?csr_hex(st.original_csr):"")<<"\""
    <<",\"original_boot_args\":\""<<esc(have_state?st.original_boot_args:"")<<"\""
    <<",\"backup_path\":\""<<esc(backup)<<"\""
    <<",\"can_restore\":"<<((have_state||!backup.empty())?"true":"false")
    <<",\"options\":"<<lsm::runtime::csr_options_json(cur)
    <<",\"applies\":\"next-start\"}";
   return o.str();
 }
 // Perform a queued SIP apply/restore before the VM starts. No-op when
 // nothing is queued or the VM is already running.
 bool apply_pending_sip(const std::string& name,std::string& error){
   if(show_running(vm_show(name)))return true;
   bool applied=false;
   return lsm::runtime::apply_pending_csr(root,name,error,applied);
 }
 std::string vm_settings_json(const std::string& name,int& code){
   if(!valid_vm_name(name)){code=400;return err_json("invalid VM name");}
   fs::path dir=vm_dir_for(name);
   if(!fs::is_directory(dir)){code=404;return err_json("VM not found: "+name);}
   build_cfg();
   bool current=name==cfg.name;
   std::string show=vm_show(name);
   bool running=show_running(show);
   bool headless=running&&show.find("running headless")!=std::string::npos;
   std::string toml=read_file(dir/"vm.toml");
   auto toml_int=[&](const std::string& k,long long fallback){
     try{std::string v=toml_value(toml,k);return v.empty()?fallback:std::stoll(v);}catch(...){return fallback;}
   };
   long long cpus=toml_int("cpus",settings.cpus);
   long long memory=toml_int("memory_mib",settings.ram_mb);
   std::string display=vm_display_mode(name,current,headless);
   lsm::runtime::DiskImageInfo disk;std::string disk_err;
   bool disk_ok=lsm::runtime::disk_inspect((dir/"disk.qcow2").string(),disk,disk_err);
   std::string smbios="null";lsm::runtime::SmbiosIdentity id;std::string smbios_err;
   if(lsm::runtime::smbios_read_opencore_qcow2((dir/"opencore.qcow2").string(),id,smbios_err))
     smbios=lsm::runtime::smbios_to_json(id);
   fs::path iso=fs::path(root)/"agent"/"lsm-guest-agent.iso";
   std::string installer=toml_value(toml,"installer");
   bool iso_mounted=!installer.empty()&&fs::path(installer).filename()=="lsm-guest-agent.iso";
   std::string origin="unknown",phase="";
   if(current){
     lsm::runtime::FreshInstallState st;
     if(lsm::runtime::load_fresh_install_state(root,st)){origin=st.origin;phase=st.phase;}
   }
   std::string imported="[";
   bool first=true;std::error_code ec;
   for(auto& e:fs::directory_iterator(dir/"imported",ec)){
     if(!first)imported+=",";first=false;
     imported+="\""+esc(e.path().filename().string())+"\"";
   }
   imported+="]";
   int perm=current?bridge.screen_recording():-1;
   lsm::runtime::VmDeleteInfo del_info;std::string del_err;
   bool del_ok=lsm::runtime::vm_delete_inspect(root,name,del_info,del_err);
   std::string del_warnings="[";
   if(del_ok)for(size_t i=0;i<del_info.warnings.size();++i){
     if(i)del_warnings+=",";
     del_warnings+="\""+esc(del_info.warnings[i])+"\"";
   }
   del_warnings+="]";
   std::ostringstream o;
   o<<"{\"ok\":true,\"name\":\""<<esc(name)<<"\",\"current\":"<<(current?"true":"false")
    <<",\"state\":\""<<(running?(headless?"running_headless":"running"):"stopped")<<"\""
    <<",\"running\":"<<(running?"true":"false")<<",\"headless\":"<<(headless?"true":"false")
    <<",\"display_mode\":\""<<display<<"\""
    <<",\"rootless_backend\":\""<<settings.rootless_backend<<"\""
    <<",\"rootless_backend_active\":\""<<compositor.active_backend()<<"\""
    <<",\"rootless_backend_note\":\""<<esc(compositor.backend_note())<<"\""
    <<",\"rootless_scale\":\""<<settings.rootless_scale<<"\""
    <<",\"guest_performance\":\""<<settings.guest_performance<<"\""
    <<",\"cpu_pinning\":"<<(settings.cpu_pinning?"true":"false")
    <<",\"guest_resolution\":\""<<esc(toml_value(toml,"resolution"))<<"\""
    <<",\"guest_refresh_rate\":\""<<esc(toml_value(toml,"refresh_rate"))<<"\""
    <<",\"host_scale\":"<<compositor.host_scale()
    <<",\"effective_scale\":"<<compositor.effective_scale()
    <<",\"guest_density\":"<<compositor.guest_density()
    <<",\"monitors\":"<<monitors_json()
    <<",\"cpus\":"<<cpus<<",\"memory_mib\":"<<memory
    <<",\"disk_path\":\""<<esc((dir/"disk.qcow2").string())<<"\""
    <<",\"disk_virtual_bytes\":"<<(disk_ok?disk.virtual_bytes:0)
    <<",\"disk_file_bytes\":"<<(disk_ok?disk.file_bytes:0)
    <<",\"disk_format\":\""<<esc(disk_ok?disk.format:"")<<"\""
    <<",\"smbios\":"<<smbios
    <<",\"sip\":"<<sip_status_json(name,running)
    <<",\"agent_iso\":{\"path\":\""<<esc(iso.string())<<"\",\"built\":"<<(fs::exists(iso)?"true":"false")
    <<",\"mounted\":"<<(iso_mounted?"true":"false")<<",\"applies\":\"next-start\""
    <<",\"auto_run_in_macos\":false"
    <<",\"install_routes\":[\"offline repair: Repair guest integration in Manager (Recovery, no macOS password)\",\"ssh: lsm guest-agent install (Remote Login)\",\"iso: double-click install.command on the LSM_AGENT volume\"]}"
    <<",\"guest\":{\"agent_connected\":"<<(current&&bridge.is_connected()?"true":"false")
    <<",\"screen_recording\":\""<<(perm==1?"granted":perm==0?"denied":"unknown")<<"\""
    <<",\"session_status\":\""<<(current&&bridge.is_connected()?"logged-in session connected":"unknown")<<"\"}"
    <<",\"import\":{\"origin\":\""<<esc(origin)<<"\",\"phase\":\""<<esc(phase)<<"\",\"files\":"<<imported<<"}"
    <<",\"delete\":{\"bytes\":"<<(del_ok?del_info.total_bytes:0)
    <<",\"running\":"<<(del_ok&&del_info.running?"true":"false")
    <<",\"warnings\":"<<del_warnings
    <<",\"error\":\""<<esc(del_ok?"":del_err)<<"\"}"
    <<",\"applies\":{\"display_mode\":\"next-start-or-desktop-open\",\"rootless_backend\":\"immediately\",\"rootless_scale\":\"immediately\",\"cpus\":\"next-start\",\"memory_mib\":\"next-start\",\"hdd\":\"stopped-only\",\"smbios\":\"next-start\",\"sip\":\"next-start\",\"agent_iso\":\"next-start\",\"guest_resolution\":\"next-start\",\"guest_refresh_rate\":\"next-start\",\"guest_performance\":\"immediately\",\"cpu_pinning\":\"immediately\"}"
    <<"}";
   return o.str();
 }

 std::vector<std::string> vm_names(){
   std::vector<std::string> names;std::error_code ec;
   fs::path vms=fs::path(root)/"runtime"/"reims-ctl"/"vms";
   for(auto& e:fs::directory_iterator(vms,ec)){
     if(!e.is_directory(ec)||e.is_symlink(ec))continue;
     std::string name=e.path().filename().string();
     if(valid_vm_name(name))names.push_back(name);
   }
   std::sort(names.begin(),names.end());
   return names;
 }
 std::string delete_vm(const std::string& name,const std::string& confirm_name,
                       bool stop_if_running,int& code){
   build_cfg();
   if(!valid_vm_name(name)){code=400;return err_json("invalid VM name");}
   if(confirm_name!=name){
     code=400;
     return err_json("Deletion was not confirmed: type the VM name exactly ('"+name+"') to delete it.");
   }
   {std::lock_guard<std::mutex> lk(import_job.mu);
    if(import_job.running&&import_job.vm_name==name){
      code=409;return err_json("VM '"+name+"' is being imported; wait for the import to finish before deleting it.");
    }}
   if(provisioner.busy()){
     code=409;return err_json("Setup is in progress; wait for it to finish before deleting a VM.");
   }
   lsm::runtime::VmDeleteInfo info;std::string err;
   if(!lsm::runtime::vm_delete_inspect(root,name,info,err)){
     code=err.rfind("VM not found",0)==0?404:409;
     return err_json(err);
   }
   bool was_current=name==cfg.name;
   bool running=info.running||show_running(vm_show(name));
   if(running&&!stop_if_running){
     code=409;
     return "{\"ok\":false,\"needs_stop\":true,\"error\":\"VM '"+esc(name)+
            "' is running. Stop it before deleting, or confirm stopping it as part of deletion.\"}";
   }
   if(running){
     bool stopped=false;
     if(was_current)stopped=stop_current_vm(100);
     else{
       std::string out;
       int rc=provisioner.reims("stop "+name,&out);
       stopped=rc==0&&wait_vm_stopped(name,100);
       if(!stopped){
         provisioner.reims("stop "+name+" --force",&out);
         stopped=wait_vm_stopped(name,30);
       }
       if(!stopped&&rc!=0){
         code=409;
         return err_json("Could not stop VM '"+name+"' before deletion: "+
                         failure_detail(out,rc,"LSM runtime stop"));
       }
     }
     if(!stopped){
       code=409;
       return err_json("VM '"+name+"' did not stop in time; it was not deleted.");
     }
   }
   if(!lsm::runtime::vm_delete(root,name,confirm_name,info,err)){
     code=409;return err_json(err);
   }
   std::vector<std::string> remaining=vm_names();
   std::string current=cfg.name;
   if(was_current){
     compositor.clear_windows();
     current=remaining.empty()?"":remaining.front();
     settings.current_vm=current;
     if(!current.empty())
       settings.display_mode=vm_display_mode(current,false,false);
     save_settings();
     if(settings.display_mode!="window")compositor.set_windows_visible(false);
     update_env_file("LSM_VM_NAME",current);
     std::error_code ec;
     fs::remove(config_dir()/"fresh-install.state",ec);
     if(remaining.empty()){
       // No VM remains: Mac Apps entries and their generated shortcuts
       // would point at a deleted guest, so clear them. The Manager
       // shortcut itself is kept.
       std::lock_guard<std::mutex> lk(mu);
       apps.load();
       for(auto& app:apps.list())
         lsm::runtime::remove_app_shortcuts(app.name,app.id);
       lsm::runtime::remove_generated_app_shortcuts();
       fs::remove(fs::path(root)/"runtime"/"config"/"apps.json",ec);
       apps.load();
     }
     build_cfg();
     current=cfg.name;
     if(remaining.empty())current="";
   }
   std::ostringstream o;
   o<<"{\"ok\":true,\"deleted\":\""<<esc(name)<<"\",\"bytes\":"<<info.total_bytes
    <<",\"was_current\":"<<(was_current?"true":"false")
    <<",\"current\":\""<<esc(current)<<"\",\"remaining\":[";
   for(size_t i=0;i<remaining.size();++i){
     if(i)o<<",";
     o<<"\""<<esc(remaining[i])<<"\"";
   }
   o<<"],\"warnings\":[";
   for(size_t i=0;i<info.warnings.size();++i){
     if(i)o<<",";
     o<<"\""<<esc(info.warnings[i])<<"\"";
   }
   o<<"]}";
   return o.str();
 }
 void update_env_file(const std::string& key,const std::string& value){
   const char* env_file=std::getenv("LSM_ENV_FILE");
   if(!env_file||!*env_file)return;
   std::string text=read_file(env_file);std::istringstream is(text);std::string line,out;bool done=false;
   while(std::getline(is,line)){
     if(line.rfind("export "+key+"=",0)==0){out+="export "+key+"="+value+"\n";done=true;}
     else out+=line+"\n";
   }
   if(!done)out+="export "+key+"="+value+"\n";
   std::ofstream f(env_file,std::ios::trunc);f<<out;
 }
 bool switch_storage(const std::string& selected,std::string& new_root,
                     lsm::runtime::StorageInfo& info,std::string& error){
   if(provisioner.busy()){error="Stop setup before changing its storage location.";return false;}
   {std::lock_guard<std::mutex> lk(import_job.mu);
    if(import_job.running){error="Stop the import before changing its storage location.";return false;}}
   build_cfg();
   if(show_running(vm_show(cfg.name))){error="Stop macOS before changing its storage location.";return false;}
   std::string old_root=root;
   if(!lsm::runtime::prepare_storage_root(selected,old_root,new_root,info,error))return false;
   if(new_root!=old_root){
     Settings keep=settings;
     root=new_root;
     provisioner.set_root(root);
     load_settings();
     // A fresh storage root has no settings yet: carry the current
     // choices over instead of silently resetting them.
     if(!fs::exists(config_dir()/"linux-settings.txt"))settings=keep;
     save_settings();
     apps=lsm::runtime::AppRegistry(root+"/runtime/config/apps.json");
     apps.load();
     build_cfg();
     lsm::core::save_lsm_root(root);
     update_env_file("LSM_ROOT",root);
     std::error_code ec;fs::create_directories(fs::path(old_root)/"runtime"/"config",ec);
     std::ofstream marker(fs::path(old_root)/"runtime"/"config"/"storage-location.txt",std::ios::trunc);
     marker<<root<<"\n";
   }
   return true;
 }
 std::string import_progress_json(){
   std::lock_guard<std::mutex> lk(import_job.mu);
   int64_t now=static_cast<int64_t>(std::time(nullptr));
   uint64_t bytes=0;std::error_code ec;
   if(!import_job.dest_dir.empty())
     for(auto& e:fs::recursive_directory_iterator(import_job.dest_dir,ec)){
       struct stat st{};if(e.is_regular_file(ec)&&::stat(e.path().c_str(),&st)==0)
         bytes+=static_cast<uint64_t>(st.st_blocks)*512;
     }
   lsm::runtime::TemporaryCsrState cst;
   bool pending=lsm::runtime::load_temporary_csr_state(root,cst)&&cst.temporary;
   std::ostringstream o;
   o<<"{\"state\":\""<<import_job.state<<"\",\"percent\":"
    <<(import_job.ready?100:-1)
    <<",\"stage\":\""<<import_job.stage<<"\",\"stage_index\":"<<import_job.stage_index
    <<",\"stage_count\":10,\"stage_percent\":"<<(import_job.ready?100:-1)
    <<",\"indeterminate\":"<<(import_job.ready?"false":"true")
    <<",\"bytes_done\":"<<bytes
    <<",\"elapsed_sec\":"<<(import_job.started?std::max<int64_t>(0,now-import_job.started):0)
    <<",\"stage_elapsed_sec\":"<<(import_job.stage_started?std::max<int64_t>(0,now-import_job.stage_started):0)
    <<",\"started_epoch\":"<<import_job.started
    <<",\"resumable\":"<<(import_job.resumable?"true":"false")
    <<",\"title\":\""<<esc(import_job.title)<<"\",\"detail\":\""<<esc(import_job.detail)
    <<"\",\"error\":\""<<esc(import_job.error)
    <<"\",\"busy\":"<<(import_job.running?"true":"false")
    <<",\"running\":"<<(import_job.running?"true":"false")
    <<",\"vm_exists\":"<<(fs::exists(vm_dir_for(import_job.vm_name)/"disk.qcow2")?"true":"false")
    <<",\"platform\":\"linux\",\"mode\":\"import\",\"vm_name\":\""<<esc(import_job.vm_name)
    <<"\",\"csr_pending_restore\":"<<(pending?"true":"false")<<"}";
   return o.str();
 }
 void import_set(int stage_index,const std::string& stage,const std::string& title,
                 const std::string& detail=""){
   std::lock_guard<std::mutex> lk(import_job.mu);
   if(import_job.stage!=stage)import_job.stage_started=static_cast<int64_t>(std::time(nullptr));
   import_job.stage_index=stage_index;import_job.stage=stage;
   import_job.title=title;import_job.detail=detail;
 }

 // Preflight: refuse before any stage/job state when the destination
 // storage cannot hold the import. Returns required/free via error text.
 bool import_capacity_ok(uint64_t required,std::string&error){
   lsm::runtime::StorageInfo info;std::string e;
   if(!lsm::runtime::inspect_storage_path(root,info,e)){
     error="Storage location cannot be used: "+e;return false;}
   uint64_t need=required+(64ull<<20);
   if(info.free_bytes<need){
     auto gb=[](uint64_t b){char buf[64];snprintf(buf,sizeof buf,"%.1f GB",b/1e9);return std::string(buf);};
     error="Not enough free space for this import: needs about "+gb(need)+
       " but only "+gb(info.free_bytes)+" is free at "+root+
       (info.is_tmpfs?" ("+info.filesystem_type+", RAM-backed)":"")+
       ". Change the storage location to a folder on a disk with enough space, then try again. The import was not started.";
     return false;
   }
   return true;
 }
 bool start_vm_import(const std::string& body,std::string& error){
   std::string path=json_string(body,"path");
   std::string source_name=json_string(body,"source_vm_name");
   std::vector<lsm::runtime::VmImportCandidate> candidates;
   if(!lsm::runtime::vm_import_inspect(path,candidates,error))return false;
   const lsm::runtime::VmImportCandidate* chosen=nullptr;
   for(auto&c:candidates)if(source_name.empty()||c.name==source_name){chosen=&c;break;}
   if(!chosen){error="Choose which VM to import from that LSM root.";return false;}
   if(candidates.size()>1&&source_name.empty()){
     error="That LSM root contains "+std::to_string(candidates.size())+
           " VMs; choose one to import.";return false;}
   lsm::runtime::VmImportCandidate cand=*chosen;
   if(!cand.error.empty()){error=cand.error;return false;}
   if(cand.running){error="Source VM '"+cand.name+"' appears to be running; stop it before importing.";return false;}
   std::string name=json_string(body,"vm_name");if(name.empty())name=cand.name;
   long long cpus=json_ll(body,"cpus",cand.cpus>0?cand.cpus:settings.cpus);
   long long memory=json_ll(body,"memory_mib",cand.memory_mib>0?cand.memory_mib:settings.ram_mb);
   std::string display=json_string(body,"display_mode");
   if(display.empty())display=!cand.display_mode.empty()?cand.display_mode:settings.display_mode;
   bool agent_iso=json_bool(body,"agent_iso",cand.agent_iso_mounted);
   lsm::runtime::CsrOptions csr;
   if(!lsm::runtime::parse_csr_options_json(body,csr,error))return false;
   if(!valid_vm_name(name)){error="VM name may use letters, digits, '.', '-' and '_' (max 63).";return false;}
   if(cpus<1||cpus>64||memory<1024||memory>262144){error="CPU or memory value is out of range.";return false;}
   if(display!="window"&&display!="desktop"){error="Display mode must be window or desktop.";return false;}
   if(provisioner.busy()){error="macOS setup is already running.";return false;}
   {std::lock_guard<std::mutex> lk(import_job.mu);
    if(import_job.running){error="An import is already running.";return false;}}
   if(fs::exists(vm_dir_for(name)/"vm.toml")){
     error="VM '"+name+"' already exists and was not modified; choose another VM name.";return false;}
   if(show_running(vm_show(name))){error="Stop VM '"+name+"' before importing into it.";return false;}
   if(!import_capacity_ok(cand.total_bytes,error))return false;
   if(import_thread.joinable())import_thread.join();
   {
     std::lock_guard<std::mutex> lk(import_job.mu);
     import_job.active=true;import_job.failed=false;import_job.ready=false;
     import_job.resumable=false;import_job.stage_index=1;import_job.state="preparing";
     import_job.stage="preflight";import_job.error.clear();import_job.running=true;import_job.source_kind="vm";
     import_job.vm_name=name;import_job.dest_dir=vm_dir_for(name).string();
     import_job.started=import_job.stage_started=static_cast<int64_t>(std::time(nullptr));
     import_job.title="Checking the LSM VM";
     import_job.detail=cand.name+" · disk, OpenCore, firmware and settings; source VM is never modified";
   }
   import_thread=std::thread([this,cand,name,cpus,memory,display,agent_iso,csr]{
     auto fail=[this](const std::string& why){
       std::lock_guard<std::mutex> lk(import_job.mu);
       import_job.running=false;import_job.failed=true;import_job.state="failed";
       import_job.title="Import failed";import_job.detail=why;import_job.error=why;
       import_job.resumable=true;
     };
     import_set(2,"download","Inspecting the LSM VM",
                cand.disk_format+" disk · "+std::to_string(cand.cpus)+" CPUs · "+
                std::to_string(cand.memory_mib)+" MiB");
     import_set(4,"installer-prep","Copying the VM",
                "Copying disk, OpenCore/SMBIOS, OVMF/NVRAM and settings; the source VM stays unchanged");
     lsm::runtime::VmImportOptions opt;
     opt.dest_name=name;opt.cpus=static_cast<int>(cpus);
     opt.memory_mib=static_cast<int>(memory);opt.ssh_port=cfg.ssh_forward_port;
     opt.display_mode=display;
     opt.progress=[this](const std::string& line){
       import_set(3,"vm-create","Repairing LSM runtime components",line);
     };
     lsm::runtime::VmImportResult res;std::string err;
     if(!lsm::runtime::vm_import_copy(cand,root,opt,res,err)){fail(err);return;}
     settings.current_vm=name;settings.cpus=static_cast<uint32_t>(cpus);
     settings.ram_mb=static_cast<uint32_t>(memory);settings.display_mode=display;
     save_settings();build_cfg();update_env_file("LSM_VM_NAME",name);
     if(display=="desktop")compositor.set_windows_visible(false);
     import_set(5,"macos-install","Applying OpenCore options",
                csr.temporary?"csr/boot-args apply temporarily and are restored after first boot"
                              :"csr/boot-args kept by explicit choice");
     {lsm::runtime::TemporaryCsrState cst;std::string cerr;
      std::string oc=(vm_dir_for(name)/"opencore.qcow2").string();
      if(!lsm::runtime::apply_temporary_csr(root,name,oc,csr,cst,cerr)){
        fail("Could not apply the selected OpenCore csr options: "+cerr);return;}}
     import_set(6,"offline-provisioning","Preparing guest integration",
                agent_iso?"Building and mounting the guest-agent ISO for first boot"
                         :"Guest-agent ISO skipped by choice");
     std::string iso_note;
     if(agent_iso){
       fs::path script=exe_dir()/".."/"share"/"lsm"/"agent-iso.sh";
       if(!fs::exists(script))script=fs::path(root)/"share"/"lsm"/"agent-iso.sh";
       if(!fs::exists(script))script=fs::path(lsm::core::linux_home_dir())/".local/share/lsm/agent-iso.sh";
       if(!fs::exists(script))iso_note="agent-iso.sh is not installed; mount it later from VM Settings.";
       else{std::string out;
         int rc=run_argv({"/bin/sh","-c","LSM_ROOT=\"$1\" LSM_VM_NAME=\"$2\" sh \"$3\" mount",
                          "lsm-agent-iso",root,name,script.string()},&out);
         if(rc!=0)iso_note="Agent ISO mount failed (retry from VM Settings): "+out;}
     }
     import_set(8,"desktop-check","Checking the VM","Imported LSM VM registered as '"+name+"'");
     std::string mark_err;lsm::runtime::mark_imported_install(root,mark_err);
     {std::string shortcut,shortcut_err;
      lsm::runtime::create_manager_desktop_shortcut(shortcut,shortcut_err);}
     {std::lock_guard<std::mutex> lk(import_job.mu);
      import_job.running=false;import_job.ready=true;import_job.state="ready";
      import_job.stage_index=10;import_job.stage="done";
      import_job.title="Imported LSM VM is ready";
      import_job.detail=res.note+" Boot it from Mac Apps or VM Settings. "+iso_note;}
   });
   return true;
 }
 bool start_import(const std::string& body,std::string& error){
   std::string source_kind=json_string(body,"source_kind");
   std::string source_path=json_string(body,"path");
   std::error_code sec;
   if(source_kind=="vm"||fs::is_directory(fs::path(source_path),sec))
     return start_vm_import(body,error);
   std::string path=json_string(body,"path");
   std::string name=json_string(body,"vm_name");
   long long cpus=json_ll(body,"cpus",settings.cpus);
   long long memory=json_ll(body,"memory_mib",settings.ram_mb);
   std::string display=json_string(body,"display_mode");
   if(display.empty())display=settings.display_mode;
   bool agent_iso=json_bool(body,"agent_iso",true);
   lsm::runtime::CsrOptions csr;
   if(!lsm::runtime::parse_csr_options_json(body,csr,error))return false;
   if(path.empty()){error="Choose a disk image to import.";return false;}
   if(name.empty())name=cfg.name;
   if(!valid_vm_name(name)){error="VM name may use letters, digits, '.', '-' and '_' (max 63).";return false;}
   if(cpus<1||cpus>64||memory<1024||memory>262144){error="CPU or memory value is out of range.";return false;}
   if(display!="window"&&display!="desktop"){error="Display mode must be window or desktop.";return false;}
   if(provisioner.busy()){error="macOS setup is already running.";return false;}
   {
     std::lock_guard<std::mutex> lk(import_job.mu);
     if(import_job.running){error="An import is already running.";return false;}
   }
   lsm::runtime::DiskImageInfo info;
   if(!lsm::runtime::disk_inspect(path,info,error))return false;
   fs::path vm_dir=vm_dir_for(name);
   bool vm_exists=fs::exists(vm_dir/"vm.toml");
   bool resume=fs::exists(vm_dir/"imported"/(name+".qcow2"))||
               fs::exists(vm_dir/"lsm-import-state.conf");
   if(vm_exists&&!resume){
     error="VM '"+name+"' already exists and was not created by this import. "
           "It was not modified; choose another VM name.";
     return false;
   }
   if(show_running(vm_show(name))){error="Stop VM '"+name+"' before importing into it.";return false;}
   if(!resume){
     uint64_t required=std::max(info.virtual_bytes,info.file_bytes);
     if(info.gzip_compressed)required=std::max(required,info.uncompressed_bytes);
     if(!import_capacity_ok(required,error))return false;
   }
   if(import_thread.joinable())import_thread.join();
   {
     std::lock_guard<std::mutex> lk(import_job.mu);
     import_job.active=true;import_job.failed=false;import_job.ready=false;
     import_job.resumable=false;import_job.stage_index=1;import_job.state="preparing";
     import_job.stage="preflight";import_job.title.clear();import_job.detail.clear();
     import_job.error.clear();import_job.running=true;import_job.state="preparing";import_job.source_kind="disk";
     import_job.vm_name=name;
     import_job.dest_dir=(vm_dir/"imported").string();
     import_job.started=import_job.stage_started=static_cast<int64_t>(std::time(nullptr));
     import_job.title="Checking the disk image";
   }
   import_thread=std::thread([this,path,name,cpus,memory,display,agent_iso,csr,info]{
     auto fail=[this](const std::string& why){
       std::lock_guard<std::mutex> lk(import_job.mu);
       import_job.running=false;import_job.failed=true;import_job.state="failed";
       import_job.title="Import failed";import_job.detail=why;import_job.error=why;
       import_job.resumable=true;
     };
     fs::path vm_dir=vm_dir_for(name);
     fs::path dest=vm_dir/"imported";
     std::error_code ec;fs::create_directories(dest,ec);
     import_set(2,"download","Inspecting the disk image",
                info.format+" · "+info.classification+" · source image is never modified");
     lsm::runtime::DiskImportResult res;std::string err;
     fs::path converted=dest/(name+".qcow2");
     if(fs::exists(converted)){
       res.mode_used="system";res.output_path=converted.string();
       res.note="Reusing the previously converted disk (resume).";
     }else{
       import_set(4,"installer-prep","Converting the disk image",
                  "Copy-converting to qcow2; the source image stays unchanged");
       if(!lsm::runtime::disk_import(path,dest.string(),name,
             lsm::runtime::DiskImportMode::Auto,res,err)){fail(err);return;}
       if(res.mode_used=="data"){
         fail("This image was classified as a data disk, not a bootable macOS system disk. "+res.note);
         return;
       }
     }
     {std::ofstream st(vm_dir/"lsm-import-state.conf",std::ios::trunc);
      st<<"source="<<path<<"\nconverted="<<res.output_path<<"\n";}
     import_set(3,"vm-create","Creating the VM",
                "OpenCore, firmware and VM settings for '"+name+"'");
     if(!fs::exists(vm_dir/"vm.toml")){
       std::string out;
       int rc=provisioner.reims_argv({"create",name,"--macos","tahoe","--offline",
         "--memory",std::to_string(memory/1024)+"G","--cpus",std::to_string(cpus),
         "--ssh-port",std::to_string(cfg.ssh_forward_port),
         "--network","true","--audio","true"},&out);
       if(rc!=0){fail("LSM runtime create failed (code "+std::to_string(rc)+"): "+out);return;}
     }
     // Replace the freshly created empty disk with the imported one.
     // The empty disk is kept as disk.qcow2.pre-import, never deleted.
     fs::path disk=vm_dir/"disk.qcow2";
     if(fs::exists(disk)&&!fs::exists(vm_dir/"disk.qcow2.pre-import")){
       fs::rename(disk,vm_dir/"disk.qcow2.pre-import",ec);
       if(ec){fail("could not set aside the empty VM disk: "+ec.message());return;}
     }
     if(!fs::exists(disk)){
       fs::rename(res.output_path,disk,ec);
       if(ec){ // cross-device: copy then remove the converted file
         ec.clear();fs::copy_file(res.output_path,disk,ec);
         if(ec){fail("could not install the imported disk: "+ec.message());return;}
         fs::remove(res.output_path,ec);
       }
     }
     {std::string out;
      provisioner.reims_argv({"set",name,"--cpus",std::to_string(cpus),
        "--memory",std::to_string(memory)+"M",
        "--ssh-port",std::to_string(cfg.ssh_forward_port)},&out);}
     settings.current_vm=name;settings.cpus=static_cast<uint32_t>(cpus);
     settings.ram_mb=static_cast<uint32_t>(memory);settings.display_mode=display;
     save_settings();save_vm_display_mode(name,display);build_cfg();
     update_env_file("LSM_VM_NAME",name);
     if(display=="desktop")compositor.set_windows_visible(false);
     import_set(5,"macos-install","Applying OpenCore options",
                csr.temporary?"csr/boot-args apply temporarily and are restored after first boot"
                              :"csr/boot-args kept by explicit choice");
     {
       lsm::runtime::TemporaryCsrState cst;std::string cerr;
       std::string oc=(vm_dir/"opencore.qcow2").string();
       if(!lsm::runtime::apply_temporary_csr(root,name,oc,csr,cst,cerr)){
         fail("Could not apply the selected OpenCore csr options: "+cerr);return;
       }
     }
     import_set(6,"offline-provisioning","Preparing guest integration",
                agent_iso?"Building and mounting the guest-agent ISO for first boot"
                         :"Guest-agent ISO skipped by choice");
     std::string iso_note;
     if(agent_iso){
       fs::path script=exe_dir()/".."/"share"/"lsm"/"agent-iso.sh";
       if(!fs::exists(script))script=fs::path(root)/"share"/"lsm"/"agent-iso.sh";
       if(!fs::exists(script))script=fs::path(lsm::core::linux_home_dir())/".local/share/lsm/agent-iso.sh";
       if(!fs::exists(script))iso_note="agent-iso.sh is not installed; mount it later from VM Settings.";
       else{
         std::string out;
         int rc=run_argv({"/bin/sh","-c","LSM_ROOT=\"$1\" LSM_VM_NAME=\"$2\" sh \"$3\" mount",
                          "lsm-agent-iso",root,name,script.string()},&out);
         if(rc!=0)iso_note="Agent ISO mount failed (retry from VM Settings): "+out;
       }
     }
     import_set(8,"desktop-check","Checking the VM","Imported disk installed as the system disk");
     std::string mark_err;
     lsm::runtime::mark_imported_install(root,mark_err);
     {
       std::string shortcut,shortcut_err;
       lsm::runtime::create_manager_desktop_shortcut(shortcut,shortcut_err);
     }
     {
       std::lock_guard<std::mutex> lk(import_job.mu);
       import_job.running=false;import_job.ready=true;import_job.state="ready";
       import_job.stage_index=10;import_job.stage="done";
       import_job.title="Imported macOS is ready";
       import_job.detail=std::string("Boot it from Mac Apps or VM Settings. "
         "macOS does not auto-run the agent ISO: after login, double-click "
         "install.command on the LSM_AGENT volume, or use SSH. ")+
         (csr.temporary?"Temporary csr/boot-args are restored automatically after the first boot ends. ":"")+
         iso_note;
     }
   });
   return true;
 }
 // Temporary csr for an imported VM: once the VM has been started and
 // stops again, restore the original csr/boot-args automatically.
 void csr_restore_tick(){
   // Per-VM SIP state: queued changes apply once stopped (before the
   // next start); temporary changes restore after one boot ends.
   std::vector<std::string> names=vm_names();
   lsm::runtime::TemporaryCsrState legacy;
   if(lsm::runtime::load_temporary_csr_state(root,legacy)&&
      std::find(names.begin(),names.end(),legacy.vm_name)==names.end())
     names.push_back(legacy.vm_name);
   for(auto& name:names){
     lsm::runtime::TemporaryCsrState st;
     if(!lsm::runtime::load_temporary_csr_state(root,name,st))continue;
     bool running=show_running(vm_show(name));
     if(running){
       if(st.temporary&&!st.pending_apply&&!st.boot_seen){
         st.boot_seen=true;std::string e;
         lsm::runtime::save_temporary_csr_state(root,st,e);
       }
       continue;
     }
     std::string e;bool applied=false;
     if(st.pending_apply||st.pending_restore){
       lsm::runtime::apply_pending_csr(root,name,e,applied);
       continue;
     }
     if(st.temporary&&st.boot_seen){
       bool restored=false;
       lsm::runtime::restore_temporary_csr(root,name,e,restored);
     }
   }
 }
 std::string handle(const std::string& method,const std::string& path,const std::string& query,std::string body,int& code,std::string& type){
   code=200;type="application/json; charset=utf-8";
   auto file_resp=[&](const std::string& name,const std::string& ct){
     std::string data=read_file(fs::path(ui_dir)/name);type=ct;
     if(data.empty()){code=404;type="text/plain";return std::string("UI file not found: ")+name;}return data;
   };
   if(method=="OPTIONS"){code=204;return {};}
   if(method=="GET"&&(path=="/"||path=="/index.html"))return file_resp("index.html","text/html; charset=utf-8");
   if(method=="GET"&&(path=="/setup"||path=="/setup.html"))return file_resp("setup.html","text/html; charset=utf-8");
   if(method=="GET"&&path.rfind("/ui/",0)==0){
     std::string name=path.substr(4);
     if(name.find("..")!=std::string::npos||name.find('/')!=std::string::npos){code=400;return err_json("bad ui path");}
     std::string ext=fs::path(name).extension().string();
     std::string ct=ext==".css"?"text/css; charset=utf-8":ext==".js"?"application/javascript; charset=utf-8":ext==".png"?"image/png":"application/octet-stream";
     return file_resp(name,ct);
   }
   if(path=="/api/health")return "{\"status\":\"ok\",\"version\":\""+std::string(lsm::kLsmVersion)+"\",\"service\":\"lsmd\",\"platform\":\"linux\"}";
   if(path=="/api/system")return lsm::core::host_report_to_json(lsm::core::probe_host_system(root));
   if(path=="/api/system/storage"){
     std::ostringstream o;o<<"{\"drive\":\""<<esc(root)<<"\",\"bus\":\"unknown\",\"spinning\":false,\"slow\":false}";return o.str();
   }
   if(path=="/api/setup/plan"){
     build_cfg();
     auto p=provisioner.plan();std::ostringstream o;
     lsm::runtime::StorageInfo sinfo;std::string serr;
     lsm::runtime::inspect_storage_path(root,sinfo,serr);
     o<<"{\"reuse_installer\":"<<(p.reuse_installer?"true":"false")<<",\"whpx_ready\":"<<(p.whpx_ready?"true":"false")
      <<",\"kvm_ready\":"<<(p.whpx_ready?"true":"false")<<",\"macos_name\":\""<<esc(p.macos_name)<<"\",\"download_bytes\":"<<p.download_bytes
      <<",\"disk_needed_bytes\":"<<p.disk_needed_bytes<<",\"free_bytes\":"<<p.free_bytes<<",\"drive\":\""<<esc(p.drive)
      <<"\",\"drive_kind\":\"\",\"fast_drive\":\"\",\"fast_drive_kind\":\"\",\"fast_drive_free\":0,\"storage_path\":\""<<esc(root)
      <<"\",\"minutes\":"<<p.minutes
      <<",\"vm_name\":\""<<esc(cfg.name)<<"\",\"cpus\":"<<settings.cpus
      <<",\"memory_mib\":"<<settings.ram_mb<<",\"display_mode\":\""<<settings.display_mode
      <<"\",\"storage\":"<<lsm::runtime::storage_info_json(sinfo)<<"}";return o.str();
   }
   if(method=="POST"&&path=="/api/setup/storage/validate"){
     std::string selected=json_string(body,"path");
     if(selected.empty()){code=400;return err_json("Enter a folder path or choose one.");}
     lsm::runtime::StorageInfo info;std::string err;
     if(!lsm::runtime::inspect_storage_path(selected,info,err)){
       code=400;return "{\"ok\":false,\"error\":\""+esc(err)+"\",\"storage\":"+
         lsm::runtime::storage_info_json(info)+"}";
     }
     return ok_json(true,",\"storage\":"+lsm::runtime::storage_info_json(info));
   }
   if(method=="POST"&&path=="/api/setup/storage"){
     std::string selected=json_string(body,"path");
     if(selected.empty()){
       // Fallback for non-Qt clients: external picker. The Qt Manager
       // uses its native dialog and posts the chosen path instead.
       selected=pick_path(true);
       if(selected.empty())
         return "{\"ok\":false,\"cancelled\":true,\"error\":\"Selection cancelled, or no folder picker (zenity/kdialog) is available. Type the path instead.\"}";
     }
     std::string new_root,err;lsm::runtime::StorageInfo info;
     if(!switch_storage(selected,new_root,info,err)){code=409;return err_json(err);}
     return ok_json(true,",\"storage_path\":\""+esc(new_root)+"\",\"storage\":"+
       lsm::runtime::storage_info_json(info));
   }
   if(method=="POST"&&(path=="/api/setup/import/inspect"||path=="/api/vm/import/inspect")){
     std::string img=json_string(body,"path");
     if(img.empty()){code=400;return err_json("Choose a disk image or an LSM VM folder first.");}
     std::error_code iec;
     if(fs::is_directory(fs::path(img),iec)){
       std::vector<lsm::runtime::VmImportCandidate> candidates;std::string err;
       if(!lsm::runtime::vm_import_inspect(img,candidates,err)){code=400;return err_json(err);}
       lsm::runtime::StorageInfo sinfo;std::string serr;
       lsm::runtime::inspect_storage_path(root,sinfo,serr);
       return ok_json(true,",\"kind\":\"vm-folder\",\"candidates\":"+
         lsm::runtime::vm_import_candidates_json(candidates)+
         ",\"storage\":"+lsm::runtime::storage_info_json(sinfo)+
         ",\"storage_path\":\""+esc(root)+"\"");
     }
     lsm::runtime::DiskImageInfo info;std::string err;
     if(!lsm::runtime::disk_inspect(img,info,err)){code=400;return err_json(err);}
     lsm::runtime::StorageInfo sinfo;std::string serr;
     lsm::runtime::inspect_storage_path(root,sinfo,serr);
     uint64_t required=std::max(info.virtual_bytes,info.file_bytes);
     if(info.gzip_compressed)required=std::max(required,info.uncompressed_bytes);
     return ok_json(true,",\"kind\":\"disk-image\",\"info\":"+lsm::runtime::disk_info_json(info)+
       ",\"required_bytes\":"+std::to_string(required)+
       ",\"storage\":"+lsm::runtime::storage_info_json(sinfo)+
       ",\"storage_path\":\""+esc(root)+"\"");
   }
   if(method=="POST"&&(path=="/api/setup/import"||path=="/api/vm/import")){
     build_cfg();std::string err;
     if(!start_import(body,err)){code=400;return err_json(err);}
     return ok_json(true,",\"mode\":\"import\"");
   }
   if(method=="POST"&&path=="/api/setup/csr/restore"){
     lsm::runtime::TemporaryCsrState st;
     if(!lsm::runtime::load_temporary_csr_state(root,st))
       return ok_json(true,",\"restored\":false,\"detail\":\"No temporary csr options are pending.\"");
     if(show_running(vm_show(st.vm_name))){
       code=409;return err_json("Stop the VM before restoring csr-active-config; "
         "temporary options are also restored automatically after the first boot ends.");
     }
     std::string err;bool restored=false;
     if(!lsm::runtime::restore_temporary_csr(root,err,restored)){code=409;return err_json(err);}
     return ok_json(true,std::string(",\"restored\":")+(restored?"true":"false"));
   }
   if(path=="/api/setup/progress"||path=="/api/provision/status"){
     bool import_active=false;
     {std::lock_guard<std::mutex> lk(import_job.mu);import_active=import_job.active;}
     if(import_active&&!provisioner.busy())return import_progress_json();
     return provisioner.to_json();
   }
   if(method=="POST"&&(path=="/api/setup/begin"||path=="/api/provision/start")){
     bool accepted=body.find("\"license_accepted\":true")!=std::string::npos||body.find("license_accepted=true")!=std::string::npos;
     lsm::runtime::FreshInstallSettings settings;std::string err;
     if(!lsm::runtime::parse_fresh_install_settings_json(body,settings,err)){code=400;return err_json(err);}
     lsm::runtime::CsrOptions csr;
     if(!lsm::runtime::parse_csr_options_json(body,csr,err)){
       settings.wipe_password();code=400;return err_json(err);
     }
     bool ok=provisioner.begin(accepted,std::move(settings),csr,err);
     // body holds the transient password; do not retain/log it.
     std::fill(body.begin(),body.end(),'\0');body.clear();body.shrink_to_fit();
     if(ok)return ok_json(true);code=400;return err_json(err);
   }
   if(method=="POST"&&path=="/api/setup/repair"){
     std::istringstream in(body);std::string vm_name=cfg.name;int port=cfg.ssh_forward_port;std::string v;int p=0;if(in>>v)vm_name=v;if(in>>p&&p>0&&p<65536)port=p;
     std::string err;if(provisioner.repair_first_boot(vm_name,port,err))return ok_json(true);code=400;return err_json(err);
   }
   if(method=="POST"&&path=="/api/guest/offline-repair"){
     build_cfg();
     std::string user=json_string(body,"user");
     std::string err;
     if(provisioner.offline_agent_repair(cfg.name,cfg.ssh_forward_port,user,err))
       return ok_json(true,",\"repair\":\"started\",\"progress\":\"/api/setup/progress\"");
     code=400;return err_json(err);
   }
   if(path=="/api/guest/permissions"){
     int perm=bridge.screen_recording();
     int ax=bridge.accessibility();int post=bridge.post_event();
     std::string provisioning;
     {lsm::runtime::FreshInstallState st;
      if(lsm::runtime::load_fresh_install_state(root,st))provisioning=st.screen_recording;}
     std::string guidance;
     if(ax==0||post==0)
       guidance="Mouse/keyboard input needs Accessibility permission for lsm-guest-agent. "
         "Use Repair guest integration below: LSM restarts macOS into Recovery once and grants "
         "Accessibility/PostEvent automatically (no macOS password). Alternatives: run "
         "install.command on the LSM_AGENT volume in macOS, or enable lsm-guest-agent in "
         "macOS Settings > Privacy & Security > Accessibility.";
     else if(perm==1&&ax==1)
       guidance="Screen Recording and Accessibility are granted; rootless windows show live pixels and accept input.";
     else if(perm==1)
       guidance="Screen Recording is granted. If the mouse/keyboard does not work in rootless windows, Accessibility is not granted yet (older guest agent): use Repair guest integration below (one Recovery restart, no macOS password), run install.command on the LSM_AGENT volume, or enable lsm-guest-agent in Privacy & Security > Accessibility.";
     else if(provisioning=="needs_user")
       guidance="Automatic grant did not complete. In macOS Settings > Privacy & Security > Screen & System Audio Recording, enable lsm-guest-agent. LSM detects the grant automatically.";
     else
       guidance="LSM grants Screen Recording and Accessibility automatically during setup. For an imported macOS, use Repair guest integration below (one Recovery restart, no macOS password), run install.command on the LSM_AGENT volume, or enable lsm-guest-agent under Privacy & Security.";
     std::ostringstream o;o<<"{\"agent_connected\":"<<(bridge.is_connected()?"true":"false")
       <<",\"screen_recording\":\""<<(perm==1?"granted":perm==0?"denied":"unknown")<<"\""
       <<",\"accessibility\":\""<<(ax==1?"granted":ax==0?"denied":"unknown")<<"\""
       <<",\"post_event\":\""<<(post==1?"granted":post==0?"denied":"unknown")<<"\""
       <<",\"provisioning\":\""<<esc(provisioning)<<"\""
       <<",\"agent_name\":\"lsm-guest-agent\""
       <<",\"agent_version\":\""<<esc(bridge.agent_version())<<"\""
       <<",\"guidance\":\""<<esc(guidance)<<"\"}";
     return o.str();
   }
   if(path=="/api/vms"){
     build_cfg();std::ostringstream o;o<<"{\"ok\":true,\"current\":\""<<esc(cfg.name)<<"\",\"vms\":[";
     bool first=true;std::error_code ec;
     fs::path vms=fs::path(root)/"runtime"/"reims-ctl"/"vms";
     for(auto& e:fs::directory_iterator(vms,ec)){
       if(!e.is_directory(ec))continue;
       std::string name=e.path().filename().string();if(!valid_vm_name(name))continue;
       std::string show=vm_show(name);bool running=show_running(show);
       bool headless=running&&show.find("running headless")!=std::string::npos;
       if(!first)o<<",";first=false;
       o<<"{\"name\":\""<<esc(name)<<"\",\"current\":"<<(name==cfg.name?"true":"false")
        <<",\"state\":\""<<(running?(headless?"running_headless":"running"):"stopped")<<"\"}";
     }
     o<<"]}";return o.str();
   }
   if(path=="/api/vm/settings"&&method=="GET"){
     build_cfg();std::string name=query_get(query,"name");if(name.empty())name=cfg.name;
     return vm_settings_json(name,code);
   }
   if(path=="/api/vm/settings"&&method=="POST"){
     build_cfg();std::string name=query_get(query,"name");if(name.empty())name=cfg.name;
     if(!valid_vm_name(name)){code=400;return err_json("invalid VM name");}
     fs::path dir=vm_dir_for(name);if(!fs::is_directory(dir)){code=404;return err_json("VM not found: "+name);}
     auto kv=parse_kv(body);
     std::string show=vm_show(name);bool running=show_running(show);
     if(kv.count("display_mode")){
       if(kv["display_mode"]!="window"&&kv["display_mode"]!="desktop"){code=400;return err_json("display mode must be window or desktop");}
       if(name==cfg.name)set_display_mode(kv["display_mode"]);
       else if(!save_vm_display_mode(name,kv["display_mode"])){code=500;return err_json("could not save VM display mode");}
     }
     if(kv.count("rootless_backend")){
       std::string backend=kv["rootless_backend"];
       if(backend!="auto"&&backend!="x11"&&backend!="wayland"){
         code=400;return err_json("rootless backend must be auto, x11 or wayland");
       }
       settings.rootless_backend=backend;save_settings();
       if(settings.display_mode=="window")ensure_compositor();
     }
     if(kv.count("rootless_scale")){
       std::string scale=kv["rootless_scale"];
       double v=std::atof(scale.c_str());
       if(scale!="auto"&&(v<0.5||v>3)){code=400;return err_json("rootless scale must be auto or 0.5-3");}
       settings.rootless_scale=scale;save_settings();
       compositor.set_scale_pref(scale);compositor.refresh_windows();
     }
     if(kv.count("guest_performance")){
      std::string mode=kv["guest_performance"];
      if(mode!="off"&&mode!="balanced"&&mode!="performance"){
        code=400;return err_json("guest performance must be off, balanced or performance");
      }
      settings.guest_performance=mode;save_settings();
      send_guest_performance();
    }
    if(kv.count("cpu_pinning")){
      std::string v=kv["cpu_pinning"];
      if(v!="on"&&v!="off"){code=400;return err_json("cpu pinning must be on or off");}
      settings.cpu_pinning=(v=="on");save_settings();
      apply_cpu_pinning(true);
    }
    if(kv.count("guest_resolution")){
      // Guest framebuffer size in vm.toml [display]. 3840x2160 lets
      // macOS pick a HiDPI "looks like 1920x1080" mode, which is what
      // makes rootless capture truly sharp on a scaled host display;
      // at 1920x1080 the guest is 1x and WindowServer upscales.
      std::string res=kv["guest_resolution"];
      static const char* allowed[]={"1280x720","1600x900","1920x1080",
        "2560x1440","3200x1800","3840x2160"};
      bool ok=false;for(auto a:allowed)if(res==a)ok=true;
      if(!ok){code=400;return err_json("guest resolution must be one of 1280x720, 1600x900, 1920x1080, 2560x1440, 3200x1800, 3840x2160");}
      fs::path toml_path=dir/"vm.toml";
      std::string toml=read_file(toml_path);
      if(toml.empty()){code=409;return err_json("vm.toml not found for "+name);}
      std::string backup=toml_path.string()+".bak-resolution-"+
        std::to_string(static_cast<long long>(std::time(nullptr)));
      {std::ofstream b(backup,std::ios::trunc);b<<toml;}
      std::string out;bool in_display=false,done=false;
      std::istringstream lines(toml);std::string line;
      while(std::getline(lines,line)){
        std::string t=line;
        if(t=="[display]")in_display=true;
        else if(!t.empty()&&t[0]=='[')in_display=false;
        if(in_display&&!done&&t.rfind("resolution",0)==0){
          line="resolution = \""+res+"\"";done=true;
        }
        out+=line+"\n";
      }
      if(!done)out+="\n[display]\nresolution = \""+res+"\"\n";
      fs::path tmp=toml_path;tmp+=".tmp-lsm";
      {std::ofstream f(tmp,std::ios::trunc);f<<out;if(!f){code=500;return err_json("could not write vm.toml");}}
      std::error_code ec;fs::rename(tmp,toml_path,ec);
      if(ec){code=500;return err_json("could not replace vm.toml");}
    }
    if(kv.count("guest_refresh_rate")){
      // Guest display refresh rate in vm.toml [display] refresh_rate.
      // A rate above the 60 Hz host panel (reims-vgpu LSM patch lets
      // the set rate stand above the screen's) keeps WindowServer
      // work from quantizing rootless capture to ~30 fps: measured
      // presented rAF target (Wayland, density 1.0) 30-35 fps at
      // 60 Hz, 41-48 at 120 Hz, 46-50 at 240 Hz, so 240 is the
      // recommended setting. "auto" clears it back to the host
      // screen's rate.
      std::string rate=kv["guest_refresh_rate"];
      static const char* allowed[]={"auto","60","90","120","144","240"};
      bool ok=false;for(auto a:allowed)if(rate==a)ok=true;
      if(!ok){code=400;return err_json("guest refresh rate must be one of auto, 60, 90, 120, 144, 240");}
      std::string out;int rc=provisioner.reims("set "+name+" --refresh-rate "+rate,&out);
      if(rc!=0){code=409;return err_json("Could not save guest refresh rate: "+failure_detail(out,rc,"LSM runtime set"));}
    }
    if(kv.count("cpus")||kv.count("memory_mib")){
       std::string toml=read_file(dir/"vm.toml");
       auto toml_ll=[&](const std::string& k,long long fallback){
         long long v=fallback;return parse_ll(toml_value(toml,k),v)?v:fallback;
       };
       long long cpus=name==cfg.name?settings.cpus:toml_ll("cpus",settings.cpus);
       long long memory=name==cfg.name?settings.ram_mb:toml_ll("memory_mib",settings.ram_mb);
       if((kv.count("cpus")&&!parse_ll(kv["cpus"],cpus))||
          (kv.count("memory_mib")&&!parse_ll(kv["memory_mib"],memory))){
         code=400;return err_json("CPU and memory values must be integers");
       }
       if(cpus<1||cpus>64||memory<1024||memory>262144){code=400;return err_json("CPU or memory value is out of range");}
       std::string out;int rc=provisioner.reims("set "+name+" --cpus "+std::to_string(cpus)+" --memory "+std::to_string(memory)+"M",&out);
       if(rc!=0){code=409;return err_json("Could not save CPU/memory: "+failure_detail(out,rc,"LSM runtime set"));}
       if(name==cfg.name){settings.cpus=static_cast<uint32_t>(cpus);settings.ram_mb=static_cast<uint32_t>(memory);save_settings();build_cfg();}
     }
     if(kv.count("hdd_gib")){
       if(running){code=409;return err_json("Stop the VM before changing virtual HDD capacity.");}
       long long gib_ll=0;
       if(!parse_ll(kv["hdd_gib"],gib_ll)||gib_ll<8||gib_ll>16384){code=400;return err_json("virtual HDD capacity must be between 8 and 16384 GiB");}
       uint64_t gib=static_cast<uint64_t>(gib_ll);
       lsm::runtime::DiskImageInfo disk;std::string err;
       if(!lsm::runtime::disk_inspect((dir/"disk.qcow2").string(),disk,err)){code=409;return err_json(err);}
       bool shrink=gib*(1ull<<30)<disk.virtual_bytes;
       if(shrink&&kv["confirm_shrink"]!="shrink"){code=409;return err_json("HDD shrink requires confirm_shrink=shrink");}
       std::string note;
       if(!lsm::runtime::disk_resize((dir/"disk.qcow2").string(),gib*(1ull<<30),shrink,note,err)){code=409;return err_json(err);}
       return ok_json(true,",\"note\":\""+esc(note)+"\",\"applies\":\"stopped-only\"");
     }
     return vm_settings_json(name,code);
   }
   if(path=="/api/vm/sip"&&method=="GET"){
     build_cfg();std::string name=query_get(query,"name");if(name.empty())name=cfg.name;
     if(!valid_vm_name(name)){code=400;return err_json("invalid VM name");}
     if(!fs::is_directory(vm_dir_for(name))){code=404;return err_json("VM not found: "+name);}
     bool running=show_running(vm_show(name));
     return "{\"ok\":true,\"name\":\""+esc(name)+"\",\"sip\":"+sip_status_json(name,running)+"}";
   }
   if(path=="/api/vm/sip"&&method=="POST"){
     build_cfg();std::string name=query_get(query,"name");if(name.empty())name=cfg.name;
     if(!valid_vm_name(name)){code=400;return err_json("invalid VM name");}
     fs::path dir=vm_dir_for(name);
     if(!fs::is_directory(dir)){code=404;return err_json("VM not found: "+name);}
     if(!fs::exists(dir/"opencore.qcow2")){code=409;return err_json("VM '"+name+"' has no opencore.qcow2; SIP settings cannot be changed.");}
     lsm::runtime::CsrOptions csr;std::string err;
     if(!lsm::runtime::parse_csr_options_json(body,csr,err)){code=400;return err_json(err);}
     std::string apply_when=json_string(body,"apply_when");
     if(apply_when.empty())apply_when="next_start";
     if(apply_when!="now"&&apply_when!="next_start"){code=400;return err_json("apply_when must be now or next_start");}
     bool running=show_running(vm_show(name));
     std::string oc=(dir/"opencore.qcow2").string();
     lsm::runtime::TemporaryCsrState st;
     if(running){
       if(apply_when=="now"){
         code=409;
         return "{\"ok\":false,\"needs_stop\":true,\"error\":\"VM '"+esc(name)+
           "' is running. Stop it to apply SIP settings now, or queue them for the next start.\"}";
       }
       if(!lsm::runtime::queue_temporary_csr(root,name,oc,csr,st,err)){
         code=409;return err_json("Could not queue SIP settings for "+name+": "+err);
       }
       return ok_json(true,",\"queued\":true,\"applies\":\"next-start\",\"sip\":"+sip_status_json(name,true));
     }
     if(!lsm::runtime::apply_temporary_csr(root,name,oc,csr,st,err)){
       code=409;return err_json("Could not apply SIP settings to "+name+": "+err);
     }
     return ok_json(true,",\"queued\":false,\"applies\":\"next-start\",\"backup_path\":\""+
       esc(st.backup_path)+"\",\"sip\":"+sip_status_json(name,false));
   }
   if(path=="/api/vm/sip/restore"&&method=="POST"){
     build_cfg();std::string name=query_get(query,"name");if(name.empty())name=cfg.name;
     if(!valid_vm_name(name)){code=400;return err_json("invalid VM name");}
     fs::path dir=vm_dir_for(name);
     if(!fs::is_directory(dir)){code=404;return err_json("VM not found: "+name);}
     std::string apply_when=json_string(body,"apply_when");
     if(apply_when.empty())apply_when="next_start";
     bool running=show_running(vm_show(name));
     std::string oc=(dir/"opencore.qcow2").string();
     std::string err;
     if(running){
       if(apply_when=="now"){
         code=409;
         return "{\"ok\":false,\"needs_stop\":true,\"error\":\"VM '"+esc(name)+
           "' is running. Stop it to restore SIP settings now, or queue the restore for the next start.\"}";
       }
       lsm::runtime::TemporaryCsrState st;
       if(!lsm::runtime::queue_csr_restore(root,name,oc,st,err)){
         code=409;return err_json("Could not queue SIP restore for "+name+": "+err);
       }
       return ok_json(true,",\"queued\":true,\"applies\":\"next-start\",\"sip\":"+sip_status_json(name,true));
     }
     bool restored=false;
     lsm::runtime::TemporaryCsrState st;
     if(lsm::runtime::load_temporary_csr_state(root,name,st)){
       if(!lsm::runtime::restore_recorded_csr(root,name,err,restored)){
         code=409;return err_json("Could not restore SIP settings for "+name+": "+err);
       }
     }else{
       // No recorded originals: restore SIP fully on from the newest
       // backup's values when one exists, else just csr=0.
       uint32_t target_csr=0;std::string target_boot;bool have_target=false;
       std::error_code ec;std::string newest;fs::file_time_type newest_time{};
       for(auto& e:fs::directory_iterator(dir,ec)){
         std::string fn=e.path().filename().string();
         if(fn.rfind("opencore.qcow2.bak",0)!=0)continue;
         auto t=e.last_write_time(ec);if(ec)continue;
         if(newest.empty()||t>newest_time){newest=e.path().string();newest_time=t;}
       }
       if(!newest.empty()){
         bool present=false;
         if(lsm::runtime::opencore_read_csr_qcow2(newest,target_csr,present,err)&&
            lsm::runtime::opencore_read_boot_args_qcow2(newest,target_boot,present,err))
           have_target=true;
       }
       lsm::runtime::CsrOptions csr;
       csr.profile=csr_profile_for(target_csr);csr.value=target_csr;
       csr.temporary=false;csr.boot_args=target_boot;
       csr.boot_args_set=have_target;csr.boot_args_confirmed=true;
       if(!lsm::runtime::apply_temporary_csr(root,name,oc,csr,st,err)){
         code=409;return err_json("Could not restore SIP settings for "+name+": "+err);
       }
       lsm::runtime::clear_temporary_csr_state(root,name);
       restored=true;
     }
     return ok_json(true,std::string(",\"queued\":false,\"restored\":")+
       (restored?"true":"false")+",\"applies\":\"next-start\",\"sip\":"+
       sip_status_json(name,false));
   }
   if(method=="POST"&&path=="/api/vm/action"){
     build_cfg();std::string name=query_get(query,"name");if(name.empty())name=cfg.name;
     if(!valid_vm_name(name)){code=400;return err_json("invalid VM name");}
     auto kv=parse_kv(body);std::string action=kv["action"];
     std::string show=vm_show(name);bool running=show_running(show);
     bool headless=running&&show.find("running headless")!=std::string::npos;
     std::string out;int rc=0;
     if(!running&&(action=="start"||action=="desktop"||action=="restart")){
       std::string sip_err;
       if(!apply_pending_sip(name,sip_err)){
         code=409;return err_json("Queued SIP settings could not be applied before starting "+name+": "+sip_err);
       }
     }
     if(action=="start"){
       if(running)return ok_json(true,",\"action\":\"already_running\"");
       rc=provisioner.reims("start "+name,&out);
     }else if(action=="desktop"){
       if(name==cfg.name){
         // Reuse the Mac Apps desktop-open semantics for the current VM.
         body=kv["restart_if_headless"]=="true"?"{\"restart_if_headless\":true}":"{}";
         return handle("POST","/api/desktop/open","",body,code,type);
       }
       if(running&&!headless)return ok_json(true,",\"action\":\"already_open\"");
       if(running&&headless){
         if(kv["restart_if_headless"]!="true"){code=409;return "{\"ok\":false,\"needs_restart\":true,\"error\":\"VM is running headless; restart it to open the desktop.\"}";}
         rc=provisioner.reims("stop "+name,&out);
         if(rc==0&&!wait_vm_stopped(name)){code=409;return err_json("VM did not stop in time; desktop was not opened.");}
         if(rc==0)rc=provisioner.reims("start "+name,&out);
       }else rc=provisioner.reims("start "+name,&out);
     }else if(action=="stop"){
       if(!running)return ok_json(true,",\"action\":\"already_stopped\"");
       if(name==cfg.name){
         if(!stop_current_vm(100)){code=409;return err_json("could not stop macOS");}
         return ok_json(true,",\"action\":\"stop\"");
       }
       rc=provisioner.reims("stop "+name,&out);
     }else if(action=="restart"){
       if(running){rc=provisioner.reims("stop "+name,&out);}
       if(rc==0&&running&&!wait_vm_stopped(name)){code=409;return err_json("VM did not stop in time; restart was not completed.");}
       if(rc==0)rc=provisioner.reims("start "+name,&out);
     }else{code=400;return err_json("action must be start, stop, restart, or desktop");}
     if(rc!=0){code=409;return err_json("VM "+action+" failed for "+name+": "+failure_detail(out,rc,"LSM runtime "+action));}
     if(name==cfg.name){
       if(action=="stop")compositor.clear_windows();
       else {
         compositor.clear_windows();ensure_hostfwds(20);
         if(settings.display_mode=="window"){
           desktop_window_set_visible(false);ensure_compositor();
         }else{
           compositor.set_windows_visible(false);
           desktop_window_set_visible(true);
         }
         send_rootless_visible();
       }
     }
     return ok_json(true,",\"action\":\""+esc(action)+"\"");
   }

   if(method=="GET"&&path=="/api/vm/export-info"){
     build_cfg();std::string name=query_get(query,"name");if(name.empty())name=cfg.name;
     std::string dest=query_get(query,"dest");
     bool include_runtime=query_get(query,"include_runtime")!="0";
     lsm::runtime::VmExportInfo info;std::string err;
     if(!lsm::runtime::vm_export_inspect(root,name,dest,include_runtime,info,err)){
       code=409;return err_json(err);
     }
     std::ostringstream o;
     o<<"{\"ok\":true,\"name\":\""<<esc(info.name)
      <<"\",\"source_dir\":\""<<esc(info.source_dir)
      <<"\",\"dest_dir\":\""<<esc(info.dest_dir)
      <<"\",\"required_bytes\":"<<info.required_bytes
      <<",\"free_bytes\":"<<info.free_bytes
      <<",\"include_runtime\":"<<(info.include_runtime?"true":"false")
      <<",\"running\":"<<((info.running||show_running(vm_show(name)))?"true":"false")
      <<",\"warnings\":[";
     for(size_t i=0;i<info.warnings.size();++i){
       if(i)o<<",";
       o<<"\""<<esc(info.warnings[i])<<"\"";
     }
     o<<"]}";
     return o.str();
   }
   if(method=="POST"&&path=="/api/vm/export"){
     build_cfg();std::string name=query_get(query,"name");if(name.empty())name=cfg.name;
     std::string dest=json_string(body,"dest");
     bool include_runtime=json_bool(body,"include_runtime",true);
     {std::lock_guard<std::mutex> lk(export_job.mu);
      if(export_job.running){code=409;return err_json("An export is already running.");}}
     lsm::runtime::VmExportInfo info;std::string err;
     if(!lsm::runtime::vm_export_inspect(root,name,dest,include_runtime,info,err)){
       code=409;return err_json(err);
     }
     if(info.running||show_running(vm_show(name))){
       code=409;return err_json("VM '"+name+"' is running; stop it before exporting so the disk copy is consistent.");
     }
     if(export_thread.joinable())export_thread.join();
     {
       std::lock_guard<std::mutex> lk(export_job.mu);
       export_job.active=true;export_job.running=true;export_job.failed=false;
       export_job.ready=false;export_job.error.clear();export_job.vm_name=name;
       export_job.dest_dir=info.dest_dir;export_job.title="Exporting VM";
       export_job.detail="Copying '"+name+"' to "+info.dest_dir;
       export_job.started=static_cast<int64_t>(std::time(nullptr));
     }
     export_thread=std::thread([this,name,dest,include_runtime]{
       lsm::runtime::VmExportOptions opt;opt.include_runtime=include_runtime;
       lsm::runtime::VmExportResult res;std::string err;
       bool ok=lsm::runtime::vm_export_copy(root,name,dest,opt,
         [this](const std::string& line){
           std::lock_guard<std::mutex> lk(export_job.mu);
           export_job.detail=line;
         },res,err);
       std::lock_guard<std::mutex> lk(export_job.mu);
       export_job.running=false;export_job.ready=ok;export_job.failed=!ok;
       export_job.title=ok?"Export complete":"Export failed";
       export_job.detail=ok?("Exported to "+res.dest_dir+
         ". Import it later with LSM VM folder import."):err;
       export_job.error=ok?"":err;
       if(ok)export_job.dest_dir=res.dest_dir;
     });
     return ok_json(true,",\"dest_dir\":\""+esc(info.dest_dir)+
                         "\",\"required_bytes\":"+std::to_string(info.required_bytes)+
                         ",\"free_bytes\":"+std::to_string(info.free_bytes));
   }
   if(method=="GET"&&path=="/api/vm/export/progress"){
     std::lock_guard<std::mutex> lk(export_job.mu);
     std::ostringstream o;
     o<<"{\"ok\":true,\"active\":"<<(export_job.active?"true":"false")
      <<",\"running\":"<<(export_job.running?"true":"false")
      <<",\"ready\":"<<(export_job.ready?"true":"false")
      <<",\"failed\":"<<(export_job.failed?"true":"false")
      <<",\"vm_name\":\""<<esc(export_job.vm_name)
      <<"\",\"dest_dir\":\""<<esc(export_job.dest_dir)
      <<"\",\"title\":\""<<esc(export_job.title)
      <<"\",\"detail\":\""<<esc(export_job.detail)
      <<"\",\"error\":\""<<esc(export_job.error)
      <<"\",\"elapsed_sec\":"<<(export_job.started?std::max<int64_t>(0,static_cast<int64_t>(std::time(nullptr))-export_job.started):0)
      <<"}";
     return o.str();
   }
   if(method=="GET"&&path=="/api/vm/delete-info"){
     build_cfg();std::string name=query_get(query,"name");if(name.empty())name=cfg.name;
     lsm::runtime::VmDeleteInfo info;std::string err;
     if(!lsm::runtime::vm_delete_inspect(root,name,info,err)){
       code=err.rfind("VM not found",0)==0?404:409;return err_json(err);
     }
     std::ostringstream o;
     o<<"{\"ok\":true,\"name\":\""<<esc(info.name)<<"\",\"path\":\""<<esc(info.path)
      <<"\",\"bytes\":"<<info.total_bytes
      <<",\"running\":"<<((info.running||show_running(vm_show(name)))?"true":"false")
      <<",\"current\":"<<(name==cfg.name?"true":"false")<<",\"warnings\":[";
     for(size_t i=0;i<info.warnings.size();++i){
       if(i)o<<",";
       o<<"\""<<esc(info.warnings[i])<<"\"";
     }
     o<<"]}";
     return o.str();
   }
   if(method=="POST"&&path=="/api/vm/delete"){
     build_cfg();std::string name=query_get(query,"name");if(name.empty())name=cfg.name;
     auto kv=parse_kv(body);
     return delete_vm(name,kv["confirm_name"],
                      kv["stop_if_running"]=="true",code);
   }
   if(method=="POST"&&path=="/api/vm/agent-iso"){
     build_cfg();std::string name=query_get(query,"name");if(name.empty())name=cfg.name;
     if(!valid_vm_name(name)){code=400;return err_json("invalid VM name");}
     auto kv=parse_kv(body);std::string action=kv["action"];
     if(action!="build"&&action!="mount"&&action!="unmount"&&action!="status"){code=400;return err_json("action must be build, mount, unmount, or status");}
     {std::string repair_error;
      provisioner.set_root(root);provisioner.set_vm_name(name);
      if(!provisioner.ensure_runtime(repair_error)){code=409;return err_json(repair_error);}}
     fs::path script=exe_dir()/".."/"share"/"lsm"/"agent-iso.sh";
     if(!fs::exists(script))script=fs::path(root)/"share"/"lsm"/"agent-iso.sh";
     if(!fs::exists(script))script=fs::path(lsm::core::linux_home_dir())/".local/share/lsm/agent-iso.sh";
     if(!fs::exists(script)){code=409;return err_json("agent-iso.sh is not installed");}
     std::string out;
     int rc=run_argv({"/bin/sh","-c","LSM_ROOT=\"$1\" LSM_VM_NAME=\"$2\" sh \"$3\" \"$4\"","lsm-agent-iso",root,name,script.string(),action},&out);
     if(rc!=0){code=409;return err_json("Agent ISO "+action+" failed for "+name+": "+failure_detail(out,rc,"agent-iso.sh "+action));}
     return ok_json(true,",\"action\":\""+esc(action)+"\",\"output\":\""+esc(out)+"\",\"applies\":\"next-start\""
       ",\"auto_run_in_macos\":false"
       ",\"install_routes\":[\"ssh: lsm guest-agent install (Remote Login + LSM_GUEST_SSH_TARGET)\",\"iso: double-click install.command on the LSM_AGENT volume\"]");
   }
   if(path=="/api/vm/status"){
     build_cfg();
     auto st=vm.status(bridge.is_connected());
     std::string state=vm_state_name(st.state);
     long long pid=st.pid;
     bool qmp=st.qmp_reachable;
     long long cpus=settings.cpus,memory=settings.ram_mb;
     fs::path dir=vm_dir_for(cfg.name);
     std::string toml=read_file(dir/"vm.toml");
     long long parsed=0;
     if(parse_ll(toml_value(toml,"cpus"),parsed))cpus=parsed;
     if(parse_ll(toml_value(toml,"memory_mib"),parsed))memory=parsed;
     if(pid==0&&fs::is_directory(dir)){
       std::string show=vm_show(cfg.name);
       if(show_running(show)){
         state=bridge.is_connected()?"ready":"booting";
         std::string pid_text=read_file(dir/"qemu.pid");
         long long external_pid=0;
         if(parse_ll(pid_text.substr(0,pid_text.find_first_of("\r\n")),external_pid)&&external_pid>0&&::kill(static_cast<pid_t>(external_pid),0)==0)
           pid=external_pid;
         std::string resp;
         qmp=vm.send_qmp_command("{\"execute\":\"query-status\"}",resp);
       }else if(!fs::exists(cfg.system_disk)){
         state="not_installed";
       }else if(state=="not_installed"){
         // Disk exists but this daemon never started the VM (e.g. it
         // stopped while lsmd was restarted): that is stopped, not
         // not_installed.
         state="stopped";
       }
     }
     std::ostringstream o;
     o<<"{\"state\":\""<<state<<"\",\"pid\":"<<pid<<",\"exit_code\":"<<st.last_exit_code
      <<",\"uptime_ms\":"<<st.uptime_ms<<",\"qmp_reachable\":"<<(qmp?"true":"false")
      <<",\"guest_connected\":"<<(bridge.is_connected()?"true":"false")<<",\"open_windows\":"<<compositor.list_windows().size()
      <<",\"last_error\":\""<<esc(st.last_error)<<"\",\"qemu_log_tail\":\""<<esc(vm.read_qemu_log_tail(25))
      <<"\",\"vcpus\":"<<cpus<<",\"ram_mb\":"<<memory<<",\"working_set_mb\":0,\"platform\":\"linux\"}";return o.str();
   }
   if(path=="/api/vm/log"){type="text/plain; charset=utf-8";return vm.read_qemu_log_tail(200);}
   if(path=="/api/vm/cmdline"){type="text/plain; charset=utf-8";build_cfg();return vm.build_qemu_command(cfg);}
   if(method=="POST"&&path=="/api/desktop/open"){
     build_cfg();
     if(!fs::exists(cfg.system_disk)||!fs::exists(cfg.opencore_disk)){
       code=409;return err_json("macOS is not installed yet. Finish setup before opening the desktop.");
     }
     set_display_mode("desktop");
     std::string show;int show_rc=provisioner.reims("show "+cfg.name,&show);
     if(show_rc!=0){code=409;return err_json("Could not open the macOS desktop for "+cfg.name+": "+failure_detail(show,show_rc,"LSM runtime show"));}
     bool running=show.find("state         running")!=std::string::npos||show.find("state running")!=std::string::npos;
     bool headless=running&&show.find("running headless")!=std::string::npos;
     auto start_desktop=[&](const std::string& action)->std::string{
       {std::string sip_err;
        if(!apply_pending_sip(cfg.name,sip_err)){
          code=409;return err_json("Queued SIP settings could not be applied before starting "+cfg.name+": "+sip_err);}}
       std::string ignored;provisioner.reims("set "+cfg.name+" --ssh-port "+std::to_string(cfg.ssh_forward_port),&ignored);
       std::string out;int rc=provisioner.reims("start "+cfg.name,&out);
       if(rc!=0){code=409;return err_json("Could not start the macOS desktop for "+cfg.name+": "+failure_detail(out,rc,"LSM runtime start"));}
       compositor.clear_windows();
       ensure_hostfwds(20);
       return ok_json(true,",\"display_mode\":\"desktop\",\"action\":\""+action+"\"");
     };
     if(!running)return start_desktop("started");
     wake_vm_best_effort();
     if(!headless){
       bool raised=false;
       for(const char* tool:{"kdotool","wmctrl","xdotool"}){
         if(!has_cmd(tool))continue;
         std::vector<std::string> argv;
         if(std::string(tool)=="kdotool")argv={tool,"search","--name",cfg.name,"windowactivate"};
         else if(std::string(tool)=="wmctrl")argv={tool,"-a",cfg.name};
         else argv={tool,"search","--name",cfg.name,"windowactivate"};
         if(run_argv(argv)==0){raised=true;break;}
       }
       return ok_json(true,std::string(",\"display_mode\":\"desktop\",\"action\":\"already_open\",\"raised\":")+(raised?"true":"false"));
     }
     bool restart=body.find("\"restart_if_headless\":true")!=std::string::npos||body.find("restart_if_headless=true")!=std::string::npos;
     if(!restart){
       code=409;
       return "{\"ok\":false,\"needs_restart\":true,\"display_mode\":\"desktop\",\"error\":\"macOS is running headless; restart it to open the full desktop window.\"}";
     }
     std::string out;int rc=provisioner.reims("stop "+cfg.name,&out);
     if(rc!=0){code=409;return err_json("Could not stop "+cfg.name+" to open the desktop: "+failure_detail(out,rc,"LSM runtime stop"));}
     for(int i=0;i<100;++i){
       std::string s;provisioner.reims("show "+cfg.name,&s);
       if(s.find("state         running")==std::string::npos&&s.find("state running")==std::string::npos)break;
       std::this_thread::sleep_for(std::chrono::seconds(1));
       if(i==99){code=409;return err_json("macOS did not stop in time; the desktop was not opened.");}
     }
     return start_desktop("restarted");
   }
   if(method=="POST"&&path=="/api/vm/start"){
     build_cfg();
     settings.display_mode=vm_display_mode(cfg.name,false,settings.display_mode=="window");
     if(settings.display_mode=="window")ensure_compositor();
     else compositor.set_windows_visible(false);
     {lsm::core::QmpUnixClient qmp(cfg.qmp_socket);std::string resp;
      if(qmp.execute("{\"execute\":\"cont\"}",resp,1500)){
        add_hostfwds();
        return ok_json(true,",\"action\":\"already_running\"");
      }}
     // reims-ctl VM present: desktop mode opens the full macOS desktop
     // window; window mode starts headless and apps appear rootless via
     // the guest bridge/compositor.
     if(fs::exists(cfg.system_disk)&&fs::exists(cfg.opencore_disk)){
       {std::string sip_err;
        if(!apply_pending_sip(cfg.name,sip_err)){
          code=409;return err_json("Queued SIP settings could not be applied before starting "+cfg.name+": "+sip_err);}}
       std::string ignored;provisioner.reims("set "+cfg.name+" --ssh-port "+std::to_string(cfg.ssh_forward_port),&ignored);
       std::string out;std::string args="start "+cfg.name;
       int rc=provisioner.reims(args,&out);
       if(rc==0){
         compositor.clear_windows();
         bool fwd=ensure_hostfwds(20);
         return ok_json(true,",\"display_mode\":\""+settings.display_mode
           +"\",\"agent_forward\":"+(fwd?"true":"false"));
       }
       code=409;return err_json("Could not start "+cfg.name+": "+failure_detail(out,rc,"LSM runtime start"));
     }
     std::string err;
     if(vm.start(cfg,err)){compositor.clear_windows();ensure_hostfwds(20);return ok_json(true);}
     code=409;return err_json(err);
   }
   if(method=="POST"&&path=="/api/vm/sleep"){
     std::string resp;bool ok=vm.send_qmp_command("{\"execute\":\"stop\"}",resp);
     if(!ok){code=409;return err_json("QMP stop failed; macOS is not running through LSM.");}return ok_json(true);
   }
   if(method=="POST"&&path=="/api/vm/stop"){
     // The reims VM's QEMU is not a child of lsmd, so VmManager alone
     // cannot stop it (measured: ok=true while the VM ran on >90s).
     if(!stop_current_vm(100)){code=409;return err_json("could not stop macOS");}return ok_json(true);
   }
   if(method=="POST"&&path=="/api/vm/compact"){
     if(vm.status().pid){code=409;return err_json("Stop macOS before compacting its disk.");}
     if(!has_cmd("qemu-img")||!fs::exists(cfg.system_disk)){code=409;return err_json("qemu-img or macOS disk is missing.");}
     fs::path disk=cfg.system_disk;fs::path tmp=disk.string()+".compact.tmp";fs::path backup=disk.string()+".pre-compact";
     std::string out;int rc=run_argv({"qemu-img","convert","-O","qcow2",disk.string(),tmp.string()},&out);
     if(rc!=0){std::error_code ec;fs::remove(tmp,ec);code=500;return err_json("qemu-img convert failed: "+out);}
     rc=run_argv({"qemu-img","check",tmp.string()},&out);
     if(rc!=0){std::error_code ec;fs::remove(tmp,ec);code=500;return err_json("compacted disk check failed: "+out);}
     std::error_code ec;fs::rename(disk,backup,ec);if(ec){code=500;return err_json("could not back up original disk");}
     fs::rename(tmp,disk,ec);if(ec){fs::rename(backup,disk,ec);code=500;return err_json("could not install compacted disk; original restored");}
     return ok_json(true,",\"backup\":\""+esc(backup.string())+"\"");
   }

   if(method=="GET"&&path=="/api/guest-session/status"){
     auto st=vm.status(bridge.is_connected());
     auto hs=lsm::runtime::guest_session_host_status(root,cfg.ssh_forward_port);
     return lsm::runtime::guest_session_status_json(hs,bridge.is_connected(),st.pid,vm_state_name(st.state));
   }
   if(method=="POST"&&(path=="/api/guest-session/enable"||path=="/api/guest-session/disable")){
     // Deliberately no password/body handling here: enable/disable must run
     // interactively so sudo/account prompts stay inside macOS.
     code=409;
     return err_json(path.find("enable")!=std::string::npos
       ? "Fresh installs configure auto-login automatically. For an imported disk, run 'lsm guest-session enable' in a Linux terminal; it prompts inside macOS and passwords are not accepted by this API."
       : "Run 'lsm guest-session disable' in a Linux terminal. It restores the settings captured before enable; passwords are not accepted by this API.");
   }
   if(method=="POST"&&path=="/api/guest-session/verify"){
     std::string err;
     if(verify_guest_session(err))return ok_json(true,",\"session_ready\":true");
     code=409;return err_json(err);
   }
   if(method=="POST"&&path=="/api/guest/sim-tune"){
     std::string out,err;
     if(run_sim_tune_once(out,err))
       return ok_json(true,",\"output\":\""+esc(out)+"\"");
     code=409;return err_json(err);
   }
   if(method=="POST"&&path=="/api/guest/app-check"){
     std::string target=body;
     if(!target.empty()&&target[0]=='{'){
       std::string v=json_string(target,"app");
       if(v.empty())v=json_string(target,"id");
       if(v.empty())v=json_string(target,"path");
       target=v;
     }
     std::string resolved,out,err;
     if(run_app_check_once(target,resolved,out,err))
       return ok_json(true,",\"app\":\""+esc(resolved)+"\",\"output\":\""+esc(out)+"\"");
     code=409;return err_json(err);
   }
   if(path=="/api/windows"||path=="/api/stream/windows"){
     if(settings.display_mode!="window"||!compositor.windows_visible())return "[]";
     if(!bridge.is_connected()){compositor.clear_windows();return "[]";}
     std::ostringstream o;o<<"[";bool first=true;
     for(auto&w:compositor.list_windows()){if(!first)o<<',';first=false;
       o<<"{\"window_id\":"<<w.window_id<<",\"pid\":"<<w.pid<<",\"title\":\""<<esc(w.title)<<"\",\"x\":"<<w.x<<",\"y\":"<<w.y
        <<",\"width\":"<<w.width<<",\"height\":"<<w.height<<",\"visible\":"<<(w.visible?"true":"false")
        <<",\"focused\":"<<(w.focused?"true":"false")<<",\"frames_presented\":"<<w.frames_presented
        <<",\"monitor\":\""<<esc(w.monitor)<<"\",\"host_scale\":"<<w.host_scale
        <<",\"zoom\":"<<w.zoom<<",\"minimized\":"<<(w.minimized?"true":"false")<<",\"frame_width\":"<<w.frame_width<<",\"frame_height\":"<<w.frame_height<<"}";}
     o<<"]";return o.str();
   }
   if(method=="GET"&&path=="/api/apps")return apps_json();
   if(method=="GET"&&path=="/api/apps/status")return apps_status_json();
   if(method=="GET"&&path=="/api/apps/icon"){
     std::string png=icon_png(query_get(query,"id"));type="image/png";
     if(png.empty()){code=404;type="text/plain";return {};}return png;
   }
   if(method=="POST"&&(path=="/api/apps/install"||path=="/api/apps/import")){
     if(body.empty()){code=400;return err_json("path is required");}
     install_async(body,false);std::lock_guard<std::mutex> lk(install.mu);return ok_json(true,",\"job\":"+std::to_string(install.job));
   }
   if(method=="POST"&&path=="/api/apps/add-builtin"){
     if(body.empty()){code=400;return err_json("path is required");}
     install_async(body,true);std::lock_guard<std::mutex> lk(install.mu);return ok_json(true,",\"job\":"+std::to_string(install.job));
   }
   if(path=="/api/apps/install/status")return install_status_json();
   if(method=="POST"&&path=="/api/apps/launch"){
     std::string err,hint;if(launch_app(body,err,hint))return ok_json(true,hint.empty()?"":",\"hint\":\""+esc(hint)+"\"");
     code=409;return err_json(err);
   }

   if(method=="POST"&&path=="/api/apps/sync-guest"){
     int synced=0;std::string err;bool ok=false;
     {std::lock_guard<std::mutex> lk(mu);ok=lsm::runtime::sync_guest_apps(apps,cfg.ssh_forward_port,synced,err);}
     if(!ok){code=409;return err_json(err);}
     return ok_json(true,",\"synced\":"+std::to_string(synced)+",\"status\":"+apps_status_json());
   }
   if(method=="POST"&&path=="/api/apps/shortcut"){
     // Explicit per-app request from the launcher: the only route
     // that places a macOS app shortcut on the Linux desktop.
     lsm::runtime::AppBundleInfo info;bool found=false;
     {std::lock_guard<std::mutex> lk(mu);apps.load();found=apps.find(body,info);}
     if(!found){code=404;return err_json("app is not registered yet; refresh apps first");}
     std::string icon=info.icon_path;
     if(icon.empty()||!fs::exists(icon)){
       fs::path cached=fs::path(apps.icon_cache_dir())/(info.id+".png");
       icon=fs::exists(cached)?cached.string():"";
     }
     std::string out;
     if(!lsm::runtime::create_app_desktop_shortcut(info.name,info.id,icon,out)){
       code=500;return err_json("could not create desktop shortcut");}
     return ok_json(true,",\"path\":\""+esc(out)+"\"");
   }
   if(method=="POST"&&path=="/api/apps/remove"){
     bool ok=false;{std::lock_guard<std::mutex> lk(mu);apps.load();ok=apps.remove_app(body);}
     if(ok)lsm::runtime::remove_app_shortcuts("",body);
     return ok_json(ok);
   }
   if(method=="POST"&&path=="/api/dialog/pick-app"){
     std::string p=pick_path(false);
     if(p.empty())return "{\"ok\":false,\"cancelled\":true,\"error\":\"No file picker (zenity/kdialog) available or selection cancelled.\"}";
     return ok_json(true,",\"path\":\""+esc(p)+"\"");
   }
   if(path=="/api/settings/resources"){
     auto host=lsm::core::probe_host_system(root);
     if(method=="POST"){
       std::istringstream in(body);uint32_t cpus=0,ram=0;if(!(in>>cpus>>ram)||cpus<1||ram<1024){code=400;return err_json("expected '<cpus> <memory_mib>'");}
       settings.cpus=cpus;settings.ram_mb=ram;save_settings();build_cfg();
       {std::string o;provisioner.reims("set "+cfg.name+" --cpus "+std::to_string(cpus)+" --memory "+std::to_string(ram)+"M",&o);}
       return ok_json(true,std::string(",\"restart_needed\":")+(vm.status().pid?"true":"false"));
     }
     std::ostringstream o;o<<"{\"cpus\":"<<settings.cpus<<",\"memory_mib\":"<<settings.ram_mb
       <<",\"host_cpus\":"<<host.logical_cpus<<",\"host_mib\":"<<host.total_ram_bytes/1048576
       <<",\"max_cpus\":"<<host.logical_cpus<<",\"max_mib\":"<<host.total_ram_bytes/1048576<<"}";return o.str();
   }
   if(path=="/api/settings/display-mode"){
     if(method=="POST"){
       std::string mode=body;
       while(!mode.empty()&&(mode.back()=='\n'||mode.back()=='\r'||mode.back()==' '))mode.pop_back();
       if(mode!="window"&&mode!="desktop"){code=400;return err_json("display mode must be window or desktop");}
       set_display_mode(mode);
       bool running=vm.status().pid!=0;
       return ok_json(true,",\"display_mode\":\""+mode+"\",\"rootless_visible\":"+(mode=="window"?"true":"false")+",\"applies\":\""+(running?"immediately-seamless":"immediately")+"\"");
     }
     return "{\"display_mode\":\""+settings.display_mode+"\",\"modes\":[\"window\",\"desktop\"]}";
   }
   if(path=="/api/settings/display-backend"){
     if(method=="POST"){
       std::string backend=body;
       while(!backend.empty()&&(backend.back()=='\n'||backend.back()=='\r'||backend.back()==' '))backend.pop_back();
       if(backend!="auto"&&backend!="x11"&&backend!="wayland"){
         code=400;return err_json("rootless backend must be auto, x11 or wayland");
       }
       settings.rootless_backend=backend;save_settings();
       bool ok=true;
       if(settings.display_mode=="window")ok=ensure_compositor();
       return ok_json(ok,",\"rootless_backend\":\""+backend+
         "\",\"active\":\""+compositor.active_backend()+
         "\",\"note\":\""+esc(compositor.backend_note())+
         "\",\"applies\":\"immediately\"");
     }
     return "{\"rootless_backend\":\""+settings.rootless_backend+
       "\",\"active\":\""+compositor.active_backend()+
       "\",\"note\":\""+esc(compositor.backend_note())+
       "\",\"backends\":[\"auto\",\"x11\",\"wayland\"]}";
   }
   if(path=="/api/settings/display-scale"){
     if(method=="POST"){
       std::string scale=body;
       while(!scale.empty()&&(scale.back()=='\n'||scale.back()=='\r'||scale.back()==' '))scale.pop_back();
       double v=std::atof(scale.c_str());
       if(scale!="auto"&&(v<0.5||v>3)){code=400;return err_json("rootless scale must be auto or 0.5-3");}
       settings.rootless_scale=scale;save_settings();
       compositor.set_scale_pref(scale);compositor.refresh_windows();
       return ok_json(true,",\"rootless_scale\":\""+scale+
         "\",\"host_scale\":"+std::to_string(compositor.host_scale())+
         ",\"effective_scale\":"+std::to_string(compositor.effective_scale())+
         ",\"guest_density\":"+std::to_string(compositor.guest_density())+
         ",\"applies\":\"immediately\"");
     }
     return "{\"rootless_scale\":\""+settings.rootless_scale+
       "\",\"host_scale\":"+std::to_string(compositor.host_scale())+
       ",\"effective_scale\":"+std::to_string(compositor.effective_scale())+
       ",\"guest_density\":"+std::to_string(compositor.guest_density())+"}";
   }
   if(path=="/api/settings/ui-scale"){
     if(method=="POST"){settings.ui_scale=body.empty()?"auto":body;save_settings();
       float scale=1.0f;try{if(settings.ui_scale!="auto")scale=std::stof(settings.ui_scale)/100.0f;}catch(...){}
       compositor.set_ui_scale(scale);return ok_json(true);}
     return "{\"setting\":\""+esc(settings.ui_scale)+"\",\"scale\":100}";
   }
   if(path=="/api/settings/idle-shutdown"){
     if(method=="POST"){settings.idle_shutdown=(body.find("on")!=std::string::npos);save_settings();return ok_json(true);}
     auto host=lsm::core::probe_host_system(root);
     return std::string("{\"enabled\":")+(settings.idle_shutdown?"true":"false")+",\"host_mib\":"+std::to_string(host.total_ram_bytes/1048576)+"}";
   }
   if(path=="/api/settings/auto-start"){
     if(method=="POST"){
       bool on=body.find("on")!=std::string::npos;settings.auto_start=on;save_settings();
       fs::path unit=fs::path(lsm::core::linux_xdg_dir("XDG_CONFIG_HOME",".config"))/"systemd"/"user"/"lsmd.service";
       std::error_code ec;fs::create_directories(unit.parent_path(),ec);
       std::ofstream f(unit,std::ios::trunc);
       f<<"[Unit]\nDescription=LSM Linux daemon\nAfter=graphical-session.target\n\n[Service]\nExecStart="<<(exe_dir()/(fs::exists(exe_dir()/"lsmd")?"lsmd":"lsmd")).string()
        <<"\nRestart=on-failure\nEnvironment=LSM_ROOT="<<root<<"\n\n[Install]\nWantedBy=default.target\n";f.close();
       if(has_cmd("systemctl"))run_argv({"systemctl","--user",on?"enable":"disable","lsmd.service"});
       return ok_json(true);
     }
     return std::string("{\"enabled\":")+(settings.auto_start?"true":"false")+"}";
   }
   if(path=="/api/update/status")return updater.state_json();
   if(method=="POST"&&path=="/api/update/check"){updater.check_async();return ok_json(true);}
   if(method=="POST"&&path=="/api/update/auto"){updater.set_automatic(body.find("on")!=std::string::npos);return ok_json(true);}
   if(method=="POST"&&path=="/api/update/install"){std::string err;updater.install(err);code=409;return err_json(err);}
   if(path=="/api/share"){
     if(method=="POST"){bool on=body.find("on")!=std::string::npos;std::error_code ec;
       if(on)fs::remove(config_dir()/"share-off",ec);else{fs::create_directories(config_dir(),ec);std::ofstream(config_dir()/"share-off")<<"off\n";}
       if(webdav)webdav->set_enabled(on);return ok_json(true,std::string(",\"enabled\":")+(on?"true":"false"));}
     return std::string("{\"enabled\":")+(webdav&&webdav->enabled()?"true":"false")+",\"mac_path\":\"~/Linux\",\"guest_url\":\""+(webdav?esc(webdav->guest_url()):"")+"\"}";
   }
   if(method=="POST"&&path=="/api/fs/open"){
     fs::path shared=fs::path(root)/"fs";std::error_code ec;fs::create_directories(shared,ec);
     if(has_cmd("xdg-open")){spawn_detached({"xdg-open",shared.string()});return ok_json(true);}
     code=409;return err_json("xdg-open is not available");
   }
   if(method=="POST"&&path=="/api/diagnostics/export"){
     std::string out=diagnostics();return ok_json(true,",\"path\":\""+esc(out)+"\"");
   }
   if(path=="/api/usb/devices")return usb_devices_json();
   if(method=="POST"&&path=="/api/usb/attach")return usb_attach(body,code);
   if(method=="POST"&&path=="/api/usb/detach")return usb_detach(body,code);
   if(method=="POST"&&path=="/api/usb/grant-permission")return usb_grant_permission(code);
   if(method=="POST"&&path=="/api/compositor/test-window"){
     std::string err;if(!compositor.is_running()&&!compositor.start({},err)){code=409;return err_json(err);}
     lsm::proto::WindowDescriptor d{};d.window_id=0x57534d;d.bounds={100,100,640,400};d.visible=1;
     if(!compositor.create_or_update_window(d,"LSM Linux test window")){code=409;return err_json("could not create X11 window");}
     std::vector<uint8_t> px(640*400*4);for(size_t i=0;i<px.size();i+=4){px[i]=0x40;px[i+1]=0x80;px[i+2]=0xff;px[i+3]=0xff;}
     compositor.present_bgra_frame(d.window_id,640,400,640*4,px.data());return ok_json(true);
   }
   if(method=="POST"&&path=="/api/compositor/close-test"){compositor.destroy_window(0x57534d);return ok_json(true);}

   if(path=="/api/smbios/models")return lsm::runtime::smbios_models_json();
   if(path=="/api/smbios/generate"){
     std::string model=query_get(query,"model");if(model.empty())model="iMac20,1";
     std::string seed_s=query_get(query,"seed");
     lsm::runtime::SmbiosIdentity id;std::string err;
     uint64_t seed=0;try{seed=seed_s.empty()?0:std::stoull(seed_s);}catch(...){}
     if(!lsm::runtime::smbios_generate(model,seed,id,err)){code=400;return err_json(err);}
     return lsm::runtime::smbios_to_json(id);
   }
   if(path=="/api/smbios/show"){
     std::string cfg=query_get(query,"path");
     if(cfg.empty())cfg=lsm::core::resolve_vm_dir(root)+"/EFI/OC/config.plist";
     lsm::runtime::SmbiosIdentity id;std::string err;
     if(!lsm::runtime::smbios_read_config(cfg,id,err)){code=404;return err_json(err);}
     return lsm::runtime::smbios_to_json(id);
   }
   if(method=="POST"&&path=="/api/smbios/apply"){
     // Body: key=value lines: path, model, seed, product, serial, mlb, uuid, rom, board_product.
     std::map<std::string,std::string> kv;std::istringstream is(body);std::string line;
     while(std::getline(is,line)){auto eq=line.find('=');if(eq!=std::string::npos)kv[line.substr(0,eq)]=line.substr(eq+1);}
     std::string cfg=kv.count("path")?kv["path"]:lsm::core::resolve_vm_dir(root)+"/EFI/OC/config.plist";
     lsm::runtime::SmbiosIdentity id;std::string err;
     if(kv.count("model")){
       uint64_t seed=0;try{seed=kv.count("seed")?std::stoull(kv["seed"]):0;}catch(...){}
       if(!lsm::runtime::smbios_generate(kv["model"],seed,id,err)){code=400;return err_json(err);}
     }
     if(kv.count("product"))id.system_product_name=kv["product"];
     if(kv.count("serial"))id.system_serial_number=kv["serial"];
     if(kv.count("mlb"))id.mlb=kv["mlb"];
     if(kv.count("uuid"))id.system_uuid=kv["uuid"];
     if(kv.count("rom"))id.rom=kv["rom"];
     if(kv.count("board_product"))id.board_product=kv["board_product"];
     std::string backup;
     if(!lsm::runtime::smbios_apply_config(cfg,id,backup,err)){code=409;return err_json(err);}
     lsm::runtime::SmbiosIdentity back;lsm::runtime::smbios_read_config(cfg,back,err);
     return "{\"ok\":true,\"backup\":\""+esc(backup)+"\",\"smbios\":"+lsm::runtime::smbios_to_json(back)+"}";
   }

   if(path=="/api/smbios/esp-show"){
     std::string img=query_get(query,"path");
     std::string vm_name=query_get(query,"vm");
     if(!vm_name.empty()){
       if(!valid_vm_name(vm_name)){code=400;return err_json("invalid VM name");}
       img=(vm_dir_for(vm_name)/"opencore.qcow2").string();
     }
     if(img.empty())img=lsm::core::resolve_vm_dir(root)+"/opencore.qcow2";
     lsm::runtime::SmbiosIdentity id;std::string err;
     if(!lsm::runtime::smbios_read_opencore_qcow2(img,id,err)){code=409;return err_json(err);}
     return lsm::runtime::smbios_to_json(id);
   }
   if(method=="POST"&&path=="/api/smbios/esp-apply"){
     std::map<std::string,std::string> kv;std::istringstream is(body);std::string line;
     while(std::getline(is,line)){auto eq=line.find('=');if(eq!=std::string::npos)kv[line.substr(0,eq)]=line.substr(eq+1);}
     if(kv["confirm"]!="apply"){code=400;return err_json("confirm=apply is required; this changes the SMBIOS identity at next boot");}
     std::string img=kv.count("path")?kv["path"]:lsm::core::resolve_vm_dir(root)+"/opencore.qcow2";
     if(kv.count("vm")){
       if(!valid_vm_name(kv["vm"])){code=400;return err_json("invalid VM name");}
       img=(vm_dir_for(kv["vm"])/"opencore.qcow2").string();
     }
     lsm::runtime::SmbiosIdentity id;std::string err;
     if(kv.count("model")){
       uint64_t seed=0;try{seed=kv.count("seed")?std::stoull(kv["seed"]):0;}catch(...){}
       if(!lsm::runtime::smbios_generate(kv["model"],seed,id,err)){code=400;return err_json(err);}
     }
     if(kv.count("product"))id.system_product_name=kv["product"];
     if(kv.count("serial"))id.system_serial_number=kv["serial"];
     if(kv.count("mlb"))id.mlb=kv["mlb"];
     if(kv.count("uuid"))id.system_uuid=kv["uuid"];
     if(kv.count("rom"))id.rom=kv["rom"];
     if(kv.count("board_product"))id.board_product=kv["board_product"];
     std::string backup;
     bool allow=kv["allow_running_replace"]=="true";
     if(!lsm::runtime::smbios_apply_opencore_qcow2(img,id,backup,err,allow)){code=409;return err_json(err);}
     lsm::runtime::SmbiosIdentity back;
     if(!lsm::runtime::smbios_read_opencore_qcow2(img,back,err)){code=500;return err_json(err);}
     return "{\"ok\":true,\"backup\":\""+esc(backup)+"\",\"smbios\":"+lsm::runtime::smbios_to_json(back)+"}";
   }
   if(path=="/api/runtime/doctor"||path=="/api/runtime/list"||path=="/api/runtime/show"||path=="/api/runtime/command"||
      path=="/api/reims/doctor"||path=="/api/reims/list"||path=="/api/reims/show"||path=="/api/reims/command"){  // /api/reims/* is a compat alias
     std::string sub=path.substr(path.rfind('/')+1);
     std::string vm=query_get(query,"vm");if(vm.empty())vm=lsm::core::resolve_vm_name();
     std::string args=sub=="doctor"||sub=="list"?sub:sub+" "+vm;
     std::string out;int rc=provisioner.reims(args,&out);
     if(rc==127){code=409;return err_json("The LSM runtime is not installed; run packaging/linux/install-lsm-runtime.sh");}
     return std::string("{\"ok\":")+(rc==0?"true":"false")+",\"exit_code\":"+std::to_string(rc)+",\"output\":\""+esc(rebrand_display(out))+"\"}";
   }

   if(path=="/api/disk/inspect"){
     lsm::runtime::DiskImageInfo info;std::string err;
     if(!lsm::runtime::disk_inspect(query_get(query,"path"),info,err)){code=404;return err_json(err);}
     return lsm::runtime::disk_info_json(info);
   }
   if(method=="POST"&&path=="/api/disk/import"){
     std::map<std::string,std::string> kv;std::istringstream is(body);std::string line;
     while(std::getline(is,line)){auto eq=line.find('=');if(eq!=std::string::npos)kv[line.substr(0,eq)]=line.substr(eq+1);}
     std::string dest=kv.count("dest")?kv["dest"]:lsm::core::resolve_vm_dir(root)+"/imported";
     std::string name=kv.count("name")?kv["name"]:"imported";
     auto mode=lsm::runtime::DiskImportMode::Auto;
     if(kv["mode"]=="system")mode=lsm::runtime::DiskImportMode::System;
     else if(kv["mode"]=="data")mode=lsm::runtime::DiskImportMode::Data;
     else if(kv["mode"]=="wrap-gpt")mode=lsm::runtime::DiskImportMode::WrapGpt;
     lsm::runtime::DiskImportResult res;std::string err;
     if(!lsm::runtime::disk_import(kv["path"],dest,name,mode,res,err)){code=409;return err_json(err);}
     std::string mark_err;bool marked=lsm::runtime::mark_imported_install(root,mark_err);
     // Automatic part: build (if stale) + mount the guest-agent ISO for the
     // next VM start. Installing inside macOS is NOT automatic: macOS never
     // auto-runs ISO content and the guest is not booted on this disk yet,
     // so the response names the two explicit routes instead of claiming
     // the agent was installed. An ISO failure does not undo the import.
     bool iso_attempted=false,iso_ok=false;std::string iso_out;
     if(res.mode_used!="data"&&kv["no_agent_iso"]!="1"){
       iso_attempted=true;
       build_cfg();
       fs::path script=exe_dir()/".."/"share"/"lsm"/"agent-iso.sh";
       if(!fs::exists(script))script=fs::path(root)/"share"/"lsm"/"agent-iso.sh";
       if(!fs::exists(script))script=fs::path(lsm::core::linux_home_dir())/".local/share/lsm/agent-iso.sh";
       if(!fs::exists(script))iso_out="agent-iso.sh is not installed";
       else{
         int rc=run_argv({"/bin/sh","-c","LSM_ROOT=\"$1\" LSM_VM_NAME=\"$2\" sh \"$3\" mount","lsm-agent-iso",root,cfg.name,script.string()},&iso_out);
         iso_ok=rc==0;
       }
     }
     return "{\"ok\":true,\"mode\":\""+res.mode_used+"\",\"output\":\""+esc(res.output_path)
       +"\",\"wrapped\":\""+esc(res.wrapped_path)+"\",\"note\":\""+esc(res.note)
       +"\",\"imported_state_recorded\":"+(marked?"true":"false")
       +",\"agent_iso\":{\"attempted\":"+(iso_attempted?"true":"false")
       +",\"ok\":"+(iso_ok?"true":"false")+",\"output\":\""+esc(iso_out)
       +"\",\"applies\":\"next-start\",\"auto_run_in_macos\":false}"
       +",\"next_step\":\"After booting the imported macOS: run 'lsm guest-agent install' over SSH (Remote Login + LSM_GUEST_SSH_TARGET), or double-click install.command on the LSM_AGENT volume. macOS does not auto-run the ISO.\""
       +",\"info\":"+lsm::runtime::disk_info_json(res.info)+"}";
   }
   if(method=="POST"&&path=="/api/disk/resize"){
     std::map<std::string,std::string> kv;std::istringstream is(body);std::string line;
     while(std::getline(is,line)){auto eq=line.find('=');if(eq!=std::string::npos)kv[line.substr(0,eq)]=line.substr(eq+1);}
     uint64_t gib=std::strtoull(kv["size_gib"].c_str(),nullptr,10);
     std::string note,err;
     if(!lsm::runtime::disk_resize(kv["path"],gib*(1ull<<30),kv["allow_shrink"]=="1",note,err)){code=409;return err_json(err);}
     return "{\"ok\":true,\"note\":\""+esc(note)+"\"}";
   }
   if(method=="POST"&&path=="/api/stream/input-test"){
     // Unattended rootless input verification: synthesize through the
     // same compositor callback path as the Wayland/X11 seat handlers.
     auto geti=[&](const char* k)->long long{
       std::string pat=std::string("\"")+k+"\":";
       auto pos=body.find(pat);if(pos==std::string::npos)return 0;
       return std::strtoll(body.c_str()+pos+pat.size(),nullptr,10);};
     std::string action;
     {auto pos=body.find("\"action\":\"");
      if(pos!=std::string::npos){auto e=body.find('"',pos+10);
        if(e!=std::string::npos)action=body.substr(pos+10,e-pos-10);}}
     uint64_t wid=static_cast<uint64_t>(geti("window_id"));
     if(action=="text"){
       // Host-IME commit path without a physical IME: same InputText
       // frame the text-input-v3 commit handler sends.
       std::string text=json_string(body,"text");
       if(text.empty()){code=400;return err_json("text action needs a text field");}
       bridge.send_frame(lsm::proto::Channel::Window,lsm::proto::MsgType::InputText,
                         text.data(),static_cast<uint32_t>(text.size()));
       return ok_json(true,",\"action\":\"text\"");
     }
     bool ok=compositor.inject_input_for_test(wid,action,
       static_cast<int>(geti("x")),static_cast<int>(geti("y")),
       static_cast<int>(geti("arg")));
     if(!ok){code=409;return err_json("input-test failed: unknown window or action '"+action+"'");}
     return ok_json(true,",\"action\":\""+esc(action)+"\"");
   }
   if(path=="/api/stream/status"){
     static uint64_t prev_presented=0;
     static std::chrono::steady_clock::time_point prev_at{};
     uint64_t presented=compositor.presented_total();
     auto now=std::chrono::steady_clock::now();
     double fps=0;
     if(prev_at.time_since_epoch().count()){
       double secs=std::chrono::duration<double>(now-prev_at).count();
       if(secs>0.2)fps=static_cast<double>(presented-prev_presented)/secs;
     }
     if(!prev_at.time_since_epoch().count()||
        std::chrono::duration<double>(now-prev_at).count()>0.2){
       prev_presented=presented;prev_at=now;
     }
     return std::string("{\"guest_connected\":")+(bridge.is_connected()?"true":"false")+",\"compositor_running\":"+(compositor.is_running()?"true":"false")+",\"display_mode\":\""+settings.display_mode+"\",\"rootless_visible\":"+(compositor.windows_visible()?"true":"false")+",\"rootless_backend\":\""+settings.rootless_backend+"\",\"rootless_backend_active\":\""+compositor.active_backend()+"\",\"rootless_backend_note\":\""+esc(compositor.backend_note())+"\",\"rootless_scale\":\""+settings.rootless_scale+"\",\"host_scale\":"+std::to_string(compositor.host_scale())+",\"effective_scale\":"+std::to_string(compositor.effective_scale())+",\"guest_density\":"+std::to_string(compositor.guest_density())+",\"agent_version\":\""+esc(bridge.agent_version())+"\",\"display\":\""+esc(std::getenv("DISPLAY")?std::getenv("DISPLAY"):"")+"\",\"wayland_display\":\""+esc(std::getenv("WAYLAND_DISPLAY")?std::getenv("WAYLAND_DISPLAY"):"")+"\",\"presented_total\":"+std::to_string(presented)+",\"present_rejected_total\":"+std::to_string(compositor.present_rejected_total())+",\"presented_fps\":"+std::to_string(fps)+",\"ime_active\":"+(compositor.ime_active()?"true":"false")+",\"frames_received\":"+std::to_string(bridge.frames_received())+",\"events_sent\":"+std::to_string(bridge.events_sent())+",\"wl_buffer_busy_drops_total\":"+std::to_string(compositor.wl_buffer_busy_drops_total())+",\"guest_stream_complete\":"+std::to_string(bridge.guest_stream_complete())+",\"guest_win_complete\":"+std::to_string(bridge.guest_win_complete())+",\"guest_coalesced\":"+std::to_string(bridge.guest_coalesced())+",\"guest_frames_sent\":"+std::to_string(bridge.guest_frames_sent())+",\"guest_dirty_rect_seen\":"+std::to_string(bridge.guest_dirty_rect_seen())+",\"guest_dirty_rect_full\":"+std::to_string(bridge.guest_dirty_rect_full())+",\"guest_dirty_rect_used\":"+std::to_string(bridge.guest_dirty_rect_used())+",\"guest_dirty_rect_rows\":"+std::to_string(bridge.guest_dirty_rect_rows())+",\"guest_dirty_rect_frame_rows\":"+std::to_string(bridge.guest_dirty_rect_frame_rows())+",\"monitors\":"+monitors_json()+"}";}
   code=404;return err_json("unknown route: "+method+" "+path);
 }

 // QEMU vCPU thread pinning. Unpinned, the hot vCPUs (WindowServer
 // and friends) migrate across cores/NUMA nodes and rootless FPS
 // drops: measured on Arch (40 physical cores, 2 NUMA, 32 vCPUs,
 // 673x439 rAF target window, Wayland density 1.0) 46.1-47.8 fps
 // unpinned vs 48.9-49.3 pinned, scale 1.65 42.6 vs 45.6
 // (2026-12-08). Each vCPU thread gets its own host core; QEMU's
 // emulator/reims/IO threads share the reserved tail cores so they
 // do not steal cycles from a vCPU. Re-applied from the idle loop
 // because reims spawns new graphics threads while running.
 long long pinned_qemu_pid=0;
 std::set<long long> pinned_tids;
 void apply_cpu_pinning(bool force=false){
   build_cfg();
   fs::path dir=vm_dir_for(cfg.name);
   long long pid=0;
   {std::string t=read_file(dir/"qemu.pid");
    parse_ll(t.substr(0,t.find_first_of("\r\n")),pid);}
   if(pid<=0||::kill(static_cast<pid_t>(pid),0)!=0){
     pinned_qemu_pid=0;pinned_tids.clear();return;
   }
   // Only ever touch our QEMU: the pid file could be stale and the
   // pid reused by an unrelated process.
   std::string comm=read_file(fs::path("/proc")/std::to_string(pid)/"comm");
   if(comm.rfind("qemu",0)!=0){pinned_qemu_pid=0;pinned_tids.clear();return;}
   if(pid!=pinned_qemu_pid){pinned_qemu_pid=pid;pinned_tids.clear();force=true;}
   long host_cpus=sysconf(_SC_NPROCESSORS_ONLN);
   if(host_cpus<4)return;
   long reserve=std::min(8L,std::max(1L,host_cpus/5));
   long vcpu_cores=host_cpus-reserve;
   std::error_code ec;
   fs::path tasks=fs::path("/proc")/std::to_string(pid)/"task";
   for(auto& e:fs::directory_iterator(tasks,ec)){
     long long tid=0;
     if(!parse_ll(e.path().filename().string(),tid)||tid<=0)continue;
     if(!force&&pinned_tids.count(tid))continue;
     std::string tcomm=read_file(e.path()/"comm");
     while(!tcomm.empty()&&(tcomm.back()=='\n'||tcomm.back()=='\r'))tcomm.pop_back();
     cpu_set_t set;CPU_ZERO(&set);
     if(settings.cpu_pinning){
       long long vcpu=-1;
       if(tcomm.rfind("CPU ",0)==0){
         auto slash=tcomm.find('/');
         if(slash!=std::string::npos)
           parse_ll(tcomm.substr(4,slash-4),vcpu);
       }
       if(vcpu>=0)CPU_SET(static_cast<int>(vcpu%vcpu_cores),&set);
       else for(long c=vcpu_cores;c<host_cpus;++c)CPU_SET(static_cast<int>(c),&set);
     }else{
       for(long c=0;c<host_cpus;++c)CPU_SET(static_cast<int>(c),&set);
     }
     if(sched_setaffinity(static_cast<pid_t>(tid),sizeof(set),&set)==0)
       pinned_tids.insert(tid);
   }
 }
 void send_rootless_visible(){
   if(!bridge.is_connected())return;
   lsm::proto::RootlessVisibleEvent ev{};
   ev.visible=settings.display_mode=="window"?1u:0u;
   bridge.send_frame(lsm::proto::Channel::Window,
     lsm::proto::MsgType::SetRootlessVisible,&ev,sizeof(ev));
 }
 void send_guest_performance(){
   if(!bridge.is_connected())return;
   lsm::proto::GuestPerformanceEvent ev{};
   ev.mode=settings.guest_performance=="performance"?2u:
           settings.guest_performance=="off"?0u:1u;
   bridge.send_frame(lsm::proto::Channel::Window,
     lsm::proto::MsgType::SetGuestPerformance,&ev,sizeof(ev));
 }
 double last_density_sent=0;
 void send_capture_density(bool force=false,bool force_full_frame=false){
   if(!bridge.is_connected()){last_density_sent=0;return;}
   double d=std::clamp(compositor.effective_scale(),1.0,2.0);
   // Fractional host scale (e.g. 1.65 on a 4K monitor): capturing at
   // exactly 1.65 makes WindowServer downscale the guest's 2x backing
   // store by a non-integer factor, which softens text visibly.
   // Oversample by ~9% and let the host compositor downscale to
   // the physical size: measured sharper at the same presented
   // FPS (Finder scroll 26.1 vs 26.3 fps at 1.65, 2026-12-08);
   // full 2x capture dropped the same test to 16.7 fps.
   if(d>=1.3)d=std::min(2.0,d*1.09); // ~1.8 at 1.65 host scale
   if(!force&&std::abs(d-last_density_sent)<0.01)return;
   last_density_sent=d;
   lsm::proto::CaptureDensityEvent ev{};ev.density=static_cast<float>(d);
   ev.reserved=force_full_frame?1u:0u;
   bridge.send_frame(lsm::proto::Channel::Window,
     lsm::proto::MsgType::SetCaptureDensity,&ev,sizeof(ev));
 }
 std::string monitors_json(){
   std::ostringstream o;o<<"[";
   bool first=true;
   for(auto&m:compositor.monitors()){
     if(!first)o<<',';first=false;
     o<<"{\"name\":\""<<esc(m.name)<<"\",\"x\":"<<m.x<<",\"y\":"<<m.y
      <<",\"width\":"<<m.width<<",\"height\":"<<m.height
      <<",\"scale\":"<<m.scale<<",\"dpi\":"<<m.dpi
      <<",\"primary\":"<<(m.primary?"true":"false")<<"}";
   }
   o<<"]";return o.str();
 }
 void idle_loop(){
   int tick=0;
   uint64_t prev_rejected=0,prev_presented=0;
   while(!g_stop){
     // Sleep in slices so SIGTERM is observed promptly instead of
     // after the full tick, and re-check between the steps below so
     // shutdown does not start another potentially blocking call.
     for(int i=0;i<20&&!g_stop;++i)
       std::this_thread::sleep_for(std::chrono::milliseconds(100));
     if(g_stop)break;
     // Force a resend every tick (2 s): a restarted guest agent
     // resets its capture density to 1.0, and a fast restart can
     // slip past the disconnect check, leaving frames at nominal
     // density (measured: 30 s of 1.0-density frames after an agent
     // update). The guest ignores an unchanged density, so the
     // resend is one tiny frame and never forces a full frame.
     // When presents are being rejected en masse (geometry race left
     // the host needing a full frame the guest will never send on
     // its own), request one within 2 s instead of freezing.
     uint64_t rejected=compositor.present_rejected_total();
     uint64_t presented=compositor.presented_total();
     bool reject_storm=rejected-prev_rejected>=10&&
       presented-prev_presented<(rejected-prev_rejected)/4;
     prev_rejected=rejected;prev_presented=presented;
     // Periodic resend only re-asserts the density (a restarted
     // agent resets to 1.0, so the value itself differs there);
     // only a reject storm asks the guest to clear its diff base
     // and send a full frame.
     send_capture_density(true,reject_storm);
     if(g_stop)break;
     if(++tick%5==0)csr_restore_tick();
     if(tick%3==1)usb_tick(); // attach selected USB devices (VM start / replug)
     if(g_stop)break;
     if(settings.display_mode=="window"&&!compositor.is_running())ensure_compositor();
     if(settings.display_mode!="window")compositor.set_windows_visible(false);
     send_rootless_visible(); // agent restart defaults to visible
     if(tick%15==7)send_guest_performance(); // agent restart re-applies
     apply_cpu_pinning(); // pin new QEMU/reims threads as they appear
     // In window mode, periodically re-hide the desktop window in case
     // QEMU/reims re-mapped it; in desktop mode, never steal KWin focus
     // or unminimize the window behind the user's back every 30 s.
     if(tick%15==14&&bridge.is_connected()&&settings.display_mode=="window")
       desktop_window_set_visible(false);
     if(g_stop)break;
     if(!compositor.list_windows().empty())last_window_seen=std::chrono::steady_clock::now();
     if(settings.idle_shutdown&&vm.status().pid&&compositor.list_windows().empty()&&
        std::chrono::steady_clock::now()-last_window_seen>std::chrono::minutes(10)){
       vm.stop_graceful(15000);last_window_seen=std::chrono::steady_clock::now();
     }
   }
 }
};
void serve_client(Daemon& d,int s){
 timeval tv{15,0};setsockopt(s,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));
 std::string req;char buf[8192];size_t header_end=std::string::npos;
 while(req.size()<131072&&(header_end=req.find("\r\n\r\n"))==std::string::npos){
   ssize_t n=::recv(s,buf,sizeof(buf),0);if(n<=0){::close(s);return;}req.append(buf,static_cast<size_t>(n));
 }
 if(header_end==std::string::npos){send_all(s,http_resp(431,err_json("headers too large")));::close(s);return;}
 std::istringstream hs(req.substr(0,header_end));std::string method,raw,version;hs>>method>>raw>>version;
 size_t content_length=0;std::string line;
 while(std::getline(hs,line)){auto p=line.find(':');if(p==std::string::npos)continue;std::string k=line.substr(0,p);
   std::transform(k.begin(),k.end(),k.begin(),[](unsigned char c){return std::tolower(c);});
   if(k=="content-length"){try{content_length=std::stoull(line.substr(p+1));}catch(...){}}}
 std::string body=req.substr(header_end+4);
 while(body.size()<content_length){ssize_t n=::recv(s,buf,std::min(sizeof(buf),content_length-body.size()),0);if(n<=0)break;body.append(buf,static_cast<size_t>(n));}
 std::string path=raw,query;auto q=raw.find('?');if(q!=std::string::npos){path=raw.substr(0,q);query=raw.substr(q+1);}
 int code=200;std::string type;std::string resp=d.handle(method,path,query,body,code,type);
 send_all(s,http_resp(code,resp,type));::close(s);
}
} // namespace
int main(int argc,char** argv){
 std::signal(SIGINT,on_signal);std::signal(SIGTERM,on_signal);std::signal(SIGPIPE,SIG_IGN);
 std::string root=lsm::core::resolve_lsm_root();
 uint16_t port=lsm::core::resolve_manager_port();
 for(int i=1;i<argc;++i){std::string a=argv[i];if(a=="--root"&&i+1<argc)root=argv[++i];else if(a=="--port"&&i+1<argc)port=static_cast<uint16_t>(std::stoi(argv[++i]));}
 std::error_code ec;fs::create_directories(root,ec);
 Daemon daemon(root);
 // Claim the manager port before starting any service. Starting
 // services first meant a second lsmd (e.g. an old deleted binary
 // that survived an update restart) grabbed the compositor, guest
 // bridge and WebDAV ports and kept holding QMP/agent state even
 // though its manager bind then failed (measured 2026-12-07: old and
 // new lsmd running side by side). On bind failure, exit without
 // having started anything.
 int fd=::socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,0);if(fd<0){std::perror("socket");return 1;}
 int one=1;setsockopt(fd,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));
 sockaddr_in addr{};addr.sin_family=AF_INET;addr.sin_port=htons(port);addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
 if(::bind(fd,reinterpret_cast<sockaddr*>(&addr),sizeof(addr))!=0||::listen(fd,64)!=0){
   std::perror("bind/listen manager port");::close(fd);return 1;
 }
 daemon.start_services();
 std::cout<<"[lsmd] Linux Subsystem for macOS daemon listening on http://127.0.0.1:"<<port<<" root="<<root<<" ui="<<daemon.ui_dir<<"\n"<<std::flush;
 std::thread idle([&]{daemon.idle_loop();});
 while(!g_stop){
   fd_set rf;FD_ZERO(&rf);FD_SET(fd,&rf);timeval tv{1,0};
   int r=::select(fd+1,&rf,nullptr,nullptr,&tv);if(r<=0)continue;
   int c=::accept(fd,nullptr,nullptr);if(c<0)continue;
   std::thread([&daemon,c]{serve_client(daemon,c);}).detach();
 }
 ::close(fd);
 // Bounded shutdown: the idle thread (or a service destructor) may
 // be parked in a blocking call that never observes g_stop, which
 // left main waiting in join forever after SIGTERM (2026-12-07).
 // Give the normal path a few seconds, then exit regardless; QEMU
 // guests are separate processes and keep running.
 std::thread([]{
   std::this_thread::sleep_for(std::chrono::seconds(5));
   std::cerr<<"[lsmd] shutdown timed out; exiting\n"<<std::flush;
   std::_Exit(0);
 }).detach();
 if(idle.joinable())idle.join();
 return 0;
}
