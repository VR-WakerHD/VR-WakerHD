#include "hidden_tv.h"
#include "background_shaders.h"
#include "deferred_dispatch.h"
#include "../../exception_report.h"
#include "gfx/depth_peek.h"
#include "runtime.h"
#include "backend.h"
#include "gx2/gx2.h"
#include "platform/core_groups.h"
#include "platform/host.h"
#include <zlib.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <cstdlib>
#include <thread>
#include <deque>
#include <condition_variable>
#include <stdexcept>
#include <string>
#include <vector>

namespace gfxvk {
// Adapted from the fork's peek_z readback; answers retire with the GPU submission.
void peek_submitted();  // backend.cpp: the submission that carries this copy, for peek_retire
void peek_z(const uint32_t* cells, uint32_t n) {
    ::gfx::depth_peek::AnswerGuard guard;  // answered here unless the copy's completion takes it over
    const uint64_t ticket = ::gfx::depth_peek::next_ticket();  // one per request, in request order
    Surface* depth = nullptr;
    auto range = selected_surfaces().equal_range(selected_main_depth());
    for (auto it = range.first; it != range.second; ++it) {
        auto* s = it->second.get();
        if (s->isDepth && s->width == 1280 && s->height == 720 && s->image &&
            (!depth || s->writeSeq > depth->writeSeq)) depth = s;
    }
    uint32_t points = std::min(n / 3, 64u);
    if (!depth || !points) return;
    // Shader compile Fast: the game reads this depth buffer back, so draws into it keep the exact
    // wait from now on; if one was left out in this frame already, the frame answers no peek and the
    // game keeps its previous answers, from a complete frame
    if (bgshaders::enabled()) bgshaders::tracker().peeked(depth->addr, R.frame);
    if (bgshaders::tracker().left_out_in(depth->addr, R.frame)) { bgshaders::peek_withheld(); return; }
    VkFormat format = depth->fmt.pixel;
    if (format != VK_FORMAT_D32_SFLOAT && format != VK_FORMAT_D32_SFLOAT_S8_UINT &&
        format != VK_FORMAT_D16_UNORM) return;
    Buffer staging = create_readback_buffer(points * 4);
    std::vector<VkBufferImageCopy> regions(points);
    std::vector<uint32_t> destinations(points);
    for (uint32_t i = 0; i < points; i++) {
        auto& r = regions[i];
        r.bufferOffset = i * 4;
        r.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT,0,depth->baseLayer,1};
        r.imageOffset = {::gfx::depth_peek::pixel(cells[i*3],depth->extent.width,640),
            ::gfx::depth_peek::pixel(cells[i*3+1],depth->extent.height,480),0};
        r.imageExtent = {1,1,1};
        destinations[i] = cells[i*3+2];
    }
    transition_image(depth,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT);
    record::vkCmdCopyImageToBuffer(command_buffer(),depth->image,depth->layout,staging.buffer,points,regions.data());
    derive_dependency(staging.use,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT);
    transition_buffer(staging,VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_READ_BIT);
    R.completions.push_back([staging, destinations, points, format, ticket] {
        const auto* raw = static_cast<const uint8_t*>(staging.mapped);
        std::vector<uint32_t> depths(points);
        for (uint32_t i = 0; i < points; i++) {
            if (format == VK_FORMAT_D16_UNORM) {
                uint16_t v; memcpy(&v,raw+i*4,2);
                depths[i] = v == 0xFFFF ? 0xFFFFFF : uint32_t(v) << 8;
            } else {
                float v; memcpy(&v,raw+i*4,4);
                depths[i] = ::gfx::depth_peek::from_float(v);
            }
        }
        ::gfx::depth_peek::publish(ticket,destinations,depths);
        ::gfx::depth_peek::answered();
    });
    guard.handed = true;
    defer_buffer(staging);
    // the game reads the answers at its next step: submit this copy now; the render thread retires
    // it while the game waits for it at its swap (peek_retire, depth_peek.h)
    if (::gfx::depth_peek::mode() == 2) flush();  // test: the former synchronous copy
    else if (::gfx::depth_peek::synchronous()) { flush_async(); peek_submitted(); }
}

uint64_t frame_count();
namespace {
struct Request {uint64_t frame;std::string path;bool background=false;};
std::mutex captureMutex;
std::vector<Request> captures;
void be32(std::vector<uint8_t>& output,uint32_t value){for(int shift=24;shift>=0;shift-=8)output.push_back(uint8_t(value>>shift));}
void chunk(std::vector<uint8_t>& png,const char* type,const std::vector<uint8_t>& data) {
 if(data.size()>std::numeric_limits<uint32_t>::max())exception_report::raise("PNG chunk too large");
 be32(png,uint32_t(data.size()));size_t begin=png.size();png.insert(png.end(),type,type+4);png.insert(png.end(),data.begin(),data.end());
 uLong crc=crc32(0,Z_NULL,0);crc=crc32(crc,png.data()+begin,uInt(data.size()+4));be32(png,uint32_t(crc));
}
void write_png(const std::string& path,uint32_t width,uint32_t height,const std::vector<uint8_t>& rgba) {
 size_t row=size_t(width)*4;std::vector<uint8_t> scanlines((row+1)*height);
 for(uint32_t y=0;y<height;++y){scanlines[y*(row+1)]=0;memcpy(scanlines.data()+y*(row+1)+1,rgba.data()+y*row,row);}
 uLongf compressedSize=compressBound(uLong(scanlines.size()));std::vector<uint8_t> compressed(compressedSize);
 if(compress2(compressed.data(),&compressedSize,scanlines.data(),uLong(scanlines.size()),Z_BEST_SPEED)!=Z_OK)exception_report::raise("PNG zlib compression failed");compressed.resize(compressedSize);
 std::vector<uint8_t> png{137,80,78,71,13,10,26,10},header;be32(header,width);be32(header,height);header.insert(header.end(),{8,6,0,0,0});chunk(png,"IHDR",header);chunk(png,"IDAT",compressed);chunk(png,"IEND",{});
 FILE* file=fopen(path.c_str(),"wb");if(!file)exception_report::raise("cannot open PNG "+path);size_t written=fwrite(png.data(),1,png.size(),file);int result=fclose(file);if(written!=png.size()||result)exception_report::raise("cannot write PNG "+path);
}
float half(uint16_t value) {
 unsigned exponent=(value>>10)&31,mantissa=value&1023;float magnitude;
 if(exponent==0)magnitude=std::ldexp(float(mantissa),-24);
 else if(exponent==31)magnitude=mantissa?std::numeric_limits<float>::quiet_NaN():std::numeric_limits<float>::infinity();
 else magnitude=std::ldexp(1.0f+float(mantissa)/1024,int(exponent)-15);
 return value&0x8000?-magnitude:magnitude;
}
uint8_t quantize(float value) {if(std::isnan(value))return 0;return uint8_t(std::clamp(value,0.0f,1.0f)*255+0.5f);}
// The TV picture as read back from the GPU: its raw texels and what is needed to convert them (convert_raw), so the
// conversion and the PNG can be made away from the render thread (request_tv_dump_background)
struct RawPicture { std::vector<uint8_t> raw; VkFormat format{}; uint32_t width=0,height=0,bytes=0; bool alreadySrgb=false,encodeSrgb=false; };
std::vector<uint8_t> convert_raw(const RawPicture& p);
RawPicture read_raw(Surface& source,bool encodeSrgb) {
 uint32_t bytes=0;bool alreadySrgb=false;
 switch(source.fmt.pixel) {
 case VK_FORMAT_R8G8B8A8_SRGB:case VK_FORMAT_B8G8R8A8_SRGB:alreadySrgb=true;[[fallthrough]];
 case VK_FORMAT_R8G8B8A8_UNORM:case VK_FORMAT_B8G8R8A8_UNORM:case VK_FORMAT_A2B10G10R10_UNORM_PACK32:case VK_FORMAT_B10G11R11_UFLOAT_PACK32:bytes=4;break;
 case VK_FORMAT_R8_UNORM:bytes=1;break;
 case VK_FORMAT_R16G16B16A16_SFLOAT:bytes=8;break;
 case VK_FORMAT_R32G32B32A32_SFLOAT:bytes=16;break;
 default:exception_report::raise("unsupported TV PNG capture VkFormat "+std::to_string(source.fmt.pixel));
 }
 uint32_t width=source.extent.width,height=source.extent.height;
 if(!width||!height||size_t(width)>std::numeric_limits<size_t>::max()/height/bytes)exception_report::raise("invalid capture dimensions");
 size_t count=size_t(width)*height;
 Buffer buffer=create_readback_buffer(count*bytes);
 try {
  transition_image(&source,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT);
  VkBufferImageCopy region{};region.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,source.baseLayer,1};region.imageExtent={width,height,1};auto cmd=command_buffer();record::vkCmdCopyImageToBuffer(cmd,source.image,source.layout,buffer.buffer,1,&region);
  derive_dependency(buffer.use,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT);
  transition_buffer(buffer,VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_READ_BIT);flush();
  RawPicture p;p.format=source.fmt.pixel;p.width=width;p.height=height;p.bytes=bytes;p.alreadySrgb=alreadySrgb;p.encodeSrgb=encodeSrgb;
  const auto* mapped=static_cast<const uint8_t*>(buffer.mapped);p.raw.assign(mapped,mapped+count*bytes);
  defer_buffer(buffer);return p;
 }catch(...){defer_buffer(buffer);throw;}
}
std::vector<uint8_t> convert_raw(const RawPicture& p) {
 const size_t count=size_t(p.width)*p.height;const uint32_t bytes=p.bytes;const bool alreadySrgb=p.alreadySrgb,encodeSrgb=p.encodeSrgb;
 struct { struct { VkFormat pixel; } fmt; } source{{p.format}};
 const uint8_t* raw=p.raw.data();std::vector<uint8_t> rgba(count*4);
 {
  for(size_t i=0;i<count;++i) {
   float color[3]{};const uint8_t* pixel=raw+i*bytes;
   switch(source.fmt.pixel) {
   case VK_FORMAT_R8G8B8A8_UNORM:case VK_FORMAT_R8G8B8A8_SRGB:for(unsigned c=0;c<3;++c)color[c]=pixel[c]/255.0f;break;
   case VK_FORMAT_B8G8R8A8_UNORM:case VK_FORMAT_B8G8R8A8_SRGB:for(unsigned c=0;c<3;++c)color[c]=pixel[2-c]/255.0f;break;
   case VK_FORMAT_R8_UNORM:color[0]=color[1]=color[2]=pixel[0]/255.0f;break;
   case VK_FORMAT_A2B10G10R10_UNORM_PACK32:{uint32_t v;memcpy(&v,pixel,4);for(unsigned c=0;c<3;++c)color[c]=float((v>>(c*10))&1023)/1023;break;}
   case VK_FORMAT_R16G16B16A16_SFLOAT:for(unsigned c=0;c<3;++c){uint16_t v;memcpy(&v,pixel+c*2,2);color[c]=half(v);}break;
   case VK_FORMAT_R32G32B32A32_SFLOAT:memcpy(color,pixel,12);break;
   case VK_FORMAT_B10G11R11_UFLOAT_PACK32:{uint32_t v;memcpy(&v,pixel,4);for(unsigned c=0;c<3;++c){unsigned bits=c==2?5:6,offset=c==2?22:c*11,m=(v>>offset)&((1u<<bits)-1),e=(v>>(offset+bits))&31;color[c]=e==31?(m?std::numeric_limits<float>::quiet_NaN():std::numeric_limits<float>::infinity()):e?std::ldexp(1.0f+float(m)/(1u<<bits),int(e)-15):std::ldexp(float(m)/(1u<<bits),-14);}break;}
   default:break;
   }
   for(unsigned c=0;c<3;++c){float v=color[c];if(encodeSrgb&&!alreadySrgb)v=v<=0.0031308f?v*12.92f:1.055f*std::pow(v,1/2.4f)-0.055f;rgba[i*4+c]=quantize(v);}rgba[i*4+3]=255;
  }
 }
 return rgba;
}
std::vector<uint8_t> read_rgba(Surface& source,bool encodeSrgb) { return convert_raw(read_raw(source,encodeSrgb)); }

// (2026-12-06, the owner's save freezes: every save from the VR menu froze the headset's picture 280-315 ms, the render
// thread's longest batch 273-278 ms in those windows) a save slot's picture made on a thread of its own: the render
// thread only reads the picture back (the GPU copy and a copy of its bytes, a few ms); this worker converts it, makes
// the PNG and writes it, to a temporary file renamed into place (never a half-written picture; two saves to one slot
// in order). It touches nothing of the renderer's: its only lock is its own queue's, taken by the render thread just
// to hand a picture over. Lower priority, on the game's other cores (not the game thread's or the render thread's).
// Drained before the process exits
struct PictureJob { RawPicture picture; std::vector<std::string> paths; };
class PictureWorker {
public:
 void add(PictureJob job) {
  {std::lock_guard lock(m_);start_locked();jobs_.push_back(std::move(job));}
  cv_.notify_one();
 }
 void drain() {
  std::unique_lock lock(m_);
  if(!started_)return;
  stop_=true;cv_.notify_one();lock.unlock();
  if(thread_.joinable())thread_.join();
 }
private:
 void start_locked() {
  if(started_)return;
  started_=true;
  thread_=std::thread([this]{run();});
  std::atexit([]{worker().drain();});
 }
 void run() {
  host::set_thread_name("TV picture");
  host::lower_thread_priority();
  core_groups::place_current_thread(core_groups::Role::Other,"TV picture");
  for(;;) {
   PictureJob job;
   {
    std::unique_lock lock(m_);
    cv_.wait(lock,[this]{return stop_||!jobs_.empty();});
    if(jobs_.empty())return;  // (stopping, nothing left)
    job=std::move(jobs_.front());jobs_.pop_front();
   }
   try {
    const auto rgba=convert_raw(job.picture);
    for(const auto& path:job.paths) {
     try {
      const std::string tmp=path+".tmp";
      write_png(tmp,job.picture.width,job.picture.height,rgba);
      if(std::rename(tmp.c_str(),path.c_str())!=0){std::remove(path.c_str());if(std::rename(tmp.c_str(),path.c_str())!=0)throw std::runtime_error("cannot rename "+tmp);}
      fprintf(stderr,"[gfx] wrote %s (%ux%u, on its own thread)\n",path.c_str(),job.picture.width,job.picture.height);
     }catch(const std::exception& e){fprintf(stderr,"[gfx] PNG capture failed: %s\n",e.what());}
    }
   }catch(const std::exception& e){fprintf(stderr,"[gfx] TV picture conversion failed: %s\n",e.what());}
  }
 }
 static PictureWorker& worker();
 friend PictureWorker& picture_worker();
 std::mutex m_;std::condition_variable cv_;std::deque<PictureJob> jobs_;std::thread thread_;bool started_=false,stop_=false;
};
PictureWorker& PictureWorker::worker() { static PictureWorker* w=new PictureWorker; return *w; }  // (never destroyed: drained at exit)
PictureWorker& picture_worker() { return PictureWorker::worker(); }
}
std::vector<uint8_t> read_surface_rgba(Surface& source,bool encodeSrgb) { return read_rgba(source,encodeSrgb); }
void write_rgba_png(const std::string& path,uint32_t width,uint32_t height,const std::vector<uint8_t>& rgba) {
 write_png(path,width,height,rgba);
}
void request_tv_dump(const std::string& path,int frames_ahead) {
 std::lock_guard lock(captureMutex);captures.push_back({frame_count()+uint64_t(std::max(frames_ahead,0)),path,false});
}
// the next frame's TV picture made on the picture worker (a save slot's picture: nothing reads it at once)
void request_tv_dump_background(const std::string& path) {
 std::lock_guard lock(captureMutex);captures.push_back({frame_count(),path,true});
}
// Called by the GX2 renderer thread, before swapchain presentation.
void service_captures() {
 if(!R.tv.scan||!R.tv.scan->image)return;
 std::vector<std::string> paths,background;
 {std::lock_guard lock(captureMutex);for(auto it=captures.begin();it!=captures.end();)if(it->frame<=frame_count()){(it->background?background:paths).push_back(std::move(it->path));it=captures.erase(it);}else ++it;}
 if(paths.empty()&&background.empty())return;
    hidden_tv_materialize("a TV capture");  // (hidden_tv.h)
 try {
  auto& source=*R.tv.scan;
  RawPicture picture=read_raw(source,R.tv.scanSrgb);
  if(!paths.empty()) {  // (test aids and tools read the file at once: made here, as before)
   const auto rgba=convert_raw(picture);
   for(const auto& path:paths)try {write_png(path,source.extent.width,source.extent.height,rgba);fprintf(stderr,"[gfx] wrote %s (%ux%u)\n",path.c_str(),source.extent.width,source.extent.height);}catch(const std::exception& e){fprintf(stderr,"[gfx] PNG capture failed: %s\n",e.what());}
  }
  if(!background.empty())picture_worker().add(PictureJob{std::move(picture),std::move(background)});
 }catch(const std::exception& e){fprintf(stderr,"[gfx] TV capture failed: %s\n",e.what());}
}
} // namespace gfxvk
