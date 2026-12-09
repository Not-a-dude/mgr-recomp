// Private real-GPU check of opaque-alpha specializations; diagnostic coexistence.
#include "renderer.h"
#include "upload_alpha.h"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
using namespace mgr::vulkan;
std::vector<uint32_t> shader(const std::filesystem::path &path) {
  std::ifstream f(path,std::ios::binary|std::ios::ate);const auto size=f.tellg();
  if(size<20 || size>4*1024*1024 || size%4)throw std::runtime_error("Invalid shader input");
  std::vector<uint32_t> result(size/4);f.seekg(0);f.read(reinterpret_cast<char *>(result.data()),size);return result;
}
int main(int argc,char **argv) {try {
  if((argc!=3 && argc!=4) || std::string_view(argv[2])!="--coexist")throw std::runtime_error("Private input path and explicit --coexist required");
  const bool filter=argc==4 && std::string_view(argv[3])=="--filter";
  if(argc==4 && !filter)throw std::runtime_error("Unknown fixture mode");
  std::cout<<"DIAGNOSTIC preserve live game; concurrent FPS excluded\n";
  const std::filesystem::path root=argv[1];Device d;Renderer r(d);
  const auto vs=shader(root/"screen.vert.spv"),control=shader(root/(filter?"filter-control.frag.spv":"control.frag.spv")),candidate=shader(root/(filter?"filter-candidate.frag.spv":"candidate.frag.spv"));
  constexpr uint32_t w=1600,h=720;
  struct Vertex {float x,y,z,w,u,v,pad0,pad1;};
  const std::array<Vertex,3> vertices{{{-1,-1,0,1,0,0,0,0},{3,-1,0,1,2,0,0,0},{-1,3,0,1,0,2,0,0}}};
  const auto vbo=r.create_buffer(sizeof(vertices),VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,std::as_bytes(std::span(vertices)));
  ImageSpec output;output.width=w;output.height=h;output.format=VK_FORMAT_R8G8B8A8_UNORM;
  output.usage=VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  const auto target=r.create_image(output);
  std::array<ResourceId,4> images,samplers;std::array<std::vector<std::byte>,4> data;
  std::array<VkBufferImageCopy,4> copies{};
  for(uint32_t slot=0;slot<4;++slot) {
    ImageSpec input;input.width=slot==0?w:slot==1?320:slot==2?256:128;
    input.height=slot==0?h:slot==1?176:slot==2?1:128;
    input.format=slot==3?VK_FORMAT_BC1_RGBA_UNORM_BLOCK:VK_FORMAT_R8G8B8A8_UNORM;
    input.usage=VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    images[slot]=r.create_image(input);
    copies[slot].imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};copies[slot].imageExtent={input.width,input.height,1};
    if(slot<3) {
      data[slot].resize(size_t(input.width)*input.height*4);
      for(size_t pixel=0;pixel<data[slot].size()/4;++pixel) {
        data[slot][pixel*4]=std::byte((pixel*13+slot*31)%256);
        data[slot][pixel*4+1]=std::byte((pixel*7+slot*11)%256);
        data[slot][pixel*4+2]=std::byte((pixel*3+slot*19)%256);
        data[slot][pixel*4+3]=std::byte{255};
        if(filter && slot==0)data[slot][pixel*4+3]=std::byte((pixel*17+7)%256);
      }
    } else {
      data[slot].resize(32*32*8);
      for(size_t at=0;at<data[slot].size();at+=8) {
        data[slot][at]=data[slot][at+1]=std::byte{255};
        for(unsigned k=4;k<8;++k)data[slot][at+k]=std::byte((at*13+k*53)%256);
      }
    }
    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.magFilter=sampler.minFilter=slot==2?VK_FILTER_NEAREST:VK_FILTER_LINEAR;
    sampler.mipmapMode=VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampler.addressModeU=sampler.addressModeV=sampler.addressModeW=slot==3?VK_SAMPLER_ADDRESS_MODE_REPEAT:VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplers[slot]=r.create_sampler(sampler);
  }
  ShaderConstants pc{};
  pc.c[184]={.8f,.7f,.6f,1};pc.c[185]={.1f,.15f,.2f,.1f};pc.c[186]={.25f,.5f,.75f,0};
  pc.c[187]={.2f,.3f,.4f,.7f};pc.c[188]={.9f,.8f,.7f,.8f};pc.c[189]={.03f,.02f,.125f,.25f};pc.c[190]={.1f,.2f,.3f,.25f};
  VkQueryPoolCreateInfo query_info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};query_info.queryType=VK_QUERY_TYPE_OCCLUSION;query_info.queryCount=1;
  VkQueryPool query;check(d.vk.CreateQueryPool(d.handle,&query_info,nullptr,&query),"query");
  const auto byte_count=size_t(w)*h*4;
  auto readback=d.create_buffer(byte_count,VK_BUFFER_USAGE_TRANSFER_DST_BIT,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  unsigned renders=0;
  for(unsigned state=0;state<8;++state) {
    if(filter) {
      pc.c[184]=(state&4)?std::array<float,4>{0,1,0,1}:
          (state&2)?std::array<float,4>{.0392508f,.62588f,0,1}:std::array<float,4>{.8f,.7f,.6f,.9f};
      pc.c[185]={.0015625f,.002840909f,.0015625f,.0015625f};
    }
    pc.c[187][3]=(state&4)?1.0f:.7f;
    pc.c[188]=(state&4)?std::array<float,4>{1,1,1,1}:std::array<float,4>{.9f,.8f,.7f,.8f};
    data[1][3]=(state&1)?std::byte{0}:std::byte{255};
    data[3][0]=data[3][1]=(state&2)?std::byte{0}:std::byte{255};data[3][4]=(state&2)?std::byte{255}:std::byte{0};
    const bool overlay=uploaded_alpha_one(VK_FORMAT_R8G8B8A8_UNORM,data[1],std::span(&copies[1],1));
    const bool noise=uploaded_alpha_one(VK_FORMAT_BC1_RGBA_UNORM_BLOCK,data[3],std::span(&copies[3],1));
    if(overlay==bool(state&1) || noise==bool(state&2))throw std::runtime_error("CPU alpha proof incorrectly accepted/rejected texture");
    for(unsigned slot=0;slot<4;++slot)r.upload_image(images[slot],data[slot],std::span(&copies[slot],1));
    std::vector<std::byte> reference;
    for(int policy=-1;policy<=3;++policy) {
      const unsigned mask=policy<0?0:unsigned(policy)&(unsigned(overlay)|(unsigned(noise)<<1));
      auto batch=r.begin_batch(1);d.vk.CmdResetQueryPool(batch->command(),query,0,1);
      batch->transition(target,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,VK_ACCESS_2_MEMORY_READ_BIT|VK_ACCESS_2_MEMORY_WRITE_BIT,VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
      Attachment color;color.format=output.format;color.width=w;color.height=h;color.load=VK_ATTACHMENT_LOAD_OP_CLEAR;color.store=VK_ATTACHMENT_STORE_OP_STORE;
      color.initial_layout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;color.final_layout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;color.external_output=true;
      Pass pass;pass.colors={0};pass.depth_behavior.test=false;pass.depth_behavior.write=false;pass.depth_behavior.fragment_discard=true;
      const auto graph=compile_render_graph({color},{pass});std::array<ResourceId,1> ids{target};std::array<VkClearValue,1> clears{};
      batch->begin_pass(graph.groups[0],ids,clears);
      PipelineSpec spec;spec.vertex=vs;spec.fragment=policy<0?control:candidate;spec.render_pass=batch->render_pass();spec.cull=VK_CULL_MODE_NONE;spec.depth_test=spec.depth_write=false;
      if(!filter) {
        spec.fragment_specialization={{400,1}};
        if(policy>=0)spec.fragment_specialization.insert(spec.fragment_specialization.end(),{{401,1},{513,mask&1},{515,(mask>>1)&1},{600,unsigned(bool(state&4))},{601,unsigned(bool(state&4))}});
      } else if(policy>=0) {
        spec.fragment_specialization={{602,unsigned((policy&1) && (state&4))},{603,unsigned((policy&2) && (state&6))}};
      }
      spec.attributes={{0,0,VK_FORMAT_R32G32B32A32_SFLOAT,0},{1,0,VK_FORMAT_R32G32B32A32_SFLOAT,16}};spec.bindings={{0,sizeof(Vertex),VK_VERTEX_INPUT_RATE_VERTEX}};
      VkPipelineColorBlendAttachmentState blend{};blend.colorWriteMask=15;spec.blend={blend};const auto pipeline=r.create_pipeline(spec);
      Draw draw;draw.pipeline=pipeline;draw.count=3;draw.streams={{vbo,0,0}};draw.viewport={0,0,float(w),float(h),0,1};draw.scissor={{0,0},{w,h}};draw.fragment_constants=pc;
      for(unsigned slot=0;slot<4;++slot)draw.fragment_textures[slot]={images[slot],samplers[slot]};
      d.vk.CmdBeginQuery(batch->command(),query,0,VK_QUERY_CONTROL_PRECISE_BIT);batch->draw(draw);d.vk.CmdEndQuery(batch->command(),query,0);
      batch->end_pass();batch->submit();batch.reset();r.wait_all();
      uint64_t count=0;check(d.vk.GetQueryPoolResults(d.handle,query,0,1,sizeof(count),&count,sizeof(count),VK_QUERY_RESULT_64_BIT|VK_QUERY_RESULT_WAIT_BIT),"coverage");
      if(count!=uint64_t(w)*h)throw std::runtime_error("Coverage changed");
      auto command=d.begin_commands();VkBufferImageCopy copy{};copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};copy.imageExtent={w,h,1};
      d.vk.CmdCopyImageToBuffer(command,r.image(target).handle,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,readback.handle,1,&copy);
      d.buffer_barrier(command,readback.handle,VK_PIPELINE_STAGE_2_COPY_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_2_HOST_BIT,VK_ACCESS_2_HOST_READ_BIT);d.submit_and_wait(command);
      std::vector<std::byte> pixels(byte_count);readback.read(0,pixels);r.destroy_pipeline(pipeline);++renders;
      size_t changed=0;unsigned maximum=0;
      if(policy<0)reference=pixels;
      else for(size_t i=0;i<byte_count;++i) {
        const unsigned difference=unsigned(std::abs(int(reference[i])-int(pixels[i])));
        if(i%4==3 && difference)throw std::runtime_error("Alpha changed");
        maximum=std::max(maximum,difference);changed+=difference!=0;
      }
      if(maximum>1)throw std::runtime_error("RGB error exceeds one UNORM8 step");
      std::cout<<"state="<<state<<" policy="<<policy<<" mask="<<mask<<" changed_channels="<<changed<<" max_rgb="<<maximum<<" alpha_exact=1 coverage="<<count<<" PASS\n";
    }
  }
  d.vk.DestroyQueryPool(d.handle,query,nullptr);std::cout<<"PASS renders="<<renders<<" alpha/coverage exact\n";return 0;
}catch(const std::exception &error){std::cerr<<error.what()<<'\n';return 1;}}
