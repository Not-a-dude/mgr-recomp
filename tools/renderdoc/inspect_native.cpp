// Headless native RenderDoc 1.46 inspection; no Qt or Python runtime required.
// Build as C++17 (the 1.46 SDK uses its aggregate-initialization rules).
// Run replay only after the single live game has stopped. SDK headers are MIT.
#define RENDERDOC_PLATFORM_LINUX 1
#include "renderdoc_replay.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

REPLAY_PROGRAM_MARKER();
static uint64_t number(ResourceId id) { uint64_t n; static_assert(sizeof(id)==8); std::memcpy(&n,&id,8); return n; }
static ResourceId resource(uint64_t n) { ResourceId id; std::memcpy(&id,&n,8); return id; }
static std::string quoted(const char *s) {
  std::string r="\"";const char hex[]="0123456789abcdef";
  for(const unsigned char *p=(const unsigned char *)s;*p;++p) {
    if(*p=='"'||*p=='\\') {r+='\\';r+=char(*p);}
    else if(*p<32) {r+="\\u00";r+=hex[*p>>4];r+=hex[*p&15];}
    else r+=char(*p);
  }
  return r+'"';
}
int main(int argc,char **argv) {
  if(argc<3 || (argc-3)%3) {std::cerr<<"capture.rdc NEW_OUTPUT_DIR [EVENT RESOURCE LABEL]...\n";return 2;}
  namespace fs=std::filesystem;
  for(const auto &entry:fs::directory_iterator("/proc")) {
    if(entry.path().filename().string().find_first_not_of("0123456789")!=std::string::npos)continue;
    std::ifstream comm(entry.path()/"comm");std::string name;std::getline(comm,name);
    if(name=="METAL GEAR RISI") {std::cerr<<"Live MGR process: refusing concurrent GPU replay\n";return 2;}
  }
  fs::path out=argv[2];
  if(fs::exists(out)) {std::cerr<<"Output directory already exists\n";return 2;}
  fs::create_directory(out);
  RENDERDOC_InitialiseReplay(GlobalEnvironment(),{});
  ICaptureFile *file=RENDERDOC_OpenCaptureFile(); IReplayController *ctrl=nullptr;
  int code=0;
  try {
    auto opened=file->OpenFile(argv[1],"rdc",nullptr);
    if(!opened.OK())throw std::runtime_error("OpenFile result "+std::to_string(uint32_t(opened.code)));
    auto replay=file->OpenCapture(ReplayOptions(),nullptr);
    if(!replay.first.OK())throw std::runtime_error("OpenCapture result "+std::to_string(uint32_t(replay.first.code)));
    ctrl=replay.second;file->Shutdown();file=nullptr;
    std::ofstream meta(out/"inventory.jsonl");
    for(const auto &t:ctrl->GetTextures())
      meta<<"{\"kind\":\"texture\",\"id\":"<<number(t.resourceId)<<",\"width\":"<<t.width<<",\"height\":"<<t.height<<",\"format\":"<<quoted(t.format.Name().c_str())<<",\"samples\":"<<t.msSamp<<"}\n";
    std::vector<uint32_t> candidates;
    std::function<void(const rdcarray<ActionDescription>&)> visit=[&](const auto &actions) {
      for(const auto &a:actions) {
        meta<<"{\"kind\":\"action\",\"event\":"<<a.eventId<<",\"flags\":"<<uint32_t(a.flags)<<",\"count\":"<<a.numIndices<<",\"name\":"<<quoted(a.GetName(ctrl->GetStructuredFile()).c_str())<<",\"outputs\":[";
        for(size_t i=0;i<8;++i)meta<<(i?",":"")<<number(a.outputs[i]);
        meta<<"],\"depth\":"<<number(a.depthOut)<<"}\n";
        if((uint32_t(a.flags)&uint32_t(ActionFlags::Drawcall)) && a.numIndices==4) {
          for(const auto &t:ctrl->GetTextures())if(t.resourceId==a.outputs[0] && t.width==1600 && t.height==720) {candidates.push_back(a.eventId);break;}
        }
        visit(a.children);
      }
    };
    visit(ctrl->GetRootActions());meta.flush();
    if(argc==3) {
      if(candidates.size()>96)throw std::runtime_error("Too many candidate fullscreen draws");
      for(uint32_t event:candidates) {
        ctrl->SetFrameEvent(event,true);const auto *s=ctrl->GetVulkanPipelineState();
        if(!s)throw std::runtime_error("Not Vulkan");
        meta<<"{\"kind\":\"candidate\",\"event\":"<<event<<",\"fragment\":"<<number(s->fragmentShader.resourceId)<<",\"vertex\":"<<number(s->vertexShader.resourceId)<<",\"reads\":[";
        bool comma=false;
        for(const auto &access:ctrl->GetDescriptorAccess()) {
          if(access.stage!=ShaderStage::Fragment)continue;
          rdcarray<DescriptorRange> ranges;ranges.push_back(DescriptorRange(access));
          auto descriptors=ctrl->GetDescriptors(access.descriptorStore,ranges);
          for(const auto &d:descriptors) {meta<<(comma?",":"")<<"{\"index\":"<<access.index<<",\"type\":"<<uint32_t(d.type)<<",\"resource\":"<<number(d.resource)<<"}";comma=true;}
        }
        meta<<"]}\n";meta.flush();
        for(const auto *stage:{&s->vertexShader,&s->fragmentShader})if(stage->reflection) {
          auto path=out/("shader-"+std::to_string(number(stage->resourceId))+".spv");
          const auto &bytes=stage->reflection->rawBytes;
          if(bytes.size()>1024*1024)throw std::runtime_error("Unexpected shader size");
          if(!fs::exists(path))std::ofstream(path,std::ios::binary).write((const char *)bytes.data(),bytes.size());
        }
      }
    } else {
      for(int i=3;i<argc;i+=3) {
        uint32_t event=std::stoul(argv[i]);ResourceId id=resource(std::stoull(argv[i+1]));std::string label=argv[i+2];
        if(label.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_")!=std::string::npos)throw std::runtime_error("Invalid output label");
        bool allowed=false;
        for(const auto &t:ctrl->GetTextures())if(t.resourceId==id)allowed=t.width<=1600 && t.height<=1024 && t.msSamp==1 && t.arraysize==1;
        if(!allowed)throw std::runtime_error("Readback outside bounded 2D images");
        ctrl->SetFrameEvent(event,true);auto bytes=ctrl->GetTextureData(id,Subresource());
        if(bytes.size()>32*1024*1024)throw std::runtime_error("Readback too large");
        std::ofstream(out/(label+".bin"),std::ios::binary).write((const char *)bytes.data(),bytes.size());
        meta<<"{\"kind\":\"readback\",\"event\":"<<event<<",\"resource\":"<<number(id)<<",\"label\":"<<quoted(label.c_str())<<",\"bytes\":"<<bytes.size()<<"}\n";meta.flush();
      }
    }
    auto fatal=ctrl->GetFatalErrorStatus();if(!fatal.OK())throw std::runtime_error("Fatal replay result "+std::to_string(uint32_t(fatal.code)));
    std::cout<<"Inspected "<<argv[1]<<" into "<<out<<"\n";
  } catch(const std::exception &e) {std::cerr<<e.what()<<"\n";code=1;}
  if(ctrl)ctrl->Shutdown();if(file)file->Shutdown();RENDERDOC_ShutdownReplay();return code;
}
