// Full-resolution, multi-tile oracle: original two stencil receivers vs fused.
// Inputs are private captures; program never launches/signals a game.
#include "renderer.h"
#include "fused_shadow.h"
#include <nlohmann/json.hpp>
#include <bit>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
using namespace mgr::vulkan;
namespace fs=std::filesystem;
std::vector<std::byte> bytes(const fs::path &path) {
  std::ifstream f(path,std::ios::binary|std::ios::ate);auto n=f.tellg();
  if(n<0||n>32*1024*1024)throw std::runtime_error("Missing/oversized input "+path.string());
  std::vector<std::byte>b(n);f.seekg(0);f.read(reinterpret_cast<char*>(b.data()),n);return b;
}
std::vector<uint32_t> shader(const fs::path &path) {
  auto b=bytes(path);if(b.size()<20||b.size()%4)throw std::runtime_error("Invalid SPIRV");
  std::vector<uint32_t>v(b.size()/4);std::memcpy(v.data(),b.data(),b.size());return v;
}
ShaderConstants constants(const nlohmann::json &values) {
  ShaderConstants result{};
  for(auto it=values.begin();it!=values.end();++it)for(size_t lane=0;lane<4;++lane)
    if(!it.value()[lane].is_null())result.c.at(std::stoul(it.key()))[lane]=std::bit_cast<float>(it.value()[lane].get<uint32_t>());
  return result;
}
int main(int argc,char **argv) {try {
  if(argc<2||argc>3)throw std::runtime_error("Private fixture directory [--coexist]");
  bool coexist=argc==3&&std::string_view(argv[2])=="--coexist";
  for(const auto &p:fs::directory_iterator("/proc")) {
    std::ifstream f(p.path()/"comm");std::string name;std::getline(f,name);
    if(name=="METAL GEAR RISI"&&!coexist)throw std::runtime_error("Live game; explicit --coexist required");
  }
  if(coexist)std::cout<<"DIAGNOSTIC coexistence; exclude concurrent FPS\n";
  const fs::path root=argv[1];nlohmann::json cases;std::ifstream(root/"pairs.json")>>cases;
  Device d;Renderer r(d);constexpr uint32_t w=1600,h=720;constexpr size_t size=size_t(w)*h*4;
  auto ref_vs=shader(root/"reference.vert.spv"),ref_ps=shader(root/"reference-coverage.frag.spv");
  auto fused_vs=shader(root/"fused-shadow.vert.spv"),fused_ps=shader(root/"fused-shadow-coverage.frag.spv");
  struct Vertex{float x,y,z,w,u,v,pad0,pad1;};
  std::array<Vertex,3> vertices{{{-1,0,0,1,0,0,0,0},{1,0,0,1,2,0,0,0},{-1,-2,0,1,0,2,0,0}}};
  auto vbo=r.create_buffer(sizeof(vertices),VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,std::as_bytes(std::span(vertices)));
  ImageSpec image;image.width=w;image.height=h;image.format=VK_FORMAT_B8G8R8A8_UNORM;
  image.usage=VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  auto output=r.create_image(image);image.format=VK_FORMAT_R8G8B8A8_UNORM;auto coverage=r.create_image(image);
  image.format=VK_FORMAT_D24_UNORM_S8_UINT;image.aspects=VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT;
  image.usage=VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT;auto ds=r.create_image(image);
  image.format=VK_FORMAT_R32_SFLOAT;image.aspects=VK_IMAGE_ASPECT_COLOR_BIT;
  image.usage=VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;auto screen=r.create_image(image);
  image.width=image.height=1024;auto near_map=r.create_image(image),far_map=r.create_image(image);
  VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};si.magFilter=si.minFilter=VK_FILTER_NEAREST;
  si.mipmapMode=VK_SAMPLER_MIPMAP_MODE_NEAREST;si.addressModeU=si.addressModeV=si.addressModeW=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
  si.borderColor=VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;auto sampler=r.create_sampler(si);
  auto readback=d.create_buffer(size*2,VK_BUFFER_USAGE_TRANSFER_DST_BIT,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  VkQueryPoolCreateInfo ti{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};ti.queryType=VK_QUERY_TYPE_TIMESTAMP;ti.queryCount=2;
  VkQueryPool timer;check(d.vk.CreateQueryPool(d.handle,&ti,nullptr,&timer),"timer");
  size_t total=0,near_pixels=0,far_pixels=0,miss_pixels=0;
  for(const auto &test:cases) {
    auto upload=[&](ResourceId id,const std::string &filename,uint32_t width,uint32_t height) {
      auto data=bytes(root/filename);if(data.size()!=size_t(width)*height*4)throw std::runtime_error("Extent");
      VkBufferImageCopy copy{};copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};copy.imageExtent={width,height,1};
      r.upload_image(id,data,std::span(&copy,1));
    };
    upload(screen,test.at("screen"),w,h);upload(near_map,test.at("near").at("map"),1024,1024);upload(far_map,test.at("far").at("map"),1024,1024);
    auto nv=constants(test["near"]["vc"]),np=constants(test["near"]["pc"]),fv=constants(test["far"]["vc"]),fp=constants(test["far"]["pc"]);
    auto clear=test.at("clear").get<std::array<float,4>>();
    auto packed=prepare_fused_shadow_constants(nv,fv,np,fp,clear);
    // Invented per-cascade incompatible geometry must be rejected, never fused.
    if(!packed)throw std::runtime_error("Fixture vertex/projection contract rejected "+test["name"].get<std::string>());
    auto compose=[](ShaderConstants &v,ShaderConstants &p) {
      auto rows=compose_shadow_projection(p);if(!rows)throw std::runtime_error("Fixture projection");
      for(size_t n=0;n<6;++n)v.c[208+n]=p.c[208+n]=(*rows)[n];
    };
    compose(nv,np);compose(fv,fp);
    for(unsigned policy:{0u,2u}) {
      std::vector<std::byte> reference;
      for(bool fused:{false,true}) {
        auto batch=r.begin_batch(2);d.vk.CmdResetQueryPool(batch->command(),timer,0,2);
        d.vk.CmdWriteTimestamp2(batch->command(),VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,timer,0);
        std::vector<ResourceId> pipelines;
        const unsigned draws=fused?1:2;
        for(unsigned cascade=0;cascade<draws;++cascade) {
          std::vector<Attachment> attachments;std::vector<ResourceId> ids{output,coverage};std::vector<VkClearValue> clears(2);
          std::copy(clear.begin(),clear.end(),clears[0].color.float32);clears[1].color={{0,0,0,0}};
          for(auto id:ids)batch->transition(id,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,VK_ACCESS_2_MEMORY_READ_BIT|VK_ACCESS_2_MEMORY_WRITE_BIT,VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT|VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
          Attachment a;a.width=w;a.height=h;a.format=VK_FORMAT_B8G8R8A8_UNORM;
          a.load=cascade?VK_ATTACHMENT_LOAD_OP_LOAD:VK_ATTACHMENT_LOAD_OP_CLEAR;a.store=VK_ATTACHMENT_STORE_OP_STORE;
          a.initial_layout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;a.final_layout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;a.external_output=true;
          attachments.push_back(a);a.format=VK_FORMAT_R8G8B8A8_UNORM;attachments.push_back(a);
          Pass pass;pass.colors={0,1};pass.depth_behavior.test=pass.depth_behavior.write=false;
          if(!fused) {
            batch->transition(ds,VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,VK_ACCESS_2_MEMORY_READ_BIT|VK_ACCESS_2_MEMORY_WRITE_BIT,VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT|VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
            a.format=VK_FORMAT_D24_UNORM_S8_UINT;a.aspects=VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT;
            a.initial_layout=VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;a.final_layout=a.initial_layout;
            a.stencil_load=cascade?VK_ATTACHMENT_LOAD_OP_LOAD:VK_ATTACHMENT_LOAD_OP_CLEAR;a.stencil_store=VK_ATTACHMENT_STORE_OP_STORE;
            attachments.push_back(a);ids.push_back(ds);clears.emplace_back();clears.back().depthStencil={1,0};
            pass.depth=2;pass.depth_behavior.fragment_discard=true;pass.depth_behavior.stencil_write=true;
          }
          auto graph=compile_render_graph(attachments,{pass});batch->begin_pass(graph.groups[0],ids,clears);
          PipelineSpec spec;spec.vertex=fused?fused_vs:ref_vs;spec.fragment=fused?fused_ps:ref_ps;
          spec.render_pass=batch->render_pass();spec.fragment_specialization={{302,policy}};
          if(!fused)spec.fragment_specialization.push_back({309,cascade+1});
          spec.attributes={{0,0,VK_FORMAT_R32G32B32A32_SFLOAT,0},{1,0,VK_FORMAT_R32G32B32A32_SFLOAT,16}};
          spec.bindings={{0,sizeof(Vertex),VK_VERTEX_INPUT_RATE_VERTEX}};spec.cull=VK_CULL_MODE_NONE;
          spec.depth_test=spec.depth_write=false;spec.stencil_test=!fused;
          spec.stencil_front={VK_STENCIL_OP_KEEP,VK_STENCIL_OP_INCREMENT_AND_WRAP,VK_STENCIL_OP_KEEP,VK_COMPARE_OP_NOT_EQUAL,255,255,1};spec.stencil_back=spec.stencil_front;
          VkPipelineColorBlendAttachmentState color{};color.colorWriteMask=15;
          if(cascade){color.blendEnable=true;color.colorBlendOp=color.alphaBlendOp=VK_BLEND_OP_MIN;color.colorWriteMask=VK_COLOR_COMPONENT_B_BIT|VK_COLOR_COMPONENT_A_BIT;}
          VkPipelineColorBlendAttachmentState cov{};cov.colorWriteMask=15;spec.blend={color,cov};
          auto pipeline=r.create_pipeline(spec);pipelines.push_back(pipeline);
          Draw draw;draw.pipeline=pipeline;draw.count=3;draw.streams={{vbo,0,0}};
          draw.viewport={0,float(h),float(w),-float(h),0,1};draw.scissor={{0,0},{w,h}};
          draw.correction={1.0f/w,-1.0f/h,1,0,-.5f,-.5f,0,0};draw.stencil_reference=1;
          draw.vertex_constants=fused?packed->vertex:cascade?fv:nv;draw.fragment_constants=fused?packed->fragment:cascade?fp:np;
          draw.fragment_textures[6]={screen,sampler};draw.fragment_textures[11]={!fused&&cascade?far_map:near_map,sampler};
          if(fused)draw.fragment_textures[12]={far_map,sampler};
          batch->draw(draw);batch->end_pass();
        }
        d.vk.CmdWriteTimestamp2(batch->command(),VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT,timer,1);
        batch->submit();batch.reset();r.wait_all();uint64_t ticks[2]{};
        check(d.vk.GetQueryPoolResults(d.handle,timer,0,2,sizeof(ticks),ticks,8,VK_QUERY_RESULT_64_BIT|VK_QUERY_RESULT_WAIT_BIT),"time");
        double ms=double(ticks[1]-ticks[0])*d.caps.properties.limits.timestampPeriod/1e6;
        auto command=d.begin_commands();
        for(unsigned n=0;n<2;++n) {VkBufferImageCopy copy{};copy.bufferOffset=size*n;copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};copy.imageExtent={w,h,1};
          d.vk.CmdCopyImageToBuffer(command,r.image(n?coverage:output).handle,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,readback.handle,1,&copy);}
        d.buffer_barrier(command,readback.handle,VK_PIPELINE_STAGE_2_COPY_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_2_HOST_BIT,VK_ACCESS_2_HOST_READ_BIT);d.submit_and_wait(command);
        std::vector<std::byte> pixels(size*2);readback.read(0,pixels);for(auto pipeline:pipelines)r.destroy_pipeline(pipeline);++total;
        if(!fused)reference=pixels;
        else {
          size_t color_changes=0,coverage_changes=0;
          for(size_t n=0;n<size;++n){color_changes+=pixels[n]!=reference[n];coverage_changes+=pixels[size+n]!=reference[size+n];}
          if(color_changes||coverage_changes)throw std::runtime_error(test["name"].get<std::string>()+" policy="+std::to_string(policy)+" mismatch color="+std::to_string(color_changes)+" cascade="+std::to_string(coverage_changes));
          for(size_t n=size;n<size*2;n+=4) {auto c=uint8_t(pixels[n]);if(c==1)++near_pixels;else if(c==2)++far_pixels;else if(!c)++miss_pixels;else throw std::runtime_error("Invalid cascade marker");}
        }
        std::cout<<test["name"]<<" policy="<<policy<<" fused="<<fused<<" ms="<<ms<<" PASS"<<std::endl;
      }
    }
  }
  d.vk.DestroyQueryPool(d.handle,timer,nullptr);
  if(!near_pixels||!far_pixels||!miss_pixels)throw std::runtime_error("Missing near/far/miss domains");
  std::cout<<"PASS renders="<<total<<" exact_RGBA_and_cascade_coverage=1 near="<<near_pixels<<" far="<<far_pixels<<" miss="<<miss_pixels<<std::endl;return 0;
}catch(const std::exception&e){std::cerr<<e.what()<<std::endl;return 1;}}
