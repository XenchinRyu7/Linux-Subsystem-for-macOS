#include "lsm/host_probe.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/ioctl.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <thread>
#include <unistd.h>
#include <vector>
#ifdef __linux__
#include <linux/kvm.h>
#endif
namespace lsm::core {
namespace {
std::string esc(const std::string& s){std::string o;for(char c:s){if(c=='"'||c=='\\'){o+='\\';o+=c;}else if(c=='\n')o+="\\n";else o+=c;}return o;}
std::string read_first(const std::filesystem::path& p){std::ifstream f(p);std::string s;std::getline(f,s);return s;}
uint32_t hex_u32(const std::string& s){try{return static_cast<uint32_t>(std::stoul(s,nullptr,0));}catch(...){return 0;}}
bool has_vulkan_icd(){
 namespace fs=std::filesystem; std::error_code ec;
 for(const char* env:{"VK_DRIVER_FILES","VK_ICD_FILENAMES"}){
   if(const char* v=std::getenv(env);v&&*v)return true;
 }
 for(const char* dir:{"/usr/share/vulkan/icd.d","/etc/vulkan/icd.d"}){
   if(fs::exists(dir,ec)&&!fs::is_empty(dir,ec))return true;
 }
 return false;
}
struct DrmCard{
 int index=0;
 std::string name;
 std::string driver;
 uint32_t vendor_id=0;
 uint32_t device_id=0;
 bool boot_vga=false;
 bool has_connected_display=false;
 bool has_internal_panel=false;
};
std::vector<DrmCard> enumerate_drm_cards(){
 namespace fs=std::filesystem; std::error_code ec;
 std::vector<DrmCard> cards;
 std::vector<fs::path> entries;
 for(auto& e:fs::directory_iterator("/sys/class/drm",ec))entries.push_back(e.path());
 for(const auto& p:entries){
   std::string n=p.filename().string();
   if(n.rfind("card",0)!=0||n.find('-')!=std::string::npos||n.size()<=4)continue;
   std::string num=n.substr(4);
   if(!std::all_of(num.begin(),num.end(),[](unsigned char c){return std::isdigit(c)!=0;}))continue;
   DrmCard c;
   try{c.index=std::stoi(num);}catch(...){continue;}
   c.name=n;
   fs::path dev=p/"device";
   c.vendor_id=hex_u32(read_first(dev/"vendor"));
   c.device_id=hex_u32(read_first(dev/"device"));
   auto link=fs::read_symlink(dev/"driver",ec); if(!ec)c.driver=link.filename().string();
   c.boot_vga=(read_first(dev/"boot_vga")=="1");
   std::string prefix=n+"-";
   for(const auto& conn:entries){
     std::string cn=conn.filename().string();
     if(cn.rfind(prefix,0)!=0)continue;
     std::string suffix=cn.substr(prefix.size());
     if(suffix.rfind("eDP",0)==0||suffix.rfind("LVDS",0)==0)c.has_internal_panel=true;
     if(read_first(conn/"status")=="connected")c.has_connected_display=true;
   }
   cards.push_back(std::move(c));
 }
 std::sort(cards.begin(),cards.end(),[](const DrmCard& a,const DrmCard& b){
   if(a.has_connected_display!=b.has_connected_display)return a.has_connected_display>b.has_connected_display;
   if(a.boot_vga!=b.boot_vga)return a.boot_vga>b.boot_vga;
   if(a.driver.empty()!=b.driver.empty())return !a.driver.empty();
   return a.index<b.index;
 });
 return cards;
}
std::string hex4(uint32_t v){
 char buf[16]; std::snprintf(buf,sizeof(buf),"%04x",v&0xffffu); return buf;
}
}
WhpxCapabilities probe_whpx(bool){WhpxCapabilities r;r.error_detail="WHPX is Windows-only; Linux uses KVM";return r;}
KvmCapabilities probe_kvm(){
 KvmCapabilities r; r.device_present=std::filesystem::exists("/dev/kvm");
 int fd=::open("/dev/kvm",O_RDWR|O_CLOEXEC);
 if(fd<0){r.error_detail=std::strerror(errno);return r;}
 r.accessible=true;
#ifdef KVM_GET_API_VERSION
 r.api_version=::ioctl(fd,KVM_GET_API_VERSION,0);
 if(r.api_version<0){r.error_detail=std::strerror(errno);r.api_version=0;}
#endif
 ::close(fd); return r;
}
GpuAdapterInfo probe_primary_gpu(){
 GpuAdapterInfo g;
 auto cards=enumerate_drm_cards();
 if(cards.empty()){g.name="unknown";return g;}
 const DrmCard& best=cards.front();
 g.vendor_id=best.vendor_id;
 g.device_id=best.device_id;
 std::ostringstream name;
 name<<(best.driver.empty()?"DRM GPU":best.driver)<<" "<<std::hex<<g.vendor_id<<":"<<g.device_id;
 g.name=name.str();
 if(g.vendor_id==0x10de)g.is_discrete=true;
 else if(g.vendor_id==0x1002)g.is_discrete=!best.has_internal_panel;
 else g.is_discrete=false;
 // Vulkan ICD presence is evidence of a Vulkan stack, not a device capability proof.
 g.vulkan_supported=has_vulkan_icd();
 return g;
}
std::string resolve_vulkan_device_select(){
 if(const char* v=std::getenv("LSM_VULKAN_DEVICE");v&&*v){
   std::string s=v;
   std::string low=s;
   std::transform(low.begin(),low.end(),low.begin(),[](unsigned char c){return static_cast<char>(std::tolower(c));});
   if(low=="auto"||low=="none"||low=="off")return {};
   return s;
 }
 // Respect any explicit Vulkan/Prime selection already set by the caller.
 for(const char* env:{"MESA_VK_DEVICE_SELECT","DRI_PRIME","VK_LOADER_DEVICE_SELECT"}){
   if(const char* v=std::getenv(env);v&&*v)return {};
 }
 // Hybrid AMD (amdgpu/RADV) + NVIDIA open-source (nouveau/NVK): reims-vgpu's
 // untimed auto-pick prefers discrete over integrated, which lands on NVK and
 // wakes the dGPU from RTD3. Default safely to the active amdgpu/RADV card;
 // users can still opt into NVK via LSM_VULKAN_DEVICE=10de:xxxx! or reims-ctl.
 auto cards=enumerate_drm_cards();
 if(cards.size()<2)return {};
 bool has_nouveau=false;
 const DrmCard* amd_active=nullptr;
 for(const auto& c:cards){
   if(c.vendor_id==0x10de&&c.driver=="nouveau")has_nouveau=true;
   if(!amd_active&&c.vendor_id==0x1002&&c.driver=="amdgpu"&&(c.has_connected_display||c.boot_vga))amd_active=&c;
 }
 if(has_nouveau&&amd_active&&amd_active->device_id!=0){
   return hex4(amd_active->vendor_id)+":"+hex4(amd_active->device_id)+"!";
 }
 return {};
}
void apply_vulkan_device_env(){
 std::string sel=resolve_vulkan_device_select();
 if(sel.empty())return;
 ::setenv("MESA_VK_DEVICE_SELECT",sel.c_str(),1);
 std::string loader=sel;
 if(!loader.empty()&&loader.back()=='!')loader.pop_back();
 auto colon=loader.find(':');
 if(colon!=std::string::npos){
   std::string ven=loader.substr(0,colon), dev=loader.substr(colon+1);
   if(ven.rfind("0x",0)!=0&&ven.rfind("0X",0)!=0)ven="0x"+ven;
   if(dev.rfind("0x",0)!=0&&dev.rfind("0X",0)!=0)dev="0x"+dev;
   ::setenv("VK_LOADER_DEVICE_SELECT",(ven+":"+dev).c_str(),1);
 }
}
HostSystemReport probe_host_system(const std::string& root){
 HostSystemReport r; r.lsm_root=root.empty()?resolve_lsm_root():root;
 utsname u{}; if(::uname(&u)==0)r.os_version=std::string(u.sysname)+" "+u.release+" "+u.machine;
 std::ifstream cpu("/proc/cpuinfo"); std::string line;
 while(std::getline(cpu,line)){if(line.rfind("model name",0)==0){auto p=line.find(':');if(p!=std::string::npos){r.cpu_name=line.substr(p+2);break;}}}
 r.logical_cpus=std::thread::hardware_concurrency();
 std::ifstream mem("/proc/meminfo"); std::string k,unit; uint64_t kb=0;
 while(mem>>k>>kb>>unit){if(k=="MemTotal:")r.total_ram_bytes=kb*1024;else if(k=="MemAvailable:")r.avail_ram_bytes=kb*1024;}
 r.whpx=probe_whpx(false); r.kvm=probe_kvm(); r.primary_gpu=probe_primary_gpu();
 std::error_code ec; std::filesystem::create_directories(r.lsm_root,ec);
 struct statvfs sv{}; if(::statvfs(r.lsm_root.c_str(),&sv)==0)r.storage_free_bytes=static_cast<uint64_t>(sv.f_bavail)*sv.f_frsize;
 return r;
}
std::string host_report_to_json(const HostSystemReport& r){
 std::ostringstream o;o<<"{\n  \"os_version\": \""<<esc(r.os_version)<<"\",\n  \"cpu_name\": \""<<esc(r.cpu_name)
 <<"\",\n  \"logical_cpus\": "<<r.logical_cpus<<",\n  \"total_ram_mb\": "<<r.total_ram_bytes/1048576
 <<",\n  \"avail_ram_mb\": "<<r.avail_ram_bytes/1048576<<",\n  \"lsm_root\": \""<<esc(r.lsm_root)
 <<"\",\n  \"storage_free_gb\": "<<r.storage_free_bytes/1073741824
 <<",\n  \"kvm\": {\"device_present\": "<<(r.kvm.device_present?"true":"false")
 <<", \"accessible\": "<<(r.kvm.accessible?"true":"false")<<", \"api_version\": "<<r.kvm.api_version
 <<", \"error_detail\": \""<<esc(r.kvm.error_detail)<<"\"},\n  \"whpx\": {\"partition_create_verified\": false, \"error_detail\": \""<<esc(r.whpx.error_detail)
 <<"\"},\n  \"gpu\": {\"name\": \""<<esc(r.primary_gpu.name)<<"\", \"vendor_id\": "<<r.primary_gpu.vendor_id
 <<", \"device_id\": "<<r.primary_gpu.device_id<<", \"is_discrete\": "<<(r.primary_gpu.is_discrete?"true":"false")
 <<", \"vulkan_supported\": "<<(r.primary_gpu.vulkan_supported?"true":"false")<<"}\n}";
 return o.str();
}
} // namespace lsm::core
