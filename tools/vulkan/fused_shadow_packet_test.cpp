// Actual public COM packets exercise rewrite, full resolution, and next-flush DS.
#include "game_renderer.h"
#include "renderer.h"
#include <bit>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <sys/mman.h>
#include <unistd.h>
using namespace mgr::vulkan;
std::vector<std::byte> read_file(const std::string &path){std::ifstream f(path,std::ios::binary|std::ios::ate);auto n=f.tellg();if(n<0)throw std::runtime_error("Missing "+path);std::vector<std::byte>b(n);f.seekg(0);f.read(reinterpret_cast<char*>(b.data()),n);return b;}
struct Low {
  std::map<uint32_t, size_t> allocations;
  uint32_t allocate(size_t bytes) {
    size_t n = (bytes + 4095) & ~size_t(4095);
    void *p = MAP_FAILED;
#ifdef __x86_64__
    p = mmap(nullptr, n, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
#else
    for (uintptr_t address = 0x30000000; address < 0x70000000;
         address += 65536) {
      p = mmap(reinterpret_cast<void *>(address), n, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
      if (p != MAP_FAILED)
        break;
    }
#endif
    if (p == MAP_FAILED || uintptr_t(p) > UINT32_MAX)
      throw std::runtime_error("low allocation");
    allocations[uintptr_t(p)] = n;
    return uintptr_t(p);
  }
  void free(uint32_t p) {
    auto i = allocations.find(p);
    if (i != allocations.end()) {
      munmap(reinterpret_cast<void *>(uintptr_t(p)), i->second);
      allocations.erase(i);
    }
  }
  template <class T> uint32_t copy(const T &v) {
    uint32_t p = allocate(sizeof(v));
    std::memcpy(reinterpret_cast<void *>(uintptr_t(p)), &v, sizeof(v));
    return p;
  }
  ~Low() {
    for (auto [p, n] : allocations)
      munmap(reinterpret_cast<void *>(uintptr_t(p)), n);
  }
};
uint32_t get(uint32_t p) { return *reinterpret_cast<uint32_t *>(uintptr_t(p)); }
#include <filesystem>
int main(int argc,char **argv){try{
 if(argc!=4)throw std::runtime_error("smoke-directory fused-directory captured-pairs");
 const std::string smoke=argv[1],root=argv[2];nlohmann::json cases;std::ifstream(argv[3])>>cases;
 auto load=[&](const std::string &name){auto b=read_file(name);std::vector<uint32_t> v(b.size()/4);std::memcpy(v.data(),b.data(),b.size());return v;};
 auto constants=[&](const nlohmann::json &j){ShaderConstants c{};for(auto it=j.begin();it!=j.end();++it)for(unsigned n=0;n<4;++n)if(!it.value()[n].is_null())c.c.at(std::stoul(it.key()))[n]=std::bit_cast<float>(it.value()[n].get<uint32_t>());return c;};
 std::vector<std::vector<std::byte>> reference;
 for(bool fused:{false,true}){
  const std::string request=root+"/packet-request",log=root+(fused?"/packet-on.jsonl":"/packet-off.jsonl");
  std::filesystem::remove(request);std::filesystem::remove(log);
  if(fused){std::ofstream f(request);f<<"shadow-fuse-on\n";}
  setenv("MGR_NATIVE_PROFILE_REQUEST",request.c_str(),1);setenv("MGR_NATIVE_FRAME_LOG",log.c_str(),1);setenv("MGR_NATIVE_PROFILE","1",1);
  Device d;Low low;bool receiver=false;std::vector<std::byte> pixels;
  GameCallbacks cb;cb.allocate_low=[&](size_t n){return low.allocate(n);};cb.free_low=[&](uint32_t p){low.free(p);};
  cb.make_object=[&](uint32_t k,uint32_t id){return low.copy(MgrGraphicsObject{0,1,k,id});};cb.resize=[](uint32_t,uint32_t){};
  cb.shader=[&](std::span<const std::byte> raw,bool alpha){if(alpha)throw std::runtime_error("Unexpected alpha");uint32_t version;std::memcpy(&version,raw.data(),4);bool vertex=version==0xfffe0300;
   GameShader s;s.spirv=load(receiver?(root+(vertex?"/reference.vert.spv":"/reference-production.frag.spv")):(smoke+(vertex?"/smoke.vert.spv":"/smoke.frag.spv")));
   s.debug_label=receiver?"synthetic:04eb778e43e91e254c37fc13fa796056f08cb57be96b2fd5ba7621585fc28bcb":"synthetic:plain";
   if(vertex)s.inputs={{0,0,0},{5,0,1}};else{s.color0_output=true;s.discard=receiver;s.sampler_mask=receiver?((1<<6)|(1<<11)):1;for(auto slot:{0,6,11})s.sampler_dimensions[slot]=1;}
   if(receiver){s.fused_shadow_spirv=load(root+(vertex?"/fused-shadow.vert.spv":"/fused-shadow.frag.spv"));}
   return s;};
  cb.present=[&](const Image &image){auto read=d.create_buffer(1600*720*4,VK_BUFFER_USAGE_TRANSFER_DST_BIT,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);auto cmd=d.begin_commands();VkBufferImageCopy copy{};copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};copy.imageExtent={1600,720,1};d.vk.CmdCopyImageToBuffer(cmd,image.handle,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,read.handle,1,&copy);d.buffer_barrier(cmd,read.handle,VK_PIPELINE_STAGE_2_COPY_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_2_HOST_BIT,VK_ACCESS_2_HOST_READ_BIT);d.submit_and_wait(cmd);pixels.resize(1600*720*4);read.read(0,pixels);};
  NativeGameRenderer game(d,cb);auto call=[&](uint32_t k,uint32_t m,std::initializer_list<uint32_t>a){MgrGraphicsCall p{};p.version=1;p.kind=k;p.method=m;p.argc=a.size();std::copy(a.begin(),a.end(),p.args);auto r=game.dispatch(p);if(r<0)throw std::runtime_error("Packet failed "+std::to_string(k)+":"+std::to_string(m));return r;};
  auto out=low.allocate(8),shell=cb.make_object(MGR_GFX_D3D9,0);std::array<uint32_t,14> pp{1600,720,21,1,0,0,1,0,1,0,0,0,0,0};call(MGR_GFX_D3D9,16,{shell,0,1,0,0x44,low.copy(pp),out});auto dev=get(out);
  auto rs=[&](uint32_t key,uint32_t v){call(MGR_GFX_DEVICE,57,{dev,key,v});};auto present=[&]{call(MGR_GFX_DEVICE,17,{dev,0,0,0,0});};
  auto code=[&](const char*n){auto b=read_file(smoke+n);auto p=low.allocate(b.size());std::memcpy(reinterpret_cast<void*>(uintptr_t(p)),b.data(),b.size());return p;};auto vsraw=code("/smoke.vso"),psraw=code("/smoke.pso");
  receiver=true;call(MGR_GFX_DEVICE,91,{dev,vsraw,out});auto vs=get(out);call(MGR_GFX_DEVICE,106,{dev,psraw,out});auto ps=get(out);
  receiver=false;call(MGR_GFX_DEVICE,91,{dev,vsraw,out});auto plainvs=get(out);call(MGR_GFX_DEVICE,106,{dev,psraw,out});auto plainps=get(out);
  call(MGR_GFX_DEVICE,18,{dev,0,0,0,out});auto back=get(out);
  auto texture=[&](uint32_t w,uint32_t h,uint32_t fmt){call(MGR_GFX_DEVICE,23,{dev,w,h,1,1,fmt,0,out,0});auto t=get(out);call(MGR_GFX_TEXTURE,18,{t,0,out});return std::pair{t,get(out)};};
  auto [map,maptarget]=texture(1024,1024,114);auto [screen,screentarget]=texture(1600,720,114);
  call(MGR_GFX_DEVICE,29,{dev,1024,1024,75,0,0,0,out,0});auto casterds=get(out);call(MGR_GFX_DEVICE,29,{dev,1600,720,75,0,0,0,out,0});auto maskds=get(out);
  std::array<legacy::VertexElement,3> elements{{{0,0,3,0,0,0},{0,16,3,0,5,0},{255,0,17,0,0,0}}};call(MGR_GFX_DEVICE,86,{dev,low.copy(elements),out});call(MGR_GFX_DEVICE,87,{dev,get(out)});
  std::array<float,24> verts{-1,0,0,1,0,0,0,0,1,0,0,1,2,0,0,0,-1,-2,0,1,0,2,0,0};call(MGR_GFX_DEVICE,26,{dev,sizeof(verts),0,0,1,out,0});auto vb=get(out);call(MGR_GFX_VERTEXBUFFER,11,{vb,0,0,out,0});std::memcpy(reinterpret_cast<void*>(uintptr_t(get(out))),verts.data(),sizeof(verts));call(MGR_GFX_VERTEXBUFFER,12,{vb});call(MGR_GFX_DEVICE,100,{dev,0,vb,0,32});
  auto bind=[&](uint32_t color,uint32_t depth,uint32_t w,uint32_t h){call(MGR_GFX_DEVICE,37,{dev,0,color});call(MGR_GFX_DEVICE,39,{dev,depth});std::array<uint32_t,6>vp{0,0,w,h,0,0x3f800000};call(MGR_GFX_DEVICE,47,{dev,low.copy(vp)});};
  auto clear=[&](uint32_t flags,uint32_t color,uint32_t w,uint32_t h){std::array<int32_t,4>rect{0,0,int32_t(w),int32_t(h)};call(MGR_GFX_DEVICE,43,{dev,1,low.copy(rect),flags,color,0x3f800000,0});};
  rs(22,1);rs(7,0);rs(14,0);rs(174,0);rs(185,0);rs(27,0);rs(168,15);
  for(auto slot:{6u,11u}){call(MGR_GFX_DEVICE,69,{dev,slot,1,4});call(MGR_GFX_DEVICE,69,{dev,slot,2,4});call(MGR_GFX_DEVICE,69,{dev,slot,5,1});call(MGR_GFX_DEVICE,69,{dev,slot,6,1});}
  bind(screentarget,0,1600,720);clear(1,0xff800000,1600,720);bind(back,maskds,1600,720);clear(7,0xffffffff,1600,720);
  auto draw=[&](const nlohmann::json &c){auto v=constants(c["vc"]),p=constants(c["pc"]);call(MGR_GFX_DEVICE,94,{dev,0,low.copy(v.c),256});call(MGR_GFX_DEVICE,109,{dev,0,low.copy(p.c),256});call(MGR_GFX_DEVICE,81,{dev,4,0,1});};
  size_t check=0;
  for(unsigned test=0;test<3;++test){const auto &c=cases.at(test);
   call(MGR_GFX_DEVICE,92,{dev,vs});call(MGR_GFX_DEVICE,107,{dev,ps});rs(52,1);rs(53,1);rs(54,1);rs(55,7);rs(56,6);rs(57,1);rs(58,255);rs(59,255);rs(168,15);rs(27,0);
   bind(maptarget,casterds,1024,1024);clear(3,test%2?0xffff0000:0xff000000,1024,1024);
   bind(back,maskds,1600,720);clear(7,0xffffffff,1600,720);call(MGR_GFX_DEVICE,65,{dev,6,screen});call(MGR_GFX_DEVICE,65,{dev,11,map});draw(c["near"]);
   bind(maptarget,casterds,1024,1024);clear(3,test%2?0xff000000:0xffff0000,1024,1024);
   bind(back,maskds,1600,720);rs(27,1);rs(171,4);rs(209,1);rs(168,12);draw(c["far"]);present();
   if(!fused)reference.push_back(pixels);else if(pixels!=reference.at(check))throw std::runtime_error("Fused packet color differs");++check;
   // Observe the omitted DS in the NEXT batch before clearing it. The original
   // stencil-only receivers must materialize before these future draws.
   call(MGR_GFX_DEVICE,92,{dev,plainvs});call(MGR_GFX_DEVICE,107,{dev,plainps});rs(27,0);rs(168,15);rs(56,3);rs(54,1);rs(55,1);
   std::array<float,4>white{1,1,1,1};call(MGR_GFX_DEVICE,109,{dev,0,low.copy(white),1});
   call(MGR_GFX_DEVICE,65,{dev,0,screen});call(MGR_GFX_DEVICE,81,{dev,4,0,1});present();
   if(!fused)reference.push_back(pixels);else if(pixels!=reference.at(check))throw std::runtime_error("Next-flush deferred stencil differs");++check;
  }
  std::cout<<"Packet rewrite fullres fused="<<fused<<" comparisons="<<check<<" PASS\n";
 }
 return 0;
}catch(const std::exception&e){std::cerr<<e.what()<<'\n';return 1;}}
