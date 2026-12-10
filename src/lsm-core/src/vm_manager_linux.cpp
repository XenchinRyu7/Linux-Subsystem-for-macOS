#include "lsm/vm_manager.hpp"
#include "lsm/host_probe.hpp"
#include "lsm/qmp_unix.hpp"
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
namespace lsm::core {
namespace {
std::string shell_quote(const std::string& s){std::string o="'";for(char c:s){if(c=='\'')o+="'\\''";else o+=c;}return o+"'";}
std::string drive_arg(const std::string& id,const std::string& path,const std::string& extra=""){
 std::string fmt="raw"; auto p=std::filesystem::path(path).extension().string();
 if(p==".qcow2")fmt="qcow2"; else if(p==".vmdk")fmt="vmdk"; else if(p==".img"||p==".iso"||p==".raw")fmt="raw";
 return "id="+id+",if=none,format="+fmt+",file="+path+extra;
}
int64_t now_ms(){return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();}
}
VmManager::~VmManager(){ if(pid_>0){int st=0; if(::waitpid(static_cast<pid_t>(pid_),&st,WNOHANG)==0){/* do not kill guest on manager object destruction */}} }
std::vector<std::string> VmManager::build_qemu_argv(const VmConfig& cfg) const {
 std::vector<std::string> a; auto add=[&](std::string s){a.push_back(std::move(s));};
 // -name is the QEMU window/process title: LSM branding, not the
 // internal VM name (cfg.name still names logs and the VM folder).
 add(cfg.qemu_binary); add("-name"); add("Linux Subsystem for macOS");
 add("-machine"); add("q35,memory-backend=ram,max-ram-below-4g=1G");
 add("-object"); add("memory-backend-ram,id=ram,size="+std::to_string(cfg.ram_mb)+"M,share=on");
 if(cfg.enable_kvm){add("-accel");add("kvm");}
 add("-m");add(std::to_string(cfg.ram_mb)+"M");
 add("-cpu");add("Skylake-Client-noTSX-IBRS,kvm=on,vendor=GenuineIntel,+invtsc,vmware-cpuid-freq=on,+ssse3,+sse4.2,+popcnt,+avx,+aes,+xsave,+xsaveopt,check");
 add("-smp");add(std::to_string(cfg.vcpus)+",sockets=1,cores="+std::to_string(cfg.vcpus)+",threads=1");
 add("-global");add("ICH9-LPC.acpi-pci-hotplug-with-bridge-support=off");
 add("-global");add("ICH9-LPC.disable_s3=1");
 add("-device");add("pcie-root-port,bus=pcie.0,addr=0x1,slot=1,speed=16,width=32");
 if(!cfg.smc_osk.empty()){add("-device");add("isa-applesmc,osk="+cfg.smc_osk);}
 add("-smbios");add("type=2");add("-smbios");add("type=17,speed=2666,memory_type=26");
 if(std::filesystem::exists(cfg.ovmf_code_path)){add("-drive");add("if=pflash,format=raw,readonly=on,file="+cfg.ovmf_code_path);}
 if(std::filesystem::exists(cfg.ovmf_vars_path)){add("-drive");add("if=pflash,format=raw,file="+cfg.ovmf_vars_path);}
 add("-device");add("ich9-ahci,id=sata,addr=0x2");
 if(std::filesystem::exists(cfg.opencore_disk)){
   bool iso=std::filesystem::path(cfg.opencore_disk).extension()==".iso";
   add("-drive");add(drive_arg("OpenCore",cfg.opencore_disk,iso?",media=cdrom,readonly=on":""));
   add("-device");add(std::string(iso?"ide-cd":"ide-hd")+",bus=sata.2,drive=OpenCore,bootindex=1");
 }
 if(std::filesystem::exists(cfg.system_disk)){add("-drive");add(drive_arg("MacHDD",cfg.system_disk,",cache.no-flush=on"));add("-device");add("ide-hd,bus=sata.3,drive=MacHDD,rotation_rate=1");}
 if(cfg.enable_reims_vgpu){
   add("-vga");add("none");add("-device");
   std::string d="reims-graphics-pci,id=gfx,bus=pcie.0,addr=0x4,resolution="+std::to_string(cfg.display_width)+"x"+std::to_string(cfg.display_height);
   if(std::filesystem::exists(cfg.reims_rom_path))d+=",romfile="+cfg.reims_rom_path;
   add(d);
 } else {add("-device");add("VGA,vgamem_mb=64");}
 if(cfg.headless||cfg.display_backend=="none"){add("-display");add("none");}
 else if(cfg.display_backend=="vnc"){add("-display");add("vnc=127.0.0.1:15");}
 else {add("-display");add(cfg.display_backend);}
 add("-device");add("qemu-xhci,id=xhci,addr=0x5,conditional-intr-mapping=on,p2=7,p3=7");
 add("-device");add("usb-kbd,bus=xhci.0");add("-device");add("usb-tablet,bus=xhci.0");
 add("-netdev");add("user,id=net0,ipv6=off,hostfwd=tcp:127.0.0.1:"+std::to_string(cfg.agent_port)+"-:4445"+",hostfwd=tcp:127.0.0.1:"+std::to_string(cfg.ssh_forward_port)+"-:22");
 add("-device");add("virtio-net-pci,netdev=net0,addr=0x3");
 if(cfg.audio_backend!="none"&&!cfg.audio_backend.empty()){
   add("-audiodev");add(cfg.audio_backend+",id=snd0");add("-device");add("virtio-sound-pci,id=audio,audiodev=snd0,addr=0x7,streams=1");
 }
 if(!cfg.qmp_socket.empty()){add("-qmp");add("unix:"+cfg.qmp_socket+",server=on,wait=off");}
 add("-qmp");add("tcp:127.0.0.1:"+std::to_string(cfg.qmp_port)+",server=on,wait=off");
 add("-serial");add("file:"+(std::filesystem::path(cfg.log_dir)/(cfg.name+"-serial.log")).string());
 return a;
}
std::string VmManager::build_qemu_command(const VmConfig& cfg) const {
 auto argv=build_qemu_argv(cfg);std::ostringstream o;for(size_t i=0;i<argv.size();++i){if(i)o<<' ';o<<shell_quote(argv[i]);}return o.str();
}
std::string VmManager::read_qemu_log_tail(size_t max_lines) const {
 if(qemu_log_path_.empty())return {};std::ifstream f(qemu_log_path_);if(!f)return {};
 std::deque<std::string> lines;std::string line;while(std::getline(f,line)){lines.push_back(line);if(lines.size()>max_lines)lines.pop_front();}
 std::ostringstream o;for(size_t i=0;i<lines.size();++i){if(i)o<<"\n";o<<lines[i];}return o.str();
}
bool VmManager::start(const VmConfig& cfg,std::string& err){
 if(pid_>0){int st=0;pid_t r=::waitpid(static_cast<pid_t>(pid_),&st,WNOHANG);if(r==0){err="VM is already running (PID "+std::to_string(pid_)+").";return false;}pid_=0;}
 config_=cfg;
 auto exists_exec=[&](const std::string&p){return ::access(p.c_str(),X_OK)==0;};
 if(!exists_exec(cfg.qemu_binary)){
   // Allow PATH lookup names.
   if(cfg.qemu_binary.find('/')!=std::string::npos){err="QEMU binary not found or not executable: "+cfg.qemu_binary;last_error_=err;state_=VmState::Crashed;return false;}
 }
 if(!std::filesystem::exists(cfg.system_disk)||(!cfg.allow_missing_opencore&&!std::filesystem::exists(cfg.opencore_disk))){
   err="macOS virtual disk or OpenCore image not found. Provision macOS first (missing system_disk="+cfg.system_disk+", opencore="+cfg.opencore_disk+").";
   last_error_=err;state_=VmState::NotInstalled;return false;
 }
 std::string probe; if(send_qmp_command("{\"execute\":\"query-status\"}",probe)){
   err="Another QEMU instance is already listening on QMP socket/port.";last_error_=err;return false;
 }
 std::error_code ec;std::filesystem::create_directories(cfg.log_dir,ec);
 if(!cfg.qmp_socket.empty())std::filesystem::create_directories(std::filesystem::path(cfg.qmp_socket).parent_path(),ec);
 qemu_log_path_=(std::filesystem::path(cfg.log_dir)/(cfg.name+"-qemu.log")).string();
 last_cmdline_=build_qemu_command(cfg);
 auto argv=build_qemu_argv(cfg);
 pid_t pid=::fork();
 if(pid<0){err=std::string("fork failed: ")+std::strerror(errno);last_error_=err;return false;}
 if(pid==0){
   ::setsid();
   int log=::open(qemu_log_path_.c_str(),O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,0644);
   int devnull=::open("/dev/null",O_RDONLY);
   if(devnull>=0)::dup2(devnull,STDIN_FILENO);
   if(log>=0){::dup2(log,STDOUT_FILENO);::dup2(log,STDERR_FILENO);}
   ::setenv("REIMS_VGPU_WINDOW",cfg.headless?"0":"1",1);::setenv("REIMS_VGPU_LOG","info",1);
   apply_vulkan_device_env();
   std::vector<char*> cargv;for(auto&s:argv)cargv.push_back(s.data());cargv.push_back(nullptr);
   ::execvp(cargv[0],cargv.data());
   std::perror("execvp qemu");::_exit(127);
 }
 pid_=static_cast<uint32_t>(pid);start_tick_ms_=static_cast<uint64_t>(now_ms());state_=VmState::Starting;last_error_.clear();
 std::this_thread::sleep_for(std::chrono::milliseconds(600));
 int st=0;pid_t r=::waitpid(pid,&st,WNOHANG);
 if(r==pid){
   last_exit_code_=WIFEXITED(st)?static_cast<uint32_t>(WEXITSTATUS(st)):128+static_cast<uint32_t>(WTERMSIG(st));
   pid_=0;state_=VmState::Crashed;std::string tail=read_qemu_log_tail(12);
   err="QEMU exited immediately (code "+std::to_string(last_exit_code_)+"): "+(tail.empty()?"no stderr output":tail);
   last_error_=err;return false;
 }
 state_=VmState::Booting;return true;
}
bool VmManager::send_qmp_command(const std::string& cmd,std::string& response) const {
 if(!config_.qmp_socket.empty()&&std::filesystem::exists(config_.qmp_socket)){
   QmpUnixClient q(config_.qmp_socket);return q.execute(cmd,response,1500);
 }
 // TCP fallback is intentionally not implemented here: Linux runtime uses AF_UNIX QMP.
 // If socket file is absent, QEMU is not reachable through the configured channel.
 return false;
}
bool VmManager::stop_graceful(uint32_t timeout_ms){
 if(pid_==0){state_=VmState::Stopped;return true;}
 state_=VmState::Stopping;std::string resp;send_qmp_command("{\"execute\":\"system_powerdown\"}",resp);
 auto deadline=now_ms()+timeout_ms;
 while(now_ms()<deadline){int st=0;pid_t r=::waitpid(static_cast<pid_t>(pid_),&st,WNOHANG);if(r==static_cast<pid_t>(pid_)){last_exit_code_=WIFEXITED(st)?WEXITSTATUS(st):128+WTERMSIG(st);pid_=0;state_=VmState::Stopped;return true;}std::this_thread::sleep_for(std::chrono::milliseconds(100));}
 return force_terminate();
}
bool VmManager::force_terminate(){
 if(pid_==0){state_=VmState::Stopped;return true;}
 ::kill(static_cast<pid_t>(pid_),SIGTERM);
 for(int i=0;i<30;++i){int st=0;if(::waitpid(static_cast<pid_t>(pid_),&st,WNOHANG)==static_cast<pid_t>(pid_)){pid_=0;state_=VmState::Stopped;return true;}std::this_thread::sleep_for(std::chrono::milliseconds(100));}
 ::kill(static_cast<pid_t>(pid_),SIGKILL);int st=0;::waitpid(static_cast<pid_t>(pid_),&st,0);pid_=0;state_=VmState::Stopped;return true;
}
bool VmManager::save_snapshot(const std::string& tag,std::string& err){
 std::string resp;if(!send_qmp_command("{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"savevm "+tag+"\"}}",resp)){err="QMP savevm failed";return false;}return true;
}
bool VmManager::load_snapshot(const std::string& tag,std::string& err){
 std::string resp;if(!send_qmp_command("{\"execute\":\"human-monitor-command\",\"arguments\":{\"command-line\":\"loadvm "+tag+"\"}}",resp)){err="QMP loadvm failed";return false;}return true;
}
VmStatus VmManager::status(bool guest_agent_connected) const {
 VmStatus st{};st.state=state_;st.pid=pid_;st.last_exit_code=last_exit_code_;st.last_error=last_error_;st.qemu_log_path=qemu_log_path_;st.qemu_cmdline=last_cmdline_;
 if(pid_==0){if(!config_.system_disk.empty()&&!std::filesystem::exists(config_.system_disk))st.state=VmState::NotInstalled;return st;}
 int wst=0;pid_t r=::waitpid(static_cast<pid_t>(pid_),&wst,WNOHANG);
 if(r==static_cast<pid_t>(pid_)){
   st.last_exit_code=WIFEXITED(wst)?WEXITSTATUS(wst):128+WTERMSIG(wst);st.pid=0;
   st.state=st.last_exit_code==0?VmState::Stopped:VmState::Crashed;
   if(st.last_exit_code&&st.last_error.empty())st.last_error="QEMU exited with code "+std::to_string(st.last_exit_code)+": "+read_qemu_log_tail(10);
   return st;
 }
 st.uptime_ms=static_cast<uint64_t>(now_ms())-start_tick_ms_;
 std::string resp;st.qmp_reachable=send_qmp_command("{\"execute\":\"query-status\"}",resp);
 st.state=guest_agent_connected?VmState::Ready:(st.qmp_reachable?VmState::WaitingForGuest:VmState::Booting);
 return st;
}
} // namespace lsm::core
