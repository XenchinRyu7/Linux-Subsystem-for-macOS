#include "lsm/guest_bridge.hpp"
#include <arpa/inet.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <functional>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>
namespace lsm::runtime {
namespace {
bool recv_exact(int s,void* buf,size_t len){auto*p=static_cast<uint8_t*>(buf);while(len){ssize_t n=::recv(s,p,len,0);if(n<=0)return false;p+=n;len-=static_cast<size_t>(n);}return true;}
// LZ4 raw-block decode (guest band flags bit2, agent 0.3.16+).
// The guest encodes with the macOS Compression framework
// (COMPRESSION_LZ4_RAW); this is the matching block decoder with
// strict bounds checks: any malformed sequence fails the band and
// the whole frame is dropped, never partially applied.
bool lz4_block_decode(const uint8_t* src,size_t src_len,
                      uint8_t* dst,size_t dst_len){
 size_t ip=0,op=0;
 while(ip<src_len){
  uint32_t token=src[ip++];
  size_t lit_len=token>>4;
  if(lit_len==15){
   uint8_t b;
   do{
    if(ip>=src_len)return false;
    b=src[ip++];lit_len+=b;
   }while(b==255);
  }
  if(lit_len>src_len-ip||lit_len>dst_len-op)return false;
  std::memcpy(dst+op,src+ip,lit_len);
  ip+=lit_len;op+=lit_len;
  if(ip>=src_len)break; // last sequence is literals only
  if(src_len-ip<2)return false;
  size_t offset=src[ip]|(static_cast<size_t>(src[ip+1])<<8);ip+=2;
  if(offset==0||offset>op)return false;
  size_t match_len=token&0xF;
  if(match_len==15){
   uint8_t b;
   do{
    if(ip>=src_len)return false;
    b=src[ip++];match_len+=b;
   }while(b==255);
  }
  match_len+=4;
  if(match_len>dst_len-op)return false;
  // Byte copy: matches may overlap (run-length style).
  for(size_t i=0;i<match_len;++i){dst[op]=dst[op-offset];++op;}
 }
 return op==dst_len;
}
// One writev for header+payload: input callbacks run under the
// compositor lock, and two send()s per scroll/key event doubled the
// syscall + TCP segment count on the input path (TCP_NODELAY).
bool send_frame_gather(int s,const void* hdr,size_t hdr_len,
                       const void* payload,size_t payload_len){
 iovec iov[2]={{const_cast<void*>(hdr),hdr_len},
               {const_cast<void*>(payload),payload_len}};
 int count=payload_len?2:1;
 while(count>0){
  ssize_t n=::writev(s,iov,count);
  if(n<=0)return false;
  while(n>0&&count>0){
   if(static_cast<size_t>(n)>=iov[0].iov_len){
    n-=static_cast<ssize_t>(iov[0].iov_len);
    --count;
    if(count>0)iov[0]=iov[1];
   }else{
    iov[0].iov_base=static_cast<uint8_t*>(iov[0].iov_base)+n;
    iov[0].iov_len-=static_cast<size_t>(n);
    n=0;
   }
  }
 }
 return true;
}
// Persistent band-decode workers. Spawning up to 5 std::threads per
// frame cost more than the RLE decode itself (measured locally:
// 1.11 ms vs 0.54 ms serial for a 1980x1100 dirty span) and churned
// the scheduler against the QEMU vCPU threads. Workers live for the
// process lifetime; the io thread submits one frame's bands, decodes
// band 0 itself, and waits for the rest.
struct BandDecodePool{
 std::mutex mu;
 std::condition_variable cv_start,cv_done;
 const std::function<void(size_t)>* job=nullptr;
 size_t next=0,total=0,done=0;
 uint64_t generation=0;
 BandDecodePool(){
  for(int i=0;i<5;++i)std::thread([this]{worker();}).detach();
 }
 void worker(){
  uint64_t seen=0;
  for(;;){
   const std::function<void(size_t)>* job=nullptr;
   size_t idx=0;
   {
    std::unique_lock<std::mutex> lk(mu);
    cv_start.wait(lk,[&]{
     return generation!=seen&&next<total;});
    seen=generation;
    idx=next++;job=this->job;
   }
   (*job)(idx);
   {
    std::lock_guard<std::mutex> lk(mu);
    if(++done>=total)cv_done.notify_one();
    // More bands than workers (protocol allows 64): re-arm for the
    // same generation instead of waiting for the next frame.
    if(next<total)seen=generation-1;
   }
  }
 }
 // Run job(0..count-1); band 0 on the calling thread.
 void run(size_t count,const std::function<void(size_t)>& job_fn){
  if(count<=1){if(count)job_fn(0);return;}
  {
   std::lock_guard<std::mutex> lk(mu);
   job=&job_fn;next=1;total=count;done=1;++generation;
  }
  cv_start.notify_all();
  job_fn(0);
  std::unique_lock<std::mutex> lk(mu);
  cv_done.wait(lk,[&]{return done>=total;});
  job=nullptr;
 }
};
// Leaked on purpose: detached workers wait on the pool mutex/CVs
// for the process lifetime, so the pool must never be destroyed
// (a static pool's destructor at exit hung shutdown).
BandDecodePool& band_pool(){
 static BandDecodePool* pool=new BandDecodePool();
 return *pool;
}
}
GuestBridge::GuestBridge(compositor::RootlessCompositor& c,services::ClipboardBridge& cb,services::WasapiAudioBridge& a)
 :compositor_(c),clipboard_(cb),audio_(a){}
GuestBridge::~GuestBridge(){stop();}
void GuestBridge::start(const std::string& host,uint16_t port){if(running_.exchange(true))return;host_=host;port_=port;thread_=std::thread(&GuestBridge::io_loop,this);}
void GuestBridge::stop(){
 if(!running_.exchange(false))return;
 {std::lock_guard<std::mutex> lk(send_mutex_);if(sock_!=~static_cast<uintptr_t>(0)){::shutdown(static_cast<int>(sock_),SHUT_RDWR);::close(static_cast<int>(sock_));sock_=~static_cast<uintptr_t>(0);}}
 if(thread_.joinable())thread_.join();connected_=false;
}
bool GuestBridge::send_frame(proto::Channel ch,proto::MsgType type,const void* payload,uint32_t size){
 if(!connected_)return false;std::lock_guard<std::mutex> lk(send_mutex_);if(sock_==~static_cast<uintptr_t>(0))return false;
 proto::FrameHeader hdr{};hdr.channel=static_cast<uint16_t>(ch);hdr.type=static_cast<uint16_t>(type);hdr.seq=seq_.fetch_add(1);hdr.payload_size=size;
 int s=static_cast<int>(sock_);
 // Input callbacks run under the compositor lock; a blocking send to a
 // stalled agent deadlocked the daemon (backend switch join vs pump
 // thread in send, 1.4 MB queued). SO_SNDTIMEO bounds the send; on
 // failure the frame stream may be torn, so drop the connection and
 // let io_loop reconnect instead of wedging every caller.
 if(!send_frame_gather(s,&hdr,sizeof(hdr),payload,size)){
   ::shutdown(s,SHUT_RDWR);return false;
 }
 events_tx_++;return true;
}
void GuestBridge::io_loop(){
 std::vector<uint8_t> payload;
 std::vector<uint8_t> span_buf; // reused band-decode span (no per-frame alloc)
 std::unordered_map<uint64_t,uint64_t> last_frame_ts;
 while(running_){
  int s=::socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,0);
  if(s<0){std::this_thread::sleep_for(std::chrono::milliseconds(500));continue;}
  int one=1;::setsockopt(s,IPPROTO_TCP,TCP_NODELAY,&one,sizeof(one));
  int buf=4*1024*1024;::setsockopt(s,SOL_SOCKET,SO_RCVBUF,&buf,sizeof(buf));
  // Guest heartbeats at least every ~5 s; silence means a half-dead
  // socket (agent restarted / VM snapshot), so reconnect instead of
  // showing frozen windows forever.
  timeval rto{15,0};::setsockopt(s,SOL_SOCKET,SO_RCVTIMEO,&rto,sizeof(rto));
  timeval sto{0,250000};::setsockopt(s,SOL_SOCKET,SO_SNDTIMEO,&sto,sizeof(sto));
  ::setsockopt(s,SOL_SOCKET,SO_SNDBUF,&buf,sizeof(buf));
  sockaddr_in addr{};addr.sin_family=AF_INET;addr.sin_port=htons(port_);
  if(::inet_pton(AF_INET,host_.c_str(),&addr.sin_addr)!=1||::connect(s,reinterpret_cast<sockaddr*>(&addr),sizeof(addr))!=0){::close(s);std::this_thread::sleep_for(std::chrono::milliseconds(500));continue;}
  {std::lock_guard<std::mutex> lk(send_mutex_);sock_=static_cast<uintptr_t>(s);}
  // New guest session: window ids from a previous boot are meaningless.
  compositor_.clear_windows();
  last_frame_ts.clear();
  session_frames_=0;
  connected_=true;
  while(running_){
   proto::FrameHeader hdr{};if(!recv_exact(s,&hdr,sizeof(hdr))||!proto::validate_header(hdr))break;
   payload.resize(hdr.payload_size);if(hdr.payload_size&&!recv_exact(s,payload.data(),hdr.payload_size))break;
   frames_rx_++;session_frames_++;auto type=static_cast<proto::MsgType>(hdr.type);
   if(type==proto::MsgType::WindowCreated||type==proto::MsgType::WindowUpdated){
     if(payload.size()>=sizeof(proto::WindowDescriptor)){proto::WindowDescriptor d{};std::memcpy(&d,payload.data(),sizeof(d));size_t max_title=payload.size()-sizeof(d);size_t tlen=std::min<size_t>(d.title_len,max_title);std::string full(reinterpret_cast<const char*>(payload.data()+sizeof(d)),tlen);
       std::string title=full,identity;
       auto nl=full.rfind('\n');
       if(nl!=std::string::npos&&full.find('.',nl)!=std::string::npos){
         title=full.substr(0,nl);identity=full.substr(nl+1);}
       compositor_.create_or_update_window(d,title,identity);
       if(!identity.empty()){
         std::function<void(const std::string&)> cb;
         {std::lock_guard<std::mutex> lk(bundle_cb_mutex_);cb=on_window_bundle_;}
         if(cb)cb(identity);
       }}
   }else if(type==proto::MsgType::WindowDestroyed){
     if(payload.size()>=sizeof(uint64_t)){uint64_t id=0;std::memcpy(&id,payload.data(),sizeof(id));last_frame_ts.erase(id);compositor_.destroy_window(id);}
   }else if(type==proto::MsgType::WindowFrame){
     if(payload.size()>sizeof(proto::WindowFrameHeader)){proto::WindowFrameHeader fh{};std::memcpy(&fh,payload.data(),sizeof(fh));size_t avail=payload.size()-sizeof(fh);size_t need=static_cast<size_t>(fh.stride)*fh.height;
       // Capture-time ordering: polling captures can finish after a
       // newer streamed frame was already presented. Applying the
       // older diff reverted rows and repeated text; drop it.
       bool stale_frame=false;
       if(fh.timestamp_us){
         auto it=last_frame_ts.find(fh.window_id);
         if(it!=last_frame_ts.end()&&fh.timestamp_us<=it->second)stale_frame=true;
         else last_frame_ts[fh.window_id]=fh.timestamp_us;
       }
       if(stale_frame){
         static uint64_t stale_drops=0;
         if(++stale_drops%100==1)
           std::fprintf(stderr,"[bridge] stale frame drops=%llu wid=%llu ts=%llu\n",
             (unsigned long long)stale_drops,
             (unsigned long long)fh.window_id,
             (unsigned long long)fh.timestamp_us);
       }
       else
       if(fh.pixel_format==0&&need>0&&need<=avail)compositor_.present_bgra_frame(fh.window_id,fh.width,fh.height,fh.stride,payload.data()+sizeof(fh),fh.dirty_x,fh.dirty_y,fh.dirty_w,fh.dirty_h);
       else if(fh.pixel_format==4&&fh.dirty_h>0&&fh.dirty_y+fh.dirty_h<=fh.height&&
               static_cast<size_t>(fh.stride)*fh.dirty_h<=avail)
         // Dirty row-span payload (guest diff): compositor copies the
         // span into its retained frame at dirty_y.
         compositor_.present_bgra_frame(fh.window_id,fh.width,fh.height,fh.stride,payload.data()+sizeof(fh),0,fh.dirty_y,fh.width,fh.dirty_h,true);
       else if(fh.pixel_format==5&&fh.dirty_h>0&&fh.dirty_y+fh.dirty_h<=fh.height&&
               fh.iosurface_id>0&&fh.iosurface_id<=avail){
         // zlib-compressed dirty row-span (guest agent 0.3.1+).
         static void* z=dlopen("libz.so.1",RTLD_NOW|RTLD_LOCAL);
         using UncompressFn=int(*)(unsigned char*,unsigned long*,const unsigned char*,unsigned long);
         static auto uncompress_fn=z?reinterpret_cast<UncompressFn>(dlsym(z,"uncompress")):nullptr;
         if(uncompress_fn){
           size_t span_need=static_cast<size_t>(fh.stride)*fh.dirty_h;
           std::vector<uint8_t> raw(span_need);
           unsigned long raw_len=span_need;
           if(uncompress_fn(raw.data(),&raw_len,payload.data()+sizeof(fh),
                            static_cast<unsigned long>(fh.iosurface_id))==0&&raw_len==span_need)
             compositor_.present_bgra_frame(fh.window_id,fh.width,fh.height,fh.stride,raw.data(),0,fh.dirty_y,fh.width,fh.dirty_h,true);
         }
       }
       else if((fh.pixel_format==6||fh.pixel_format==7)&&fh.dirty_h>0&&fh.dirty_y+fh.dirty_h<=fh.height&&
               fh.iosurface_id>=(fh.pixel_format==7?16u:4u)&&fh.iosurface_id<=avail){
         // Banded frame (guest agent 0.3.3+): uint32 band_count, per
         // band {y,h,len,flags} (flags bit0=raw else zlib), then band
         // payloads. Bands decompress into one span buffer and
         // present once; the guest diffs/compresses bands in parallel.
         // Format 7 (scroll-shift): {int32 dy, uint32 region_y,
         // uint32 region_h} precedes the band payload; the retained
         // frame is shifted after bands validate, before present.
         const uint8_t* p=payload.data()+sizeof(fh);
         int32_t shift_dy=0;uint32_t shift_y=0,shift_h=0;
         size_t shift_bytes=0;
         if(fh.pixel_format==7){
           std::memcpy(&shift_dy,p,4);std::memcpy(&shift_y,p+4,4);
           std::memcpy(&shift_h,p+8,4);shift_bytes=12;p+=12;
         }
         uint32_t band_count=0;std::memcpy(&band_count,p,4);
         size_t table_bytes=4+static_cast<size_t>(band_count)*16;
         if(band_count>0&&band_count<=256&&
            shift_bytes+table_bytes<=fh.iosurface_id){
           struct Band{uint32_t y,h,len,flags;const uint8_t* data;};
           std::vector<Band> bands;bands.reserve(band_count);
           size_t off=table_bytes;bool valid=true;
           for(uint32_t i=0;i<band_count&&valid;++i){
             Band b{};std::memcpy(&b.y,p+4+i*16,4);std::memcpy(&b.h,p+8+i*16,4);
             std::memcpy(&b.len,p+12+i*16,4);std::memcpy(&b.flags,p+16+i*16,4);
             if(b.h==0||b.y<fh.dirty_y||b.y+b.h>fh.dirty_y+fh.dirty_h||
                shift_bytes+off+b.len>fh.iosurface_id)valid=false;
             else{b.data=p+off;off+=b.len;bands.push_back(b);}
           }
           if(valid&&shift_bytes+off==fh.iosurface_id){
            static void* z=dlopen("libz.so.1",RTLD_NOW|RTLD_LOCAL);
            using UncompressFn=int(*)(unsigned char*,unsigned long*,const unsigned char*,unsigned long);
            static auto uncompress_fn=z?reinterpret_cast<UncompressFn>(dlsym(z,"uncompress")):nullptr;
            // Bands are changed-row runs inside the dirty union
            // (agent 0.3.16+; older agents tile it contiguously,
            // which is the gapless special case). Decode them in
            // parallel into one span buffer, then present each
            // run into the retained frame: gap rows keep the
            // retained (shifted/similar) pixels. Every band is
            // validated before the retained frame is touched; a
            // failed band drops the whole frame.
            std::sort(bands.begin(),bands.end(),
                      [](const Band&a,const Band&b){return a.y<b.y;});
            bool tiling=true;uint32_t expect_y=fh.dirty_y;
            for(auto&b:bands){
              if(b.y<expect_y)tiling=false; // overlap / out of span
              expect_y=b.y+b.h;
            }
            if(expect_y>fh.dirty_y+fh.dirty_h)tiling=false;
            if(!tiling){
              static uint64_t tiling_drops=0;
              if(++tiling_drops%20==1)
                std::fprintf(stderr,"[bridge] tiling drops=%llu wid=%llu bands=%zu dirty_y=%u dirty_h=%u\n",
                  (unsigned long long)tiling_drops,
                  (unsigned long long)fh.window_id,bands.size(),
                  fh.dirty_y,fh.dirty_h);
            }
            if(tiling){
              size_t span_need=static_cast<size_t>(fh.stride)*fh.dirty_h;
              if(span_buf.size()<span_need)span_buf.resize(span_need);
              uint8_t* span=span_buf.data();
              std::vector<char> band_ok(bands.size(),1);
              std::function<void(size_t)> decode=[&](size_t i){
                const Band& b=bands[i];
                size_t band_need=static_cast<size_t>(fh.stride)*b.h;
                uint8_t* raw=span+
                    static_cast<size_t>(b.y-fh.dirty_y)*fh.stride;
                bool ok=true;
                if(b.flags&4){
                  // LZ4 raw block band (guest agent 0.3.16+).
                  ok=lz4_block_decode(b.data,b.len,raw,band_need);
                }else if(b.flags&2){
                  // RLE band (guest agent 0.3.6+): {uint32 count,
                  // uint32 pixel} records; count==0xFFFFFFFF is a
                  // literal {0xFFFFFFFF, uint32 n, n pixels}.
                  size_t total_px=band_need/4, produced=0;
                  const uint8_t* rp=b.data; size_t remain=b.len;
                  uint32_t* dst=reinterpret_cast<uint32_t*>(raw);
                  while(ok&&remain>=8){
                    uint32_t count=0,px=0;
                    std::memcpy(&count,rp,4);std::memcpy(&px,rp+4,4);
                    rp+=8;remain-=8;
                    if(count==0xFFFFFFFFu){
                      if(px==0||produced+px>total_px||remain<static_cast<size_t>(px)*4)ok=false;
                      else{std::memcpy(dst+produced,rp,static_cast<size_t>(px)*4);
                        produced+=px;rp+=static_cast<size_t>(px)*4;
                        remain-=static_cast<size_t>(px)*4;}
                    }else{
                      if(count==0||produced+count>total_px)ok=false;
                      else{std::fill_n(dst+produced,count,px);
                        produced+=count;}
                    }
                  }
                  if(produced!=total_px)ok=false;
                }else if(b.flags&1){
                  if(b.len!=band_need)ok=false;
                  else std::memcpy(raw,b.data,band_need);
                }else{
                  if(!uncompress_fn)ok=false;
                  else{unsigned long raw_len=band_need;
                    if(uncompress_fn(raw,&raw_len,b.data,b.len)!=0||raw_len!=band_need)ok=false;}
                }
                band_ok[i]=ok?1:0;
              };
              if(bands.size()>1&&span_need>=128*1024){
                band_pool().run(bands.size(),decode);
              }else{
                for(size_t i=0;i<bands.size();++i)decode(i);
              }
              bool all_ok=true;
              for(char ok:band_ok)if(!ok)all_ok=false;
              if(!all_ok){
                static uint64_t decode_drops=0;
                if(++decode_drops%20==1)
                  std::fprintf(stderr,"[bridge] band decode drops=%llu wid=%llu bands=%zu fmt=%u\n",
                    (unsigned long long)decode_drops,
                    (unsigned long long)fh.window_id,bands.size(),
                    fh.pixel_format);
              }
              if(all_ok&&shift_dy!=0)
                all_ok=compositor_.shift_retained_frame(
                    fh.window_id,fh.width,fh.height,shift_dy,
                    shift_y,shift_h);
              if(all_ok){
                bool full_frame=fh.dirty_y==0&&fh.dirty_h>=fh.height;
                for(size_t i=0;i<bands.size();++i){
                  const Band& b=bands[i];
                  bool presented=compositor_.present_bgra_frame(
                      fh.window_id,fh.width,fh.height,fh.stride,
                      span+static_cast<size_t>(b.y-fh.dirty_y)*fh.stride,
                      0,b.y,fh.width,b.h,true,
                      i==0,                 // count once per frame
                      i+1<bands.size(),     // defer until last run
                      full_frame);
                  if(!presented){
                    static uint64_t present_drops=0;
                    if(++present_drops%20==1)
                      std::fprintf(stderr,"[bridge] present drops=%llu wid=%llu band=%zu/%zu y=%u h=%u\n",
                        (unsigned long long)present_drops,
                        (unsigned long long)fh.window_id,i,bands.size(),
                        b.y,b.h);
                  }
                }
              }
            }
          }
        }
      }
      else if(fh.pixel_format==3&&need>0&&fh.iosurface_id>0&&fh.iosurface_id<=avail){
         // zlib-compressed BGRA (guest agent smooth-scroll path)
         static void* z=dlopen("libz.so.1",RTLD_NOW|RTLD_LOCAL);
         using UncompressFn=int(*)(unsigned char*,unsigned long*,const unsigned char*,unsigned long);
         static auto uncompress_fn=z?reinterpret_cast<UncompressFn>(dlsym(z,"uncompress")):nullptr;
         if(uncompress_fn){
           std::vector<uint8_t> raw(need);
           unsigned long raw_len=need;
           if(uncompress_fn(raw.data(),&raw_len,payload.data()+sizeof(fh),
                            static_cast<unsigned long>(fh.iosurface_id))==0&&raw_len==need)
             compositor_.present_bgra_frame(fh.window_id,fh.width,fh.height,fh.stride,raw.data(),fh.dirty_x,fh.dirty_y,fh.dirty_w,fh.dirty_h);
         }
       }}
   }else if(type==proto::MsgType::GuestStats){
     std::string msg(payload.begin(),payload.end());
     {auto vp=msg.find("agent_version=");if(vp!=std::string::npos){auto ve=msg.find(' ',vp);std::lock_guard<std::mutex> lk(version_mutex_);agent_version_=msg.substr(vp+14,ve==std::string::npos?std::string::npos:ve-vp-14);}}
     if(msg.find("screen_recording=granted")!=std::string::npos)screen_recording_=1;
     else if(msg.find("screen_recording=denied")!=std::string::npos)screen_recording_=0;
     if(msg.find("accessibility=granted")!=std::string::npos)accessibility_=1;
     else if(msg.find("accessibility=denied")!=std::string::npos)accessibility_=0;
     if(msg.find("post_event=granted")!=std::string::npos)post_event_=1;
     else if(msg.find("post_event=denied")!=std::string::npos)post_event_=0;
     auto counter=[&](const char* key,std::atomic<uint64_t>& dst){
       auto p=msg.find(key);if(p==std::string::npos)return;
       try{dst=std::stoull(msg.substr(p+std::strlen(key)));}catch(...){}
     };
     counter("stream_complete=",guest_stream_complete_);
     counter("win_complete=",guest_win_complete_);
     counter("coalesced=",guest_coalesced_);
     counter("sent=",guest_frames_sent_);
     counter("dirty_rect_seen=",guest_dirty_rect_seen_);
     counter("dirty_rect_full=",guest_dirty_rect_full_);
     counter("dirty_rect_used=",guest_dirty_rect_used_);
     counter("dirty_rect_rows=",guest_dirty_rect_rows_);
     counter("dirty_rect_frame_rows=",guest_dirty_rect_frame_rows_);
   }else if(type==proto::MsgType::ClipboardData){
     if(!payload.empty())clipboard_.set_host_text(std::string(reinterpret_cast<const char*>(payload.data()),payload.size()));
   }else if(type==proto::MsgType::AudioPcmOut){
     if(payload.size()>sizeof(proto::AudioPcmHeader)){proto::AudioPcmHeader ah{};std::memcpy(&ah,payload.data(),sizeof(ah));size_t avail=payload.size()-sizeof(ah);size_t need=static_cast<size_t>(ah.frame_count)*ah.channels*sizeof(float);
       if(need>0&&need<=avail)audio_.write_float_pcm(reinterpret_cast<const float*>(payload.data()+sizeof(ah)),ah.frame_count);}
   }
  }
  connected_=false;session_frames_=0;screen_recording_=-1;accessibility_=-1;post_event_=-1;
  {std::lock_guard<std::mutex> lk(version_mutex_);agent_version_.clear();}
  // Guest gone (stop/restart/crash): do not keep listing its windows.
  compositor_.clear_windows();
  {std::lock_guard<std::mutex> lk(send_mutex_);if(sock_!=~static_cast<uintptr_t>(0)){::close(static_cast<int>(sock_));sock_=~static_cast<uintptr_t>(0);}}
 }
}
} // namespace lsm::runtime
