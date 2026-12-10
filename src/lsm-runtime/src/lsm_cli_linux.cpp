// LSM Linux CLI / app launcher / manager launcher (argv0-selected).
#include "lsm/app_registry.hpp"
#include "lsm/compositor.hpp"
#include "lsm/host_probe.hpp"
#include "lsm/paths.hpp"
#include "lsm/qmp_unix.hpp"
#include "lsm/services.hpp"
#include "lsm/shell_integration.hpp"
#include "lsm/disk_import.hpp"
#include "lsm/vm_import.hpp"
#include "lsm/fresh_install.hpp"
#include "lsm/guest_session_policy.hpp"
#include "lsm/guest_app_sync.hpp"
#include "lsm/setup_options.hpp"
#include "lsm/smbios.hpp"
#include "lsm/tcc_grant.hpp"
#include "lsm/usb_devices_linux.hpp"
#include "lsm/version.hpp"
#include "lsm/vm_manager.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <termios.h>
#include <unistd.h>
#include <vector>
namespace fs=std::filesystem;
namespace {
fs::path exe_dir(){char buf[4096]{};ssize_t n=::readlink("/proc/self/exe",buf,sizeof(buf)-1);if(n<=0)return fs::current_path();return fs::path(std::string(buf,static_cast<size_t>(n))).parent_path();}
std::string http_request(const std::string& method,const std::string& path,const std::string& body="",int timeout_sec=5){
 int s=::socket(AF_INET,SOCK_STREAM,0);if(s<0)return {};
 timeval tv{timeout_sec,0};setsockopt(s,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));setsockopt(s,SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof(tv));
 sockaddr_in a{};a.sin_family=AF_INET;a.sin_port=htons(static_cast<uint16_t>(lsm::core::resolve_manager_port()));a.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
 if(::connect(s,reinterpret_cast<sockaddr*>(&a),sizeof(a))!=0){::close(s);return {};}
 std::string req=method+" "+path+" HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: "+std::to_string(body.size())+"\r\nConnection: close\r\n\r\n"+body;
 size_t off=0;while(off<req.size()){ssize_t n=::send(s,req.data()+off,req.size()-off,MSG_NOSIGNAL);if(n<=0){::close(s);return {};}off+=static_cast<size_t>(n);}
 std::string resp;char buf[8192];ssize_t n;while((n=::recv(s,buf,sizeof(buf),0))>0)resp.append(buf,static_cast<size_t>(n));::close(s);
 auto p=resp.find("\r\n\r\n");return p==std::string::npos?resp:resp.substr(p+4);
}
bool daemon_up(){return http_request("GET","/api/health").find("\"ok\"")!=std::string::npos||http_request("GET","/api/health").find("lsmd")!=std::string::npos;}
bool ensure_daemon(){
 if(daemon_up())return true;
 fs::path lsmd=exe_dir()/(fs::exists(exe_dir()/"lsmd")?"lsmd":"lsmd");if(!fs::exists(lsmd))return false;
 pid_t pid=::fork();if(pid<0)return false;
 if(pid==0){::setsid();pid_t p2=::fork();if(p2!=0)_exit(0);
   std::string root=lsm::core::resolve_lsm_root();
   std::error_code ec;fs::create_directories(fs::path(root)/"logs",ec);
   int log=::open((fs::path(root)/"logs"/"lsmd.log").c_str(),O_WRONLY|O_CREAT|O_APPEND,0644);
   int dn=::open("/dev/null",O_RDONLY);if(dn>=0)::dup2(dn,STDIN_FILENO);
   if(log>=0){::dup2(log,STDOUT_FILENO);::dup2(log,STDERR_FILENO);}
   char* argv[]={const_cast<char*>(lsmd.c_str()),const_cast<char*>("--root"),const_cast<char*>(root.c_str()),nullptr};
   ::execv(argv[0],argv);_exit(127);}
 int st=0;::waitpid(pid,&st,0);
 for(int i=0;i<50;++i){if(daemon_up())return true;std::this_thread::sleep_for(std::chrono::milliseconds(100));}
 return false;
}
int spawn_wait(const std::vector<std::string>& argv){
 pid_t pid=::fork();if(pid<0)return 127;
 if(pid==0){std::vector<char*> a;for(auto&s:argv)a.push_back(const_cast<char*>(s.c_str()));a.push_back(nullptr);::execvp(a[0],a.data());::_exit(127);}
 int st=0;::waitpid(pid,&st,0);return WIFEXITED(st)?WEXITSTATUS(st):1;
}
int spawn_capture(const std::vector<std::string>& argv,std::string& out,bool echo=false){
 int pipefd[2];if(::pipe(pipefd)!=0)return 127;
 pid_t pid=::fork();if(pid<0){::close(pipefd[0]);::close(pipefd[1]);return 127;}
 if(pid==0){::dup2(pipefd[1],STDOUT_FILENO);::dup2(pipefd[1],STDERR_FILENO);
   ::close(pipefd[0]);::close(pipefd[1]);
   std::vector<char*> a;for(auto&s:argv)a.push_back(const_cast<char*>(s.c_str()));a.push_back(nullptr);::execvp(a[0],a.data());::_exit(127);}
 ::close(pipefd[1]);out.clear();char buf[4096];ssize_t n;
 while((n=::read(pipefd[0],buf,sizeof(buf)))>0){out.append(buf,static_cast<size_t>(n));
   if(echo){std::cout.write(buf,n);std::cout.flush();}}
 ::close(pipefd[0]);int st=0;::waitpid(pid,&st,0);return WIFEXITED(st)?WEXITSTATUS(st):1;
}
std::string find_reims_ctl(const std::string& root){
 std::vector<fs::path> cand={fs::path(root)/"cache"/"cargo"/"bin"/"reims-ctl",
   fs::path(root)/"runtime"/"reims-ctl"/"bin"/"reims-ctl",fs::path(root)/"bin"/"reims-ctl"};
 if(const char*home=std::getenv("HOME");home&&*home){
   cand.push_back(fs::path(home)/".cargo"/"bin"/"reims-ctl");
   cand.push_back(fs::path(home)/".local"/"bin"/"reims-ctl");}
 for(auto&c:cand)if(::access(c.c_str(),X_OK)==0)return c.string();
 return "reims-ctl";
}
int run_reims(const std::string& root,const std::vector<std::string>& args,std::string* out=nullptr){
 // Same normal-start auto-boot guard as the daemon: never leave a
 // plain start sitting at a repair-temporary OpenCore picker
 // (ShowPicker=true, Timeout=0).
 if(!args.empty()&&args[0]=="start"){
   std::string vm;
   for(auto&a:args)if(!a.empty()&&a[0]!='-')vm=a;
   if(!vm.empty()&&vm!="start"){
     std::string detail,perr;
     if(lsm::runtime::opencore_ensure_autoboot(root,vm,detail,perr)){
       if(!detail.empty())std::cerr<<detail<<"\n";
     }else{
       std::cerr<<"OpenCore picker auto-boot check failed for "<<vm<<": "
                <<perr<<" (starting anyway)\n";
     }
   }
 }
 std::vector<std::string> argv={find_reims_ctl(root)};
 argv.insert(argv.end(),args.begin(),args.end());
 std::string captured;
 // reims-ctl locates VMs under XDG_DATA_HOME; LSM keeps them in root/runtime.
 std::string old_xdg;const char* xdg=std::getenv("XDG_DATA_HOME");
 if(xdg)old_xdg=xdg;
 ::setenv("XDG_DATA_HOME",(root+"/runtime").c_str(),1);
 ::setenv("XDG_CACHE_HOME",(root+"/cache").c_str(),1);
 ::setenv("XDG_CONFIG_HOME",(root+"/xdg-config").c_str(),1);
 int rc=spawn_capture(argv,captured);
 if(xdg)::setenv("XDG_DATA_HOME",old_xdg.c_str(),1);else ::unsetenv("XDG_DATA_HOME");
 if(out)*out=captured;
 return rc;
}

std::string json_esc(const std::string& s){std::string o;for(unsigned char c:s){if(c=='"'||c=='\\'){o+='\\';o+=c;}else if(c=='\n')o+="\\n";else if(c=='\r')o+="\\r";else if(c=='\t')o+="\\t";else if(c<0x20){char b[8];snprintf(b,sizeof(b),"\\u%04x",c);o+=b;}else o+=c;}return o;}
bool prompt_password(const char* label,std::string& out){
 if(!::isatty(STDIN_FILENO)){std::cerr<<"Error: password must be entered on a terminal; it is never accepted as an argument.\n";return false;}
 termios oldt{};if(::tcgetattr(STDIN_FILENO,&oldt)!=0)return false;
 termios t=oldt;t.c_lflag&=~ECHO;
 std::cerr<<label;::tcsetattr(STDIN_FILENO,TCSANOW,&t);
 std::getline(std::cin,out);
 ::tcsetattr(STDIN_FILENO,TCSANOW,&oldt);std::cerr<<"\n";
 return true;
}
fs::path find_agent_iso_script(const std::string& root){
 std::vector<fs::path> cand={exe_dir()/".."/"share"/"lsm"/"agent-iso.sh",
   fs::path(root)/"share"/"lsm"/"agent-iso.sh"};
 if(const char*home=std::getenv("HOME");home&&*home)
   cand.push_back(fs::path(home)/".local"/"share"/"lsm"/"agent-iso.sh");
 cand.push_back(fs::current_path()/"packaging"/"linux"/"agent-iso.sh");
 for(auto&c:cand){std::error_code ec;auto n=fs::weakly_canonical(c,ec);
   if(fs::is_regular_file(n,ec))return n;}
 return {};
}
int run_agent_iso(const std::string& sub,const std::string& root){
 lsm::runtime::RuntimeAssetsStatus status;std::string repair_error;
 if(!lsm::runtime::ensure_reims_runtime_assets(
      root,"",[](const std::string& line){std::cout<<line<<"\n";},
      status,repair_error)){
   std::cerr<<"Error: "<<repair_error<<"\n";return 1;}
 fs::path script=find_agent_iso_script(root);
 if(script.empty()){
   std::cerr<<"Error: agent-iso.sh is not installed; reinstall LSM.\n";return 1;}
 ::setenv("LSM_ROOT",root.c_str(),1);
 ::setenv("LSM_VM_NAME",lsm::core::resolve_vm_name().c_str(),1);
 return spawn_wait({"/bin/sh",script.string(),sub});
}
void usage(){
 std::cout<<"Linux Subsystem for macOS — Like WSL — but for macOS apps (CLI "<<lsm::kLsmVersion<<")\nUsage:\n"
  <<"  lsm doctor              Probe KVM, GPU, storage and host readiness\n"
  <<"  lsm agent-iso build|mount|unmount|status  Guest-agent ISO for imported macOS\n"
  <<"  lsm setup-progress [--watch]  Show background install stage, elapsed time and progress\n"
  <<"  lsm setup --username NAME [--display-name NAME] [--language ja-JP] [--region JP] [--keyboard ID] [--timezone Asia/Tokyo] [--accept-license]\n"
  <<"                          Fresh install with freely chosen settings; password is prompted on the TTY\n"
  <<"  lsm vm-cmd              Print the configured QEMU/KVM command\n"
  <<"  lsm inspect <path>      Inspect a macOS .app bundle or Mach-O binary\n"
  <<"  lsm apps                List registered macOS applications\n"
  <<"  lsm apps-sync           Discover guest macOS apps over SSH (no shortcuts are created)\n"
  <<"  lsm app-shortcut <bundle-id>  Create that one app's shortcut on the Linux desktop\n"
  <<"  lsm import <path>       Import a macOS .app/.dmg/.pkg and create a .desktop entry\n"
  <<"  lsm open <path>         Handle a .dmg/.pkg/.app from the file manager\n"
  <<"  lsm launch <bundle_id>  Start LSM runtime and launch a registered macOS app\n"
  <<"  lsm register-shell      Register XDG .desktop/MIME handlers\n"
  <<"  lsm desktop-shortcut    Create/update the LSM Manager shortcut on the Linux desktop\n"
  <<"  lsm manager [--setup]   Start lsmd and open LSM Manager\n"
  <<"  lsm daemon              Run lsmd in the foreground\n"
  <<"  lsm qmp-status          Query QMP status\n"
  <<"  lsm qmp <json>...       Send raw QMP commands\n"
  <<"  lsm qmp-type <text>     Type ASCII text through QMP\n"
  <<"  lsm compositor-verify   Show a synthetic rootless X11/Xwayland window briefly\n"
  <<"  lsm audio-verify        Verify PipeWire/PulseAudio PCM output path\n"
  <<"  lsm sim-tune            Lighten booted iOS Simulator devices (disable blurs & background indexing)\n"
  <<"  lsm app-check <id|path> Diagnose why a macOS app failed to open (crash/arm64/min-os/signature)\n"
  <<"  lsm bench               Measure X11 frame present latency\n"
  <<"  lsm runtime <args...>   Run the LSM runtime control (doctor/create/start/show/command/...)\n"
  <<"  lsm smbios models       List SMBIOS models for generation\n"
  <<"  lsm smbios generate [--model iMac20,1] [--seed N]\n"
  <<"  lsm smbios show <config.plist>\n"
  <<"  lsm smbios set <config.plist> [--product X] [--serial X] [--mlb X] [--uuid X] [--rom HEX] [--board-product X]\n"
  <<"  lsm smbios apply <config.plist> --model iMac20,1 [--seed N]  Generate + apply (backup kept)\n"
  <<"  lsm smbios esp-show <opencore.qcow2>  Read EFI/OC/config.plist in ESP (identifiers shown)\n"
  <<"  lsm smbios esp-apply <opencore.qcow2> --model iMac20,1 [--seed N] [--allow-running-replace]  Backup + verify + replace\n"
  <<"  lsm smbios esp-restore <opencore.qcow2> <backup.qcow2> [--allow-running-replace]\n"
  <<"  lsm disk inspect <image>  Detect format/partition table/filesystem\n"
  <<"  lsm disk import <image> [--name NAME] [--mode auto|system|data|wrap-gpt] [--dest DIR] [--no-agent-iso]\n"
  <<"                          After a system-disk import the guest-agent ISO is built (if stale) and mounted automatically\n"
  <<"  lsm disk resize <image> <size-gib> [--allow-shrink]\n"
  <<"  lsm vm inspect <vm-folder-or-lsm-root>  List LSM VMs that can be imported\n"
  <<"  lsm vm import <vm-folder-or-lsm-root> [--source-vm NAME] [--name NAME]\n"
  <<"                          [--cpus N] [--memory-mib N] [--display-mode window|desktop] [--no-agent-iso]\n"
  <<"                          Copy a complete LSM VM (disk/OpenCore/firmware/settings); source is never modified\n"
  <<"  lsm vm export <name> <dest-folder> [--no-runtime]  Export a stopped VM as <name>.lsm-vm (disk copied as-is)\n"
  <<"  lsm vm delete <name> --confirm <name> [--stop]  Permanently delete a VM folder (cannot be undone)\n"
  <<"  lsm vm sip show <name>  Show SIP csr-active-config/boot-args and pending state\n"
  <<"  lsm vm sip apply <name> --profile sip|minimal|oclp|custom [--custom 0xFFF]\n"
  <<"                          [--temporary|--permanent] [--boot-args TEXT --confirm-boot-args] [--queue]\n"
  <<"                          Adjust SIP after install; backup kept, applies at next start\n"
  <<"  lsm vm sip restore <name> [--queue]  Restore the original SIP setting (backup kept)\n"
  <<"  lsm usb list            List host USB devices and passthrough selection\n"
  <<"  lsm usb attach <key|vvvv:pppp|bus:address>  Give that USB device to macOS (remembered; reconnects on VM start/replug)\n"
  <<"  lsm usb detach <key|vvvv:pppp|bus:address>  Return that USB device to Linux and forget the selection\n"
  <<"  lsm usb grant-permission  Allow access to selected USB devices (installs a udev rule, asks for password)\n"
  <<"  lsm display-mode [window|desktop]  Rootless app windows or full macOS desktop\n"
  <<"  lsm display-backend [auto|x11|wayland]  Rootless window backend (Wayland = native xdg-shell)\n"
  <<"  lsm display-scale [auto|1|1.25|1.5|1.75|2]  Rootless display scale (auto = host monitor DPI)\n"
  <<"  lsm guest-agent offline-repair [--user USER]  Recovery repair: grant Accessibility/PostEvent, enable Remote Login, update agent, sync apps (no macOS password)\n"
  <<"  lsm guest-session status|script  Show auto-login/keep-awake script and SSH route (host only)\n"
  <<"  lsm guest-session install-script  Copy the session-policy script into macOS over SSH\n"
  <<"  lsm guest-session enable [--user USER] [--replace-existing]  Interactive in macOS; password never leaves the guest prompt\n"
  <<"  lsm guest-session disable [--user USER]  Restore settings captured before enable\n"
  <<"  lsm guest-session verify [--user USER]  Check a logged-in Finder session over SSH\n"
  <<"  lsm guest-agent install  Copy + register the macOS guest agent over SSH and auto-grant Screen Recording (interactive sudo in guest)\n"
  <<"  lsm guest-agent btm-profile [path]  Write a notifications-only profile that suppresses BTM advisories (manual install in macOS, admin password; never staged automatically)\n";
}
int manager(bool setup){
 // Single desktop app: never open an external browser.
 fs::path app=exe_dir()/"LsmManager";
 if(!fs::exists(app)){std::cerr<<"LsmManager app is not installed (Qt6 Widgets/WebEngine required); reinstall LSM.\n";return 1;}
 {std::error_code ec;char self_buf[4096]{};ssize_t n=::readlink("/proc/self/exe",self_buf,sizeof(self_buf)-1);
  // A copy of the CLI binary named LsmManager (old g++ fallback) would
  // exec itself forever; refuse instead of recursing.
  if(n>0&&fs::equivalent(app,fs::path(std::string(self_buf,static_cast<size_t>(n))),ec)){
    std::cerr<<"Error: "<<app<<" is a copy of the lsm CLI, not the Qt6 Manager app. "
               "Install Qt6 Widgets/WebEngine and rebuild LSM (or set LSM_ALLOW_NO_MANAGER=1 for a CLI-only install).\n";
    return 1;}}
 pid_t pid=::fork();
 if(pid==0){::setsid();int dn=::open("/dev/null",O_RDWR);if(dn>=0){::dup2(dn,STDIN_FILENO);::dup2(dn,STDOUT_FILENO);::dup2(dn,STDERR_FILENO);}
   std::vector<std::string> a={app.string()};if(setup)a.push_back("--setup");
   std::vector<char*> av;for(auto&x:a)av.push_back(const_cast<char*>(x.c_str()));av.push_back(nullptr);
   ::execv(av[0],av.data());::_exit(127);}
 return pid>0?0:1;
}
}
int main(int argc,char** argv){
 std::string prog=argc>0?fs::path(argv[0]).filename().string():"lsm";
 if(prog=="lsmlaunch"||prog=="wsmlaunch"){
   if(argc<2){std::cerr<<"usage: lsmlaunch <bundle_id>\n";return 2;}
   if(!ensure_daemon()){std::cerr<<"lsmd could not be started\n";return 1;}
   std::string resp=http_request("POST","/api/apps/launch",argv[1]);std::cout<<resp<<"\n";
   return resp.find("\"ok\":true")!=std::string::npos?0:1;
 }
 if(prog=="LsmManager"||prog=="lsm-manager"||prog=="WsmManager"||prog=="wsm-manager")return manager(argc>1&&std::string(argv[1])=="--setup");
 if(argc<2){usage();return 0;}
 std::string cmd=argv[1];

 if(cmd=="setup"){
   lsm::runtime::FreshInstallSettings settings;bool accepted=false;
   for(int i=2;i<argc;++i){
     std::string a=argv[i];auto need=[&](std::string& dst)->bool{
       if(i+1>=argc){std::cerr<<"Error: "<<a<<" requires a value\n";return false;}dst=argv[++i];return true;};
     if(a=="--username"){if(!need(settings.username))return 2;}
     else if(a=="--display-name"){if(!need(settings.display_name))return 2;}
     else if(a=="--language"){if(!need(settings.language))return 2;}
     else if(a=="--region"){if(!need(settings.region))return 2;}
     else if(a=="--keyboard"){if(!need(settings.keyboard))return 2;}
     else if(a=="--timezone"){if(!need(settings.timezone))return 2;}
     else if(a=="--accept-license")accepted=true;
     else if(a=="--password"){std::cerr<<"Error: --password is not accepted; the password is prompted on the terminal.\n";return 2;}
     else {std::cerr<<"Error: unknown setup argument: "<<a<<"\n";return 2;}
   }
   if(settings.display_name.empty())settings.display_name=settings.username;
   if(!accepted){
     std::cout<<"By continuing you agree to Apple's macOS Software License Agreement (https://www.apple.com/legal/sla/).\nType yes to accept: ";
     std::string answer;std::getline(std::cin,answer);accepted=(answer=="yes");
   }
   if(!accepted){std::cerr<<"Error: Apple's license must be accepted before macOS can be installed.\n";return 1;}
   std::string pw,pw2;
   if(!prompt_password("macOS account password: ",pw))return 1;
   if(!prompt_password("Confirm password: ",pw2)){std::fill(pw.begin(),pw.end(),'\0');return 1;}
   if(pw!=pw2){std::cerr<<"Error: passwords do not match.\n";
     std::fill(pw.begin(),pw.end(),'\0');std::fill(pw2.begin(),pw2.end(),'\0');return 2;}
   settings.password=pw;
   std::fill(pw.begin(),pw.end(),'\0');std::fill(pw2.begin(),pw2.end(),'\0');
   std::string err;
   if(!lsm::runtime::validate_fresh_install_settings(settings,err)){
     settings.wipe_password();std::cerr<<"Error: "<<err<<"\n";return 2;}
   if(!ensure_daemon()){settings.wipe_password();std::cerr<<"lsmd could not be started\n";return 1;}
   std::string body="{\"license_accepted\":true,\"username\":\""+json_esc(settings.username)
     +"\",\"display_name\":\""+json_esc(settings.display_name)
     +"\",\"password\":\""+json_esc(settings.password)
     +"\",\"language\":\""+json_esc(settings.language)
     +"\",\"region\":\""+json_esc(settings.region)
     +"\",\"keyboard\":\""+json_esc(settings.keyboard)
     +"\",\"timezone\":\""+json_esc(settings.timezone)+"\"}";
   settings.wipe_password();
   std::string resp=http_request("POST","/api/setup/begin",body);
   std::fill(body.begin(),body.end(),'\0');body.clear();body.shrink_to_fit();
   std::cout<<resp<<"\n";
   if(resp.find("\"ok\":true")==std::string::npos)return 1;
   std::cout<<"Setup started. Progress: lsm manager --setup\n";
   return 0;
 }
 if(cmd=="agent-iso"){
   std::string sub=argc>2?argv[2]:"status";
   if(sub!="build"&&sub!="mount"&&sub!="unmount"&&sub!="status"){std::cerr<<"usage: lsm agent-iso build|mount|unmount|status\n";return 2;}
   return run_agent_iso(sub,lsm::core::resolve_lsm_root());
 }
 if(cmd=="setup-progress"){
   bool watch=argc>=3&&std::string(argv[2])=="--watch";
   auto field=[&](const std::string& j,const std::string& k)->std::string{
     std::string n="\""+k+"\":\"";auto p=j.find(n);if(p==std::string::npos)return {};
     p+=n.size();auto e=j.find('"',p);return e==std::string::npos?"":j.substr(p,e-p);};
   auto num=[&](const std::string& j,const std::string& k)->long long{
     std::string n="\""+k+"\":";auto p=j.find(n);if(p==std::string::npos)return 0;
     return std::atoll(j.c_str()+p+n.size());};
   static const char* stages[]={"preflight","download","vm-create","installer-prep",
     "macos-install","offline-provisioning","first-boot","desktop-check","guest-sync","done"};
   while(true){
     std::string j=http_request("GET","/api/setup/progress");
     if(j.empty()){std::cerr<<"lsmd is not running; start it with: lsm manager\n";return 1;}
     long long idx=num(j,"stage_index"),count=num(j,"stage_count");
     if(count<=0)count=10; if(idx<=0)idx=1;
     long long elapsed=num(j,"elapsed_sec");
     std::string state=field(j,"state");
     std::cout<<"[";for(long long i=1;i<=count;++i)
       std::cout<<(i<idx||state=="ready"?"#":(i==idx?(state=="failed"?"x":">"):"."));
     std::cout<<"] stage "<<idx<<"/"<<count<<" "<<field(j,"stage")
       <<" ("<<stages[std::min<long long>(idx,10)-1]<<")"
       <<"  elapsed "<<elapsed/60<<"m "<<elapsed%60<<"s"
       <<"  state="<<state<<"\n";
     std::cout<<"  "<<field(j,"title");
     std::string detail=field(j,"detail");if(!detail.empty())std::cout<<" — "<<detail;
     long long bytes=num(j,"bytes_done");
     if(bytes>0)std::cout<<"  ["<<(bytes/1000000000.0)<<" GB measured]";
     if(j.find("\"indeterminate\":true")!=std::string::npos&&state!="ready")
       std::cout<<"  (stage progress indeterminate)";
     std::cout<<"\n";
     if(state=="failed"){
       std::cout<<"  error: "<<field(j,"error")<<"\n";
       std::cout<<"  resumable: "<<(j.find("\"resumable\":true")!=std::string::npos
         ?"yes — re-enter settings in Manager/CLI to resume":"no")<<"\n";
       return 1;
     }
     if(!watch||state=="ready"||state=="idle")return 0;
     std::this_thread::sleep_for(std::chrono::seconds(5));
   }
 }
 if(cmd=="doctor"){
   auto report=lsm::core::probe_host_system(lsm::core::resolve_lsm_root());
   std::cout<<lsm::core::host_report_to_json(report)<<"\n";
   return report.kvm.accessible?0:1;
 }
 if(cmd=="vm-cmd"){lsm::core::VmManager vm;lsm::core::VmConfig cfg;
   if(!fs::exists(cfg.qemu_binary))cfg.qemu_binary="qemu-system-x86_64";
   std::cout<<vm.build_qemu_command(cfg)<<"\n";return 0;}
 if(cmd=="inspect"&&argc>=3){
   lsm::runtime::AppBundleInfo info;std::string err;
   if(!lsm::runtime::inspect_macos_app(argv[2],info,err)){std::cerr<<"Error: "<<err<<"\n";return 1;}
   std::cout<<"Name:       "<<info.name<<"\nBundle ID:  "<<info.id<<"\nVersion:    "<<info.version
            <<"\nMin macOS:  "<<info.min_macos<<"\nArch:       "<<lsm::runtime::arch_to_string(info.arch)
            <<"\nARM64 JIT:  "<<(info.requires_arm64_translation?"required":"native x86_64")
            <<"\nExecutable: "<<info.executable_path<<"\n";return 0;
 }
 if(cmd=="apps"){lsm::runtime::AppRegistry reg;reg.load();std::cout<<reg.to_json();return 0;}
 if(cmd=="apps-sync"){
   lsm::runtime::AppRegistry reg;int synced=0;std::string err;
   if(!lsm::runtime::sync_guest_apps(reg,lsm::core::resolve_ssh_port(),synced,err)){
     std::cerr<<"Error: "<<err<<"\n";return 1;}
   std::cout<<"Synced "<<synced<<" macOS apps. No shortcuts created; use 'lsm app-shortcut <bundle-id>' or the Manager context menu for one app.\n";
   std::cout<<reg.to_json();return 0;
 }
 if((cmd=="import"||cmd=="open")&&argc>=3){
   lsm::runtime::AppRegistry reg;reg.load();lsm::runtime::AppBundleInfo info;std::string err;
   if(!reg.register_app(argv[2],info,err)){std::cerr<<"Import failed: "<<err<<"\n";return 1;}
   std::string icon=lsm::core::resolve_lsm_root()+"/runtime/apps/icons/"+info.id+".png";
   if(!info.icon_path.empty())lsm::runtime::convert_icns_to_ico(info.icon_path,icon);
   (void)icon;
   std::cout<<"Imported: "<<info.name<<" ("<<info.id<<") ["<<lsm::runtime::arch_to_string(info.arch)<<"]\nNo shortcut created; use 'lsm app-shortcut "<<info.id<<"' to place one on the desktop.\n";return 0;
 }
 if(cmd=="app-shortcut"&&argc>=3){
   lsm::runtime::AppRegistry reg;reg.load();lsm::runtime::AppBundleInfo info;
   if(!reg.find(argv[2],info)){std::cerr<<"Error: app is not registered yet; run 'lsm apps-sync' first.\n";return 1;}
   std::string icon=info.icon_path;
   if(icon.empty()||!fs::exists(icon)){
     fs::path cached=fs::path(reg.icon_cache_dir())/(info.id+".png");
     icon=fs::exists(cached)?cached.string():"";}
   std::string out;
   if(!lsm::runtime::create_app_desktop_shortcut(info.name,info.id,icon,out)){
     std::cerr<<"Error: could not create desktop shortcut.\n";return 1;}
   std::cout<<"Desktop shortcut: "<<out<<"\n";return 0;
 }
 if(cmd=="launch"&&argc>=3){
   if(!ensure_daemon()){std::cerr<<"lsmd could not be started\n";return 1;}
   std::string resp=http_request("POST","/api/apps/launch",argv[2]);std::cout<<resp<<"\n";
   return resp.find("\"ok\":true")!=std::string::npos?0:1;
 }
 if(cmd=="register-shell"){
   std::string err;std::string exe=(exe_dir()/"lsm").string();
   if(!lsm::runtime::register_windows_shell_associations(exe,err)){std::cerr<<"Shell registration failed: "<<err<<"\n";return 1;}
   std::cout<<"Registered XDG desktop/MIME handlers for .dmg, .pkg and .app.\n";return 0;
 }
 if(cmd=="desktop-shortcut"){
   std::string path,err;
   if(!lsm::runtime::create_manager_desktop_shortcut(path,err)){
     std::cerr<<"Desktop shortcut failed: "<<err<<"\n";return 1;}
   std::cout<<"Desktop shortcut: "<<path<<"\n";return 0;
 }
 if(cmd=="manager")return manager(argc>2&&std::string(argv[2])=="--setup");
 if(cmd=="daemon"){
   fs::path lsmd=exe_dir()/(fs::exists(exe_dir()/"lsmd")?"lsmd":"lsmd");std::vector<std::string> a={lsmd.string()};
   for(int i=2;i<argc;++i)a.emplace_back(argv[i]);return spawn_wait(a);
 }
 if(cmd=="qmp-status"){
   lsm::core::QmpUnixClient qmp;std::string resp;
   if(!qmp.execute("{\"execute\":\"query-status\"}",resp)){std::cerr<<"QMP query failed: "<<resp<<"\n";return 1;}
   std::cout<<resp<<"\n";return 0;
 }
 if(cmd=="qmp"&&argc>=3){
   lsm::core::QmpUnixClient qmp;int rc=0;
   for(int i=2;i<argc;++i){std::string resp;bool ok=qmp.execute(argv[i],resp,5000);std::cout<<resp<<"\n";if(!ok)rc=1;}
   return rc;
 }
 if(cmd=="qmp-type"&&argc>=3){
   lsm::core::QmpUnixClient qmp;std::string text=argv[2];
   for(int i=3;i<argc;++i){text+=" ";text+=argv[i];}
   return qmp.type_ascii_text(text)?0:1;
 }
 if(cmd=="compositor-verify"||cmd=="bench"){
   lsm::compositor::RootlessCompositor comp;std::string err;
   if(!comp.start({},err)){std::cerr<<"Compositor failed: "<<err<<"\n";return 1;}
   if(cmd=="bench"){
     auto m=comp.benchmark_present(1280,720,60,false);
     std::cout<<"frames="<<m.frames<<" avg_us="<<m.avg_us<<" p50_us="<<m.p50_us<<" p99_us="<<m.p99_us<<" fps="<<m.fps<<"\n";
     return m.frames?0:1;
   }
   lsm::proto::WindowDescriptor d{};d.window_id=1;d.bounds={100,100,640,400};d.visible=1;
   if(!comp.create_or_update_window(d,"LSM Linux compositor verify")){std::cerr<<"window creation failed\n";return 1;}
   std::vector<uint8_t> px(640*400*4);for(size_t i=0;i<px.size();i+=4){px[i]=0x40;px[i+1]=0x80;px[i+2]=0xff;px[i+3]=0xff;}
   comp.present_bgra_frame(1,640,400,640*4,px.data());
   std::cout<<"rootless X11/Xwayland window presented\n";
   std::this_thread::sleep_for(std::chrono::seconds(2));return 0;
 }
 if(cmd=="audio-verify"){
   lsm::services::WasapiAudioBridge audio;
   if(!audio.initialize(48000,2)){std::cerr<<"No PipeWire/PulseAudio PCM tool (pw-cat/pacat) available\n";return 1;}
   std::vector<float> silence(4800*2,0.0f);bool ok=audio.write_float_pcm(silence.data(),4800);
   std::cout<<"audio device: "<<audio.device_name()<<" write="<<(ok?"ok":"failed")<<"\n";return ok?0:1;
 }
 if(cmd=="sim-tune"){
   if(!ensure_daemon()){std::cerr<<"lsmd could not be started\n";return 1;}
   std::string resp=http_request("POST","/api/guest/sim-tune","",300);
   std::cout<<resp<<"\n";
   return resp.find("\"ok\":true")!=std::string::npos?0:1;
 }
 if(cmd=="app-check"){
   if(argc<3){std::cerr<<"usage: lsm app-check <bundle_id|/Applications/App.app>\n";return 2;}
   if(!ensure_daemon()){std::cerr<<"lsmd could not be started\n";return 1;}
   std::string resp=http_request("POST","/api/guest/app-check",argv[2],60);
   std::cout<<resp<<"\n";
   return resp.find("\"ok\":true")!=std::string::npos?0:1;
 }

 if(cmd=="runtime"||cmd=="reims"){  // "reims" is a hidden compat alias
   std::string root=lsm::core::resolve_lsm_root();
   std::vector<fs::path> cand={fs::path(root)/"cache"/"cargo"/"bin"/"reims-ctl",fs::path(root)/"bin"/"reims-ctl"};
   if(const char*home=std::getenv("HOME");home&&*home){cand.push_back(fs::path(home)/".cargo"/"bin"/"reims-ctl");cand.push_back(fs::path(home)/".local"/"bin"/"reims-ctl");}
   std::string ctl;
   for(auto&c:cand)if(::access(c.c_str(),X_OK)==0){ctl=c.string();break;}
   if(ctl.empty())ctl="reims-ctl";
   ::setenv("XDG_DATA_HOME",(root+"/runtime").c_str(),1);
   ::setenv("XDG_CACHE_HOME",(root+"/cache").c_str(),1);
   {std::string xcfg=root+"/xdg-config";std::error_code ec;fs::create_directories(xcfg,ec);
    ::setenv("XDG_CONFIG_HOME",xcfg.c_str(),1);}
   lsm::core::apply_vulkan_device_env();
   if(const char*home=std::getenv("HOME");home&&*home){
     std::string deps=std::string(home)+"/.local/opt/reims-deps/usr/lib";
     if(::access(deps.c_str(),F_OK)==0){
       const char*old=std::getenv("LD_LIBRARY_PATH");
       ::setenv("LD_LIBRARY_PATH",(deps+(old&&*old?":"+std::string(old):"")).c_str(),1);}}
   // A plain `lsm runtime start <vm>` is a normal start too: apply the
   // auto-boot guard so it cannot sit at a repair-temporary picker.
   if(argc>=3&&std::string(argv[2])=="start"){
     std::string vm;
     for(int i=3;i<argc;++i)if(argv[i][0]!='-')vm=argv[i];
     if(!vm.empty()){
       std::string detail,perr;
       if(lsm::runtime::opencore_ensure_autoboot(root,vm,detail,perr)){
         if(!detail.empty())std::cerr<<detail<<"\n";
       }else{
         std::cerr<<"OpenCore picker auto-boot check failed for "<<vm
                  <<": "<<perr<<" (starting anyway)\n";
       }
     }
   }
   std::vector<std::string> a={ctl};
   if(argc<3)a.push_back("doctor");
   for(int i=2;i<argc;++i)a.emplace_back(argv[i]);
   return spawn_wait(a);
 }
 if(cmd=="smbios"){
   using namespace lsm::runtime;
   std::string sub=argc>=3?argv[2]:"";
   auto opt=[&](const char* name)->std::string{
     for(int i=3;i+1<argc;++i)if(std::string(argv[i])==name)return argv[i+1];
     return {};};
   if(sub=="models"){
     for(auto&m:smbios_models())std::cout<<m.product<<"\t"<<m.description<<"\n";
     return 0;
   }
   if(sub=="generate"){
     std::string model=opt("--model");if(model.empty())model="iMac20,1";
     std::string seed_s=opt("--seed");
     SmbiosIdentity id;std::string err;
     if(!smbios_generate(model,seed_s.empty()?0:std::stoull(seed_s),id,err)){
       std::cerr<<"Error: "<<err<<"\n";return 1;}
     std::cout<<smbios_to_json(id)<<"\n";return 0;
   }
   if(sub=="show"&&argc>=4){
     SmbiosIdentity id;std::string err;
     if(!smbios_read_config(argv[3],id,err)){std::cerr<<"Error: "<<err<<"\n";return 1;}
     std::cout<<smbios_to_json(id)<<"\n";return 0;
   }
   if((sub=="set"||sub=="apply")&&argc>=4){
     SmbiosIdentity id;std::string err;
     if(sub=="apply"){
       std::string model=opt("--model");if(model.empty())model="iMac20,1";
       std::string seed_s=opt("--seed");
       if(!smbios_generate(model,seed_s.empty()?0:std::stoull(seed_s),id,err)){
         std::cerr<<"Error: "<<err<<"\n";return 1;}
     }
     auto over=[&](const char* name,std::string& dst){
       std::string v=opt(name);if(!v.empty())dst=v;};
     over("--product",id.system_product_name);
     over("--serial",id.system_serial_number);
     over("--mlb",id.mlb);
     over("--uuid",id.system_uuid);
     over("--rom",id.rom);
     over("--board-product",id.board_product);
     std::string backup;
     if(!smbios_apply_config(argv[3],id,backup,err)){
       std::cerr<<"Error: "<<err<<"\n";return 1;}
     SmbiosIdentity back;
     smbios_read_config(argv[3],back,err);
     std::cout<<smbios_to_json(back)<<"\nBackup: "<<backup<<"\n";return 0;
   }
   if(sub=="esp-show"&&argc>=4){
     SmbiosIdentity id;std::string err;
     if(!smbios_read_opencore_qcow2(argv[3],id,err)){
       std::cerr<<"Error: "<<err<<"\n";return 1;}
     bool show=false;
     for(int i=4;i<argc;++i)if(std::string(argv[i])=="--show-identifiers")show=true;
     (void)show;std::cout<<smbios_to_json(id)<<"\n";return 0;
   }
   if(sub=="esp-apply"&&argc>=4){
     SmbiosIdentity id;std::string err;
     std::string model=opt("--model");
     if(!model.empty()){
       std::string seed_s=opt("--seed");
       if(!smbios_generate(model,seed_s.empty()?0:std::stoull(seed_s),id,err)){
         std::cerr<<"Error: "<<err<<"\n";return 1;}
     }
     auto over=[&](const char* name,std::string& dst){
       std::string v=opt(name);if(!v.empty())dst=v;};
     over("--product",id.system_product_name);
     over("--serial",id.system_serial_number);
     over("--mlb",id.mlb);
     over("--uuid",id.system_uuid);
     over("--rom",id.rom);
     over("--board-product",id.board_product);
     bool allow=false;
     for(int i=4;i<argc;++i)if(std::string(argv[i])=="--allow-running-replace")allow=true;
     std::string backup;
     if(!smbios_apply_opencore_qcow2(argv[3],id,backup,err,allow)){
       std::cerr<<"Error: "<<err<<"\n";return 1;}
     SmbiosIdentity back;
     if(!smbios_read_opencore_qcow2(argv[3],back,err)){
       std::cerr<<"Error: "<<err<<"\n";return 1;}
     std::cout<<smbios_to_json(back)<<"\nBackup: "<<backup
              <<"\nRestore: lsm smbios esp-restore "<<argv[3]<<" "<<backup<<"\n";
     return 0;
   }
   if(sub=="esp-restore"&&argc>=5){
     bool allow=false;
     for(int i=5;i<argc;++i)if(std::string(argv[i])=="--allow-running-replace")allow=true;
     std::string pre,err;
     if(!smbios_restore_opencore_qcow2(argv[3],argv[4],pre,err,allow)){
       std::cerr<<"Error: "<<err<<"\n";return 1;}
     std::cout<<"Restored. Pre-restore backup: "<<pre<<"\n";return 0;
   }
   std::cerr<<"usage: lsm smbios models|generate|show|set|apply|esp-show|esp-apply|esp-restore ...\n";return 2;
 }

 if(cmd=="disk"){
   using namespace lsm::runtime;
   std::string sub=argc>=3?argv[2]:"";
   if(sub=="inspect"&&argc>=4){
     DiskImageInfo info;std::string err;
     if(!disk_inspect(argv[3],info,err)){std::cerr<<"Error: "<<err<<"\n";return 1;}
     std::cout<<disk_info_json(info)<<"\n";return 0;
   }
   if(sub=="import"&&argc>=4){
     auto opt=[&](const char* n)->std::string{
       for(int i=4;i+1<argc;++i)if(std::string(argv[i])==n)return argv[i+1];
       return {};};
     std::string root=lsm::core::resolve_lsm_root();
     std::string dest=opt("--dest");
     if(dest.empty())dest=lsm::core::resolve_vm_dir(root)+"/imported";
     std::string name=opt("--name");if(name.empty())name="imported";
     std::string mode_s=opt("--mode");
     DiskImportMode mode=DiskImportMode::Auto;
     if(mode_s=="system")mode=DiskImportMode::System;
     else if(mode_s=="data")mode=DiskImportMode::Data;
     else if(mode_s=="wrap-gpt")mode=DiskImportMode::WrapGpt;
     else if(!mode_s.empty()&&mode_s!="auto"){
       std::cerr<<"Error: --mode must be auto|system|data|wrap-gpt\n";return 2;}
     bool no_agent_iso=false;
     for(int i=4;i<argc;++i){
       if(std::string(argv[i])=="--no-agent-iso")no_agent_iso=true;
     }
     DiskImportResult res;std::string err;
     if(!disk_import(argv[3],dest,name,mode,res,err)){
       std::cerr<<"Error: "<<err<<"\n";return 1;}
     {std::string mark_err;
      if(!mark_imported_install(root,mark_err))
        std::cout<<"Note: imported-disk state not recorded: "<<mark_err<<"\n";}
     std::cout<<disk_info_json(res.info)<<"\n";
     std::cout<<"Imported ("<<res.mode_used<<"): "<<res.output_path<<"\n"
              <<res.note<<"\nSource image unchanged.\n";
     if(res.mode_used=="data"){
       std::cout<<"Guest-agent ISO: skipped (data disk, not the system disk).\n";
       return 0;
     }
     if(no_agent_iso){
       std::cout<<"Guest-agent ISO: skipped (--no-agent-iso). "
                  "Run 'lsm agent-iso mount' when ready.\n";
       return 0;
     }
     // Automatic part: build (if stale) + mount the guest-agent ISO so it
     // is present at the next VM start. macOS never auto-runs ISO content,
     // and the guest is not booted on the imported disk yet, so installing
     // the agent inside macOS cannot be automated from here: it needs the
     // SSH route or one explicit install.command double-click after boot.
     std::cout<<"Guest-agent ISO: building (if stale) and mounting...\n"<<std::flush;
     int iso_rc=run_agent_iso("mount",root);
     if(iso_rc!=0)
       std::cout<<"Warning: disk import succeeded, but the guest-agent ISO "
                  "could not be mounted (rc="<<iso_rc<<"). "
                  "Retry with: lsm agent-iso mount\n";
     std::cout<<"Next, after booting the imported macOS: run "
                "'lsm guest-agent install' (SSH; enable Remote Login in "
                "macOS and set LSM_GUEST_SSH_TARGET=user@127.0.0.1), or "
                "double-click install.command on the LSM_AGENT volume. "
                "macOS does not auto-run the ISO, so one of those two "
                "actions is required.\n";
     return 0;
   }
   if(sub=="resize"&&argc>=5){
     bool allow=false;for(int i=5;i<argc;++i)if(std::string(argv[i])=="--allow-shrink")allow=true;
     uint64_t gib=std::strtoull(argv[4],nullptr,10);
     std::string note,err;
     if(!disk_resize(argv[3],gib*(1ull<<30),allow,note,err)){std::cerr<<"Error: "<<err<<"\n";return 1;}
     std::cout<<"Resized to "<<gib<<" GiB. "<<note<<"\n";return 0;
   }
   std::cerr<<"usage: lsm disk inspect|import|resize <image> ...\n";return 2;
 }


 if(cmd=="vm"){
   using namespace lsm::runtime;
   std::string sub=argc>=3?argv[2]:"";


   if(sub=="export"&&argc>=5){
     std::string name=argv[3],dest=argv[4];
     VmExportOptions opt;
     for(int i=5;i<argc;++i){
       std::string a=argv[i];
       if(a=="--no-runtime")opt.include_runtime=false;
       else{std::cerr<<"Error: unknown vm export argument: "<<a<<"\n";return 2;}
     }
     std::string root=lsm::core::resolve_lsm_root();
     VmExportInfo info;std::string err;
     if(!vm_export_inspect(root,name,dest,opt.include_runtime,info,err)){
       std::cerr<<"Error: "<<err<<"\n";return 1;
     }
     std::cout<<"Export: "<<name<<" -> "<<info.dest_dir<<"\nRequired: "
              <<info.required_bytes<<" bytes, free: "<<info.free_bytes<<" bytes\n";
     VmExportResult res;
     if(!vm_export_copy(root,name,dest,opt,
          [](const std::string& line){std::cout<<line<<"\n";},res,err)){
       std::cerr<<"Error: "<<err<<"\n";return 1;
     }
     std::cout<<"Exported: "<<res.dest_dir<<"\n";
     return 0;
   }
   if(sub=="delete"&&argc>=4){
     std::string name=argv[3],confirm;bool stop=false;
     for(int i=4;i<argc;++i){
       std::string a=argv[i];
       if(a=="--confirm"&&i+1<argc)confirm=argv[++i];
       else if(a=="--stop")stop=true;
       else{std::cerr<<"Error: unknown vm delete argument: "<<a<<"\n";return 2;}
     }
     std::string root=lsm::core::resolve_lsm_root();
     VmDeleteInfo info;std::string err;
     if(!vm_delete_inspect(root,name,info,err)){std::cerr<<"Error: "<<err<<"\n";return 1;}
     std::cout<<"VM: "<<name<<"\nFolder: "<<info.path<<"\nSize on host: "
              <<(info.total_bytes/1073741824.0)<<" GiB\n";
     for(auto&w:info.warnings)std::cout<<"Preserved: "<<w<<"\n";
     if(confirm.empty()){
       if(!::isatty(STDIN_FILENO)){
         std::cerr<<"Error: deletion requires --confirm "<<name<<"\n";return 2;
       }
       std::cerr<<"Type the VM name exactly to permanently delete it: ";
       std::getline(std::cin,confirm);
     }
     if(confirm!=name){
       std::cerr<<"Error: deletion was not confirmed; nothing was deleted.\n";return 2;
     }
     if(daemon_up()){
       std::string body="confirm_name="+name+"\nstop_if_running="+(stop?"true":"false")+"\n";
       std::string resp=http_request("POST","/api/vm/delete?name="+name,body);
       std::cout<<resp<<"\n";
       return resp.find("\"ok\":true")!=std::string::npos?0:1;
     }
     if(info.running&&!stop){
       std::cerr<<"Error: VM '"<<name<<"' is running; stop it first or pass --stop.\n";return 1;
     }
     if(info.running){
       std::string out;
       int rc=run_reims(root,{"stop",name},&out);
       bool stopped=false;
       for(int i=0;i<100&&!stopped;++i){
         std::string show;run_reims(root,{"show",name},&show);
         stopped=show.find("state         running")==std::string::npos&&
                 show.find("state running")==std::string::npos;
         if(!stopped)std::this_thread::sleep_for(std::chrono::seconds(1));
       }
       if(!stopped){
         run_reims(root,{"stop",name,"--force"},&out);
         for(int i=0;i<30&&!stopped;++i){
           std::string show;run_reims(root,{"show",name},&show);
           stopped=show.find("state         running")==std::string::npos&&
                   show.find("state running")==std::string::npos;
           if(!stopped)std::this_thread::sleep_for(std::chrono::seconds(1));
         }
       }
       if(!stopped){
         std::cerr<<"Error: VM '"<<name<<"' did not stop in time; it was not deleted."
                  <<(rc&&!out.empty()?" "+out:"")<<"\n";return 1;
       }
     }
     if(!vm_delete(root,name,confirm,info,err)){
       std::cerr<<"Error: "<<err<<"\n";return 1;
     }
     // Keep current-VM references consistent when deleting offline.
     fs::path vms=fs::path(root)/"runtime"/"reims-ctl"/"vms";
     std::vector<std::string> remaining;std::error_code ec;
     for(auto&e:fs::directory_iterator(vms,ec)){
       if(e.is_directory(ec)&&!e.is_symlink(ec))remaining.push_back(e.path().filename().string());
     }
     std::sort(remaining.begin(),remaining.end());
     fs::path settings_file=fs::path(root)/"runtime"/"config"/"linux-settings.txt";
     std::string settings_text,line,rewritten,current;
     {std::ifstream f(settings_file);std::ostringstream ss;ss<<f.rdbuf();settings_text=ss.str();}
     {std::istringstream is(settings_text);
      while(std::getline(is,line))
        if(line.rfind("current_vm=",0)==0)current=line.substr(11);}
     bool was_current=current==name||(current.empty()&&lsm::core::resolve_vm_name()==name);
     if(was_current){
       std::string next=remaining.empty()?"":remaining.front();
       bool done=false;std::istringstream is(settings_text);
       while(std::getline(is,line)){
         if(line.rfind("current_vm=",0)==0){rewritten+="current_vm="+next+"\n";done=true;}
         else rewritten+=line+"\n";
       }
       if(!done)rewritten+="current_vm="+next+"\n";
       fs::create_directories(settings_file.parent_path(),ec);
       {std::ofstream f(settings_file,std::ios::trunc);f<<rewritten;}
       if(const char* env_file=std::getenv("LSM_ENV_FILE");env_file&&*env_file){
         std::string text,eline,out;bool edone=false;
         {std::ifstream f(env_file);std::ostringstream ss;ss<<f.rdbuf();text=ss.str();}
         std::istringstream eis(text);
         while(std::getline(eis,eline)){
           if(eline.rfind("export LSM_VM_NAME=",0)==0){out+="export LSM_VM_NAME="+next+"\n";edone=true;}
           else out+=eline+"\n";
         }
         if(!edone)out+="export LSM_VM_NAME="+next+"\n";
         std::ofstream f(env_file,std::ios::trunc);f<<out;
       }
       fs::remove(fs::path(root)/"runtime"/"config"/"fresh-install.state",ec);
       if(remaining.empty()){
         AppRegistry reg(root+"/runtime/config/apps.json");reg.load();
         for(auto&app:reg.list())
           remove_app_shortcuts(app.name,app.id);
         remove_generated_app_shortcuts();
         fs::remove(fs::path(root)/"runtime"/"config"/"apps.json",ec);
       }
       std::cout<<"Current VM: "<<(next.empty()?"(none)":next)<<"\n";
     }
     std::cout<<"Deleted VM '"<<name<<"' ("<<(info.total_bytes/1073741824.0)
              <<" GiB). This cannot be undone.\n";
     return 0;
   }

   if(sub=="sip"&&argc>=5){
     std::string action=argv[3],name=argv[4];
     std::string root=lsm::core::resolve_lsm_root();
     fs::path dir=fs::path(root)/"runtime"/"reims-ctl"/"vms"/name;
     fs::path oc=dir/"opencore.qcow2";
     if(action=="show"){
       if(daemon_up()){
         std::string resp=http_request("GET","/api/vm/sip?name="+name);
         std::cout<<resp<<"\n";
         return resp.find("\"ok\":true")!=std::string::npos?0:1;
       }
       uint32_t csr=0;bool present=false;std::string boot,err;
       if(!opencore_read_csr_qcow2(oc.string(),csr,present,err)||
          !opencore_read_boot_args_qcow2(oc.string(),boot,present,err)){
         std::cerr<<"Error: "<<err<<"\n";return 1;
       }
       char hex[16];snprintf(hex,sizeof hex,"0x%X",csr);
       std::cout<<"VM: "<<name<<"\ncsr-active-config: "<<hex
                <<"\nboot-args: "<<(boot.empty()?"(empty)":boot)<<"\n";
       TemporaryCsrState st;
       if(load_temporary_csr_state(root,name,st)){
         char ohex[16];snprintf(ohex,sizeof ohex,"0x%X",st.original_csr);
         std::cout<<"temporary: "<<(st.temporary?"yes":"no")
                  <<"\noriginal csr-active-config: "<<ohex
                  <<"\noriginal boot-args: "
                  <<(st.original_boot_args.empty()?"(empty)":st.original_boot_args)
                  <<"\npending apply: "<<(st.pending_apply?"yes":"no")
                  <<"\npending restore: "<<(st.pending_restore?"yes":"no")
                  <<"\nbackup: "<<st.backup_path<<"\n";
       }
       return 0;
     }
     if(action!="apply"&&action!="restore"){
       std::cerr<<"usage: lsm vm sip show|apply|restore <name> ...\n";return 2;
     }
     CsrOptions opt;bool queue=false,boot_set=false;
     std::string profile,custom,boot_args;
     for(int i=5;i<argc;++i){
       std::string a=argv[i];
       if(a=="--profile"&&i+1<argc)profile=argv[++i];
       else if(a=="--custom"&&i+1<argc)custom=argv[++i];
       else if(a=="--temporary")opt.temporary=true;
       else if(a=="--permanent")opt.temporary=false;
       else if(a=="--boot-args"&&i+1<argc){boot_args=argv[++i];boot_set=true;}
       else if(a=="--confirm-boot-args")opt.boot_args_confirmed=true;
       else if(a=="--queue")queue=true;
       else{std::cerr<<"Error: unknown vm sip argument: "<<a<<"\n";return 2;}
     }
     if(action=="apply"){
       if(profile.empty()){
         std::cerr<<"Error: --profile sip|minimal|oclp|custom is required.\n";return 2;
       }
       std::string body="{\"csr_profile\":\""+json_esc(profile)+
         "\",\"csr_custom\":\""+json_esc(custom)+
         "\",\"csr_temporary\":"+(opt.temporary?"true":"false")+
         ",\"boot_args\":\""+json_esc(boot_args)+
         "\",\"boot_args_set\":"+(boot_set?"true":"false")+
         ",\"boot_args_confirmed\":"+(opt.boot_args_confirmed?"true":"false")+"}";
       std::string err;
       if(!parse_csr_options_json(body,opt,err)){
         std::cerr<<"Error: "<<err<<"\n";return 2;
       }
       opt.boot_args_set=boot_set;
     }
     if(daemon_up()){
       std::string body;
       if(action=="apply"){
         body="{\"csr_profile\":\""+json_esc(opt.profile)+
           "\",\"csr_custom\":\""+json_esc(custom)+
           "\",\"csr_temporary\":"+(opt.temporary?"true":"false")+
           ",\"boot_args\":\""+json_esc(opt.boot_args)+
           "\",\"boot_args_set\":"+(opt.boot_args_set?"true":"false")+
           ",\"boot_args_confirmed\":"+(opt.boot_args_confirmed?"true":"false")+
           ",\"apply_when\":\"next_start\"}";
       }else body="{\"apply_when\":\"next_start\"}";
       std::string resp=http_request("POST",
         "/api/vm/sip"+std::string(action=="restore"?"/restore":"")+"?name="+name,body);
       std::cout<<resp<<"\n";
       return resp.find("\"ok\":true")!=std::string::npos?0:1;
     }
     VmDeleteInfo info;std::string err;
     bool running=vm_delete_inspect(root,name,info,err)&&info.running;
     TemporaryCsrState st;
     if(running&&!queue){
       std::cerr<<"Error: VM '"<<name<<"' is running; stop it first or pass --queue "
                  "to apply at the next start.\n";return 1;
     }
     bool ok=false;
     if(action=="apply"){
       ok=running?queue_temporary_csr(root,name,oc.string(),opt,st,err)
                 :apply_temporary_csr(root,name,oc.string(),opt,st,err);
       if(ok){
         char hex[16];snprintf(hex,sizeof hex,"0x%X",opt.value);
         std::cout<<(running?"Queued":"Applied")<<" SIP csr-active-config "<<hex
                  <<" ("<<opt.profile<<", "<<(opt.temporary?"temporary":"permanent")
                  <<") for VM '"<<name<<"'; applies at next start.\n";
         if(!st.backup_path.empty())std::cout<<"Backup: "<<st.backup_path<<"\n";
       }
     }else if(running){
       ok=queue_csr_restore(root,name,oc.string(),st,err);
       if(ok)std::cout<<"Queued SIP restore for VM '"<<name
                      <<"'; applies at next start.\n";
     }else{
       bool restored=false;
       ok=restore_recorded_csr(root,name,err,restored);
       if(ok)std::cout<<(restored?"Restored original SIP setting for VM '"
                                 :"No recorded SIP setting to restore for VM '")
                      <<name<<"'.\n";
     }
     if(!ok){std::cerr<<"Error: "<<err<<"\n";return 1;}
     return 0;
   }
   if((sub=="inspect"||sub=="import")&&argc>=4){
     std::vector<VmImportCandidate> candidates;std::string err;
     if(!vm_import_inspect(argv[3],candidates,err)){std::cerr<<"Error: "<<err<<"\n";return 1;}
     if(sub=="inspect"){std::cout<<vm_import_candidates_json(candidates)<<"\n";return 0;}
     auto opt=[&](const char* n)->std::string{
       for(int i=4;i+1<argc;++i)if(std::string(argv[i])==n)return argv[i+1];
       return {};};
     std::string source_name=opt("--source-vm");
     const VmImportCandidate* chosen=nullptr;
     for(auto&c:candidates)if(source_name.empty()||c.name==source_name){chosen=&c;break;}
     if(!chosen){std::cerr<<"Error: no VM named "<<source_name<<" there\n";return 1;}
     if(candidates.size()>1&&source_name.empty()){
       std::cerr<<"Error: that LSM root contains "<<candidates.size()
                <<" VMs; choose one with --source-vm NAME:\n";
       for(auto&c:candidates)std::cerr<<"  "<<c.name<<"\n";
       return 2;}
     VmImportOptions o;
     o.dest_name=opt("--name");if(o.dest_name.empty())o.dest_name=chosen->name;
     o.display_mode=opt("--display-mode");
     o.ssh_port=lsm::core::resolve_ssh_port();
     try{
       if(!opt("--cpus").empty())o.cpus=std::stoi(opt("--cpus"));
       if(!opt("--memory-mib").empty())o.memory_mib=std::stoi(opt("--memory-mib"));
     }catch(...){std::cerr<<"Error: --cpus/--memory-mib must be numbers\n";return 2;}
     bool no_agent_iso=false;
     for(int i=4;i<argc;++i)if(std::string(argv[i])=="--no-agent-iso")no_agent_iso=true;
     std::string root=lsm::core::resolve_lsm_root();
     VmImportResult res;
     if(!vm_import_copy(*chosen,root,o,res,err)){std::cerr<<"Error: "<<err<<"\n";return 1;}
     std::string mark_err;mark_imported_install(root,mark_err);
     std::cout<<"Imported LSM VM '"<<o.dest_name<<"' to "<<res.dest_dir<<"\n"<<res.note<<"\n";
     if(no_agent_iso){
       std::cout<<"Guest-agent ISO: skipped (--no-agent-iso).\n";return 0;}
     ::setenv("LSM_VM_NAME",o.dest_name.c_str(),1);
     int iso_rc=run_agent_iso("mount",root);
     if(iso_rc!=0)std::cout<<"Warning: VM import succeeded, but the guest-agent ISO "
                            "could not be mounted (rc="<<iso_rc<<"). Retry with: lsm agent-iso mount\n";
     return 0;
   }
   std::cerr<<"usage: lsm vm inspect|import|export|delete|sip ...\n";return 2;
 }

 if(cmd=="guest-session"){
   using namespace lsm::runtime;
   std::string sub=argc>=3?argv[2]:"status";
   std::string user;bool replace=false;
   for(int i=3;i<argc;++i){
     std::string a=argv[i];
     if(a=="--user"&&i+1<argc)user=argv[++i];
     else if(a=="--replace-existing")replace=true;
     else {std::cerr<<"Error: unknown guest-session argument: "<<a<<"\n";return 2;}
   }
   if(!user.empty()&&!valid_guest_session_user(user)){
     std::cerr<<"Error: invalid macOS user name: "<<user<<"\n";return 2;}
   std::string root=lsm::core::resolve_lsm_root();
   auto st=guest_session_host_status(root,lsm::core::resolve_ssh_port());
   if(sub=="script"){
     if(!st.script_present){std::cerr<<"Error: lsm-session-policy.sh was not found; reinstall LSM.\n";return 1;}
     std::cout<<st.script_path<<"\n";return 0;
   }
   if(sub=="status"){
     std::cout<<guest_session_status_json(st,false,0,"host-only")<<"\n";
     std::cout<<"Fresh installs configure auto-login automatically. For an imported disk, run: lsm guest-session enable"
              <<(user.empty()?"":" --user "+user)<<"\n";
     return st.script_present?0:1;
   }
   if(sub!="install-script"&&sub!="enable"&&sub!="disable"&&sub!="verify"&&sub!="remote-status"){
     std::cerr<<"usage: lsm guest-session status|script|install-script|enable|disable|verify|remote-status [--user USER] [--replace-existing]\n";return 2;}
   if(!st.script_present){std::cerr<<"Error: lsm-session-policy.sh was not found; reinstall LSM.\n";return 1;}
   if(!st.ssh_target_configured){
     std::cerr<<"Error: LSM_GUEST_SSH_TARGET is not set. Fresh installs set this up automatically; for an imported disk, enable SSH/Remote Login in the guest, "
                "set LSM_GUEST_SSH_TARGET=user@127.0.0.1 (and LSM_GUEST_SSH_KEY if needed), then retry. "
                "Alternatively copy "<<st.script_path<<" into macOS and run it there: "
                "sh lsm-session-policy.sh enable. The password is prompted for inside macOS only.\n";
     return 1;
   }
   {
     // Add loopback SSH/agent forwards to an already-running reims VM.
     lsm::core::QmpUnixClient qmp;std::string resp;
     auto hostfwd=[&](int host_port,int guest_port){
       qmp.execute("{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"hostfwd_add net0 tcp:127.0.0.1:"
         +std::to_string(host_port)+"-:"+std::to_string(guest_port)+"\"}}",resp,1500);
     };
     hostfwd(lsm::core::resolve_ssh_port(),22);hostfwd(lsm::core::resolve_agent_port(),4445);
   }
   auto install_script=[&]{
     int rc=spawn_wait(guest_session_mkdir_argv(st));
     if(rc!=0)return rc;
     return spawn_wait(guest_session_scp_argv(st));
   };
   if(sub=="install-script"){
     int rc=install_script();
     if(rc==0)std::cout<<"Installed "<<st.remote_script_path<<" in macOS.\n";
     return rc;
   }
   // Always refresh the guest copy first so enable/disable/verify use this build.
   int rc=install_script();
   if(rc!=0){std::cerr<<"Error: could not copy the session-policy script into macOS over SSH.\n";return rc;}
   std::string remote_cmd=sub=="verify"?"verify-session":sub=="remote-status"?"status":sub;
   bool interactive=(sub=="enable"||sub=="disable");
   return spawn_wait(guest_session_ssh_argv(st,remote_cmd,user,replace,interactive));
 }

 if(cmd=="guest-agent"){
   std::string sub=argc>=3?argv[2]:"";
   if(sub=="offline-repair"){
     std::string user;
     for(int i=3;i<argc;++i){
       std::string a=argv[i];
       if(a=="--user"&&i+1<argc)user=argv[++i];
       else {std::cerr<<"usage: lsm guest-agent offline-repair [--user USER]\n";return 2;}
     }
     if(!ensure_daemon()){std::cerr<<"lsmd could not be started\n";return 1;}
     std::string body=user.empty()?"{}":"{\"user\":\""+user+"\"}";
     std::string resp=http_request("POST","/api/guest/offline-repair",body);
     std::cout<<resp<<"\n";
     if(resp.find("\"ok\":true")==std::string::npos)return 1;
     std::cout<<"Repair running; progress: lsm setup-progress --watch\n";
     return 0;
   }
   if(sub=="btm-profile"){
     // Notifications-only profile: com.apple.notificationsettings
     // allows manual install, unlike com.apple.servicemanagement
     // which macOS Tahoe rejects without a user-approved MDM
     // server (measured 2026-12-08). LSM never stages this file
     // into the guest; the user installs it explicitly in macOS
     // (admin password) or not at all. Side effect: BTM advisories
     // for every app are suppressed, not only LSM's.
     fs::path out=argc>=4?fs::path(argv[3])
                          :fs::path("com.lsm.btm-notifications.mobileconfig");
     if(argc>4){std::cerr<<"usage: lsm guest-agent btm-profile [path]\n";return 2;}
     if(fs::exists(out)){
       std::cerr<<"Error: "<<out<<" already exists; not overwriting.\n";return 1;}
     std::ofstream f(out,std::ios::trunc);
     if(!f){std::cerr<<"Error: cannot write "<<out<<"\n";return 1;}
     f<<R"PROFILE(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>PayloadContent</key>
	<array>
		<dict>
			<key>NotificationSettings</key>
			<array>
				<dict>
					<key>AlertType</key><integer>0</integer>
					<key>BadgesEnabled</key><false/>
					<key>BundleIdentifier</key>
					<string>com.apple.btmnotificationagent</string>
					<key>CriticalAlertEnabled</key><false/>
					<key>NotificationsEnabled</key><false/>
					<key>ShowInLockScreen</key><false/>
					<key>ShowInNotificationCenter</key><false/>
					<key>SoundsEnabled</key><false/>
				</dict>
			</array>
			<key>PayloadDisplayName</key><string>Notifications</string>
			<key>PayloadIdentifier</key>
			<string>com.lsm.btm-notifications.notifications</string>
			<key>PayloadType</key>
			<string>com.apple.notificationsettings</string>
			<key>PayloadUUID</key>
			<string>4D6AD8A3-D87F-4A0A-97C1-792760217A7F</string>
			<key>PayloadVersion</key><integer>1</integer>
		</dict>
	</array>
	<key>PayloadDescription</key>
	<string>Suppresses background-item advisory notifications. This affects advisories for every app, not only LSM.</string>
	<key>PayloadDisplayName</key>
	<string>Linux Subsystem for macOS Background Item Notifications</string>
	<key>PayloadIdentifier</key>
	<string>com.lsm.btm-notifications</string>
	<key>PayloadOrganization</key>
	<string>Linux Subsystem for macOS</string>
	<key>PayloadRemovalDisallowed</key><false/>
	<key>PayloadScope</key><string>System</string>
	<key>PayloadType</key><string>Configuration</string>
	<key>PayloadUUID</key>
	<string>2CB05D74-E4FD-440E-8A61-AF1C49E30E2B</string>
	<key>PayloadVersion</key><integer>1</integer>
</dict>
</plist>
)PROFILE";
     f.close();
     if(!f){std::cerr<<"Error: cannot write "<<out<<"\n";return 1;}
     std::cout<<"Wrote "<<out<<"\n"
       <<"Copy it into macOS and double-click it to install "
         "(macOS asks for the admin password). LSM does not stage "
         "or install it automatically.\n";
     return 0;
   }
   if(sub!="install"){
     std::cerr<<"usage: lsm guest-agent install|offline-repair|btm-profile\n";return 2;}
   const char* target=(std::getenv("LSM_GUEST_SSH_TARGET")?std::getenv("LSM_GUEST_SSH_TARGET"):std::getenv("WSM_GUEST_SSH_TARGET"));
   if(!target||!*target){
     std::cerr<<"Error: LSM_GUEST_SSH_TARGET is not set. Fresh installs install the guest agent automatically; for an imported disk, enable Remote Login, "
                "set LSM_GUEST_SSH_TARGET=user@127.0.0.1, then retry. "
                "Without SSH, mount the agent ISO (lsm agent-iso mount), boot macOS, and double-click "
                "install.command on the LSM_AGENT volume; macOS does not auto-run it.\n";return 1;}
   std::string root=lsm::core::resolve_lsm_root();
   std::vector<fs::path> cand={
     exe_dir()/".."/"share"/"lsm"/"guest-agent",
     fs::path(root)/"share"/"lsm"/"guest-agent",
     fs::path(root)/"src"/"lsm-guest-agent",
     exe_dir()/".."/".."/"src"/"lsm-guest-agent",
     fs::current_path()/"src"/"lsm-guest-agent"};
   if(const char*home=std::getenv("HOME");home&&*home)
     cand.push_back(fs::path(home)/".local"/"share"/"lsm"/"guest-agent");
   fs::path dir;
   for(auto&c:cand){std::error_code ec;auto n=fs::weakly_canonical(c,ec);
     if(fs::exists(n/"install-in-guest-linux.sh")){dir=n;break;}}
   if(dir.empty()){std::cerr<<"Error: guest-agent files not found; reinstall LSM.\n";return 1;}
   {
     lsm::core::QmpUnixClient qmp;std::string resp;
     auto hostfwd=[&](int hp,int gp){
       qmp.execute("{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"hostfwd_add net0 tcp:127.0.0.1:"
         +std::to_string(hp)+"-:"+std::to_string(gp)+"\"}}",resp,1500);};
     hostfwd(lsm::core::resolve_ssh_port(),22);hostfwd(lsm::core::resolve_agent_port(),4445);
   }
   std::vector<std::string> ssh={"ssh","-o","BatchMode=yes","-o","ConnectTimeout=5","-p",std::to_string(lsm::core::resolve_ssh_port())};
   std::vector<std::string> scp={"scp","-r","-o","BatchMode=yes","-o","ConnectTimeout=5","-P",std::to_string(lsm::core::resolve_ssh_port())};
   if(const char*key=(std::getenv("LSM_GUEST_SSH_KEY")?std::getenv("LSM_GUEST_SSH_KEY"):std::getenv("WSM_GUEST_SSH_KEY"));key&&*key){
     ssh.push_back("-i");ssh.push_back(key);scp.push_back("-i");scp.push_back(key);}
   auto mkdir=ssh;mkdir.push_back(target);mkdir.push_back("mkdir -p ~/.local/share/lsm/guest-agent");
   int rc=spawn_wait(mkdir);if(rc!=0)return rc;
   // Copy individual files so the session-policy script rides along.
   for(const char* f:{"lsm_guest_agent.m","com.lsm.guestagent.plist","install-in-guest-linux.sh","lsm-session-policy.sh","lsm-tcc-grant.sh","lsm-guest-agent","Info.plist","lsm.png"}){
     fs::path src=dir/f;
     if(!fs::exists(src)&&(std::string(f)=="lsm-session-policy.sh"||std::string(f)=="lsm-tcc-grant.sh")){
       // Installed layout: share/lsm/guest/; repo layout: src/lsm-guest/agent/.
       fs::path alt1=dir/".."/"guest"/f;
       fs::path alt2=dir/".."/"lsm-guest"/"agent"/f;
       src=fs::exists(alt1)?alt1:alt2;
     }
     if(!fs::exists(src))continue;
     auto cp=scp;cp.push_back(src.string());
     cp.push_back(std::string(target)+":.local/share/lsm/guest-agent/");
     rc=spawn_wait(cp);if(rc!=0)return rc;
   }
   std::vector<std::string> run={"ssh","-tt","-o","ConnectTimeout=5","-p",std::to_string(lsm::core::resolve_ssh_port())};
   if(const char*key=(std::getenv("LSM_GUEST_SSH_KEY")?std::getenv("LSM_GUEST_SSH_KEY"):std::getenv("WSM_GUEST_SSH_KEY"));key&&*key){
     run.push_back("-i");run.push_back(key);}
   run.push_back(target);
   run.push_back("sh ~/.local/share/lsm/guest-agent/install-in-guest-linux.sh");
   std::string install_out;
   rc=spawn_capture(run,install_out,true);
   if(rc!=0)return rc;
   std::cout<<"Guest agent installed over SSH.\n";
   if(install_out.find("screen_recording_grant=granted")==std::string::npos){
     // Identity is final now; run the measured csr cycle so the grant
     // does not depend on the user finding the Privacy toggle. Only for
     // the loopback-forwarded VM this CLI manages.
     std::string tgt=target;
     bool loopback=tgt.find("@127.0.0.1")!=std::string::npos||tgt=="127.0.0.1";
     std::string vm_name=lsm::core::resolve_vm_name();
     std::string vm_dir=lsm::core::resolve_vm_dir(root);
     if(!loopback||!fs::exists(fs::path(vm_dir)/"opencore.qcow2")){
       std::cout<<"Screen Recording: allow lsm-guest-agent in macOS Settings > "
                  "Privacy & Security > Screen & System Audio Recording.\n";
     }else{
       std::cout<<"Granting Screen Recording automatically (one temporary "
                  "csr-active-config=0x02 boot, restored afterwards)...\n";
       auto ssh_cmd=[&](const std::string& remote,std::string& out){
         std::vector<std::string> a={"ssh","-o","BatchMode=yes","-o","ConnectTimeout=8",
           "-p",std::to_string(lsm::core::resolve_ssh_port())};
         if(const char*key=(std::getenv("LSM_GUEST_SSH_KEY")?std::getenv("LSM_GUEST_SSH_KEY"):std::getenv("WSM_GUEST_SSH_KEY"));key&&*key){a.push_back("-i");a.push_back(key);}
         a.push_back(tgt);a.push_back(remote);
         return spawn_capture(a,out);
       };
       auto hostfwd=[&]{
         lsm::core::QmpUnixClient qmp(vm_dir+"/qmp.sock");std::string resp;
         for(auto [hp,gp]:{std::pair<int,int>{lsm::core::resolve_ssh_port(),22},
                           {lsm::core::resolve_agent_port(),4445}})
           qmp.execute("{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"hostfwd_add net0 tcp:127.0.0.1:"
             +std::to_string(hp)+"-:"+std::to_string(gp)+"\"}}",resp,1500);
       };
       auto vm_running=[&]{
         lsm::core::QmpUnixClient qmp(vm_dir+"/qmp.sock");std::string resp;
         return qmp.execute("{\"execute\":\"query-status\"}",resp,1500);
       };
       lsm::runtime::TccGrantHooks hooks;
       hooks.ssh=ssh_cmd;
       hooks.wait_guest_ready=[&](int timeout_s){
         for(int t=0;t<timeout_s;t+=5){
           hostfwd();std::string out;
           if(ssh_cmd("pgrep -x Finder >/dev/null",out)==0)return true;
           if(!vm_running())run_reims(root,{"start","--headless",vm_name});
           std::this_thread::sleep_for(std::chrono::seconds(5));
         }
         return false;
       };
       hooks.stop_vm=[&](int timeout_s){
         std::string out;ssh_cmd("sudo -n shutdown -h now",out);
         for(int t=0;t<timeout_s&&vm_running();++t)
           std::this_thread::sleep_for(std::chrono::seconds(1));
         if(vm_running())run_reims(root,{"stop",vm_name,"--force"});
         for(int t=0;t<30&&vm_running();++t)
           std::this_thread::sleep_for(std::chrono::seconds(1));
         return !vm_running();
       };
       hooks.start_vm=[&]{
         run_reims(root,{"set",vm_name,"--ssh-port",
                         std::to_string(lsm::core::resolve_ssh_port())});
         if(run_reims(root,{"start","--headless",vm_name})!=0)return false;
         for(int i=0;i<10;++i){hostfwd();std::this_thread::sleep_for(std::chrono::seconds(1));}
         return true;
       };
       hooks.log=[](const std::string& line){std::cout<<line<<"\n";};
       auto grant=lsm::runtime::tcc_auto_grant(vm_dir+"/opencore.qcow2",hooks);
       std::cout<<"Screen Recording: "
                <<lsm::runtime::tcc_grant_status_name(grant.status)
                <<" - "<<grant.detail<<"\n";
       if(!grant.csr_restored)return 1;
     }
   }
   std::cout<<"For auto-login / sleep suppression on this imported disk, run: "
              "lsm guest-session enable\n";
   return 0;
 }

 if(cmd=="usb"){
   std::string sub=argc>=3?argv[2]:"list";
   if(sub=="grant-permission"){
     // Direct terminal route: read the persistent selection, stage
     // the udev rule, install it with sudo (pkexec when no TTY).
     std::string root=lsm::core::resolve_lsm_root();
     fs::path cfg=fs::path(root)/"runtime"/"config";
     std::ifstream f(cfg/"usb-passthrough.txt");
     std::string text((std::istreambuf_iterator<char>(f)),std::istreambuf_iterator<char>());
     auto sel=lsm::runtime::usb_selection_parse(text);
     if(sel.empty()){
       std::cerr<<"No USB device is selected yet. Run 'lsm usb list', then "
                  "'lsm usb attach <key>', then grant permission.\n";return 1;}
     std::error_code ec;fs::create_directories(cfg,ec);
     fs::path staged=cfg/"70-lsm-usb-passthrough.rules";
     {std::ofstream o(staged,std::ios::trunc);o<<lsm::runtime::usb_udev_rules(sel);
      if(!o){std::cerr<<"Could not stage the udev rule.\n";return 1;}}
     std::string script="install -m 0644 \"$1\" /etc/udev/rules.d/70-lsm-usb-passthrough.rules && "
       "udevadm control --reload-rules && udevadm trigger --subsystem-match=usb --action=change";
     std::vector<std::string> argv2;
     if(::isatty(STDIN_FILENO))argv2={"sudo","/bin/sh","-c",script,"lsm-usb",staged.string()};
     else argv2={"pkexec","/bin/sh","-c",script,"lsm-usb",staged.string()};
     int rc=spawn_wait(argv2);
     if(rc!=0){std::cerr<<"Installing the USB permission rule failed.\n";return 1;}
     std::cout<<"USB access allowed for the selected devices. "
                "If a device still cannot connect, unplug and replug it.\n";
     return 0;
   }
   if(sub!="list"&&sub!="attach"&&sub!="detach"){
     std::cerr<<"usage: lsm usb list|attach <key|vvvv:pppp|bus:address>|detach <key|vvvv:pppp|bus:address>|grant-permission\n";
     return 2;}
   if(!ensure_daemon()){std::cerr<<"lsmd could not be started\n";return 1;}
   if(sub=="list"){
     std::string j=http_request("GET","/api/usb/devices");
     if(j.find("\"ok\":true")==std::string::npos){std::cout<<j<<"\n";return 1;}
     auto field=[&](const std::string& obj,const std::string& key)->std::string{
       std::string pat="\""+key+"\":\"";auto p=obj.find(pat);
       if(p==std::string::npos)return {};p+=pat.size();
       std::string o;for(;p<obj.size();++p){if(obj[p]=='\\'&&p+1<obj.size())o+=obj[++p];
         else if(obj[p]=='"')break;else o+=obj[p];}return o;};
     auto num=[&](const std::string& obj,const std::string& key)->std::string{
       std::string pat="\""+key+"\":";auto p=obj.find(pat);
       if(p==std::string::npos)return "0";p+=pat.size();
       size_t e=p;while(e<obj.size()&&(std::isdigit((unsigned char)obj[e])))++e;
       return obj.substr(p,e-p);};
     bool any=false;
     for(size_t s=0;;){
       auto p=j.find("\"key\":\"",s);if(p==std::string::npos)break;
       auto obj_start=j.rfind('{',p);auto obj_end=j.find('}',p);
       std::string obj=j.substr(obj_start,obj_end-obj_start);
       any=true;
       unsigned vendor=std::stoul(num(obj,"vendor")),product=std::stoul(num(obj,"product"));
       std::string name=field(obj,"name"),mfr=field(obj,"manufacturer");
       std::cout<<(obj.find("\"attached\":true")!=std::string::npos?"[connected] ":
                   obj.find("\"selected\":true")!=std::string::npos?"[selected]  ":"            ")
                <<lsm::runtime::usb_hex4(vendor)<<":"<<lsm::runtime::usb_hex4(product)<<"  "
                <<(mfr.empty()?"":mfr+" ")<<(name.empty()?"(unnamed device)":name)
                <<"  bus "<<num(obj,"bus")<<" addr "<<num(obj,"address")
                <<"  "<<field(obj,"kind")
                <<(obj.find("\"present\":false")!=std::string::npos?"  (not plugged in)":"")
                <<(obj.find("\"writable\":false")!=std::string::npos&&
                   obj.find("\"present\":false")==std::string::npos?"  (no permission)":"")
                <<"\n            key: "<<field(obj,"key")<<"\n";
       std::string err=field(obj,"error");
       if(!err.empty())std::cout<<"            error: "<<err<<"\n";
       s=obj_end;
     }
     if(!any)std::cout<<"No USB devices found (hubs are not listed).\n";
     if(j.find("\"permission_needed\":true")!=std::string::npos)
       std::cout<<"A selected device has no permission yet: run 'lsm usb grant-permission'.\n";
     if(j.find("\"vm_running\":false")!=std::string::npos)
       std::cout<<"macOS is not running; selected devices connect when it starts.\n";
     return 0;
   }
   if(argc<4){std::cerr<<"usage: lsm usb "<<sub<<" <key|vvvv:pppp|bus:address>\n";return 2;}
   std::string resp=http_request("POST","/api/usb/"+sub,argv[3]);
   std::cout<<resp<<"\n";
   return resp.find("\"ok\":true")!=std::string::npos?0:1;
 }

 if(cmd=="display-mode"){
   if(!ensure_daemon()){std::cerr<<"lsmd could not be started\n";return 1;}
   if(argc>=3){
     std::string mode=argv[2];
     if(mode!="window"&&mode!="desktop"){
       std::cerr<<"Error: display mode must be window or desktop\n";return 2;}
     std::string resp=http_request("POST","/api/settings/display-mode",mode);
     std::cout<<resp<<"\n";
     return resp.find("\"ok\":true")!=std::string::npos?0:1;
   }
   std::cout<<http_request("GET","/api/settings/display-mode")<<"\n";return 0;
 }
 if(cmd=="display-backend"){
   if(!ensure_daemon()){std::cerr<<"lsmd could not be started\n";return 1;}
   if(argc>=3){
     std::string backend=argv[2];
     if(backend!="auto"&&backend!="x11"&&backend!="wayland"){
       std::cerr<<"Error: display backend must be auto, x11 or wayland\n";return 2;}
     std::string resp=http_request("POST","/api/settings/display-backend",backend);
     std::cout<<resp<<"\n";
     return resp.find("\"ok\":true")!=std::string::npos?0:1;
   }
   std::cout<<http_request("GET","/api/settings/display-backend")<<"\n";return 0;
 }
 if(cmd=="display-scale"){
   if(!ensure_daemon()){std::cerr<<"lsmd could not be started\n";return 1;}
   if(argc>=3){
     std::string resp=http_request("POST","/api/settings/display-scale",argv[2]);
     std::cout<<resp<<"\n";
     return resp.find("\"ok\":true")!=std::string::npos?0:1;
   }
   std::cout<<http_request("GET","/api/settings/display-scale")<<"\n";return 0;
 }
 usage();return cmd=="--help"||cmd=="-h"||cmd=="help"?0:2;
}
