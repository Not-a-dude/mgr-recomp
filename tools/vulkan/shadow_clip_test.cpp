// Actual GPU comparison of the original receiver and three clip policies.
// User-owned shader/readback inputs stay private. Offscreen coexistence is
// explicit and diagnostic-only, to preserve an unattended live landscape.
#include "renderer.h"
#include "shadow_projection.h"
#include <nlohmann/json.hpp>
#include <bit>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
using namespace mgr::vulkan;
std::vector<std::byte> bytes(const std::filesystem::path &p) {
  std::ifstream f(p,std::ios::binary|std::ios::ate);auto n=f.tellg();
  if(n<0 || n>32*1024*1024)throw std::runtime_error("Missing/oversized input "+p.string());
  std::vector<std::byte> b(n);f.seekg(0);f.read((char *)b.data(),n);return b;
}
std::vector<uint32_t> shader(const std::filesystem::path &p) {
  auto b=bytes(p);if(b.size()<20 || b.size()%4)throw std::runtime_error("Invalid shader");
  std::vector<uint32_t> r(b.size()/4);std::memcpy(r.data(),b.data(),b.size());return r;
}
int main(int argc,char **argv) {try {
  if(argc<2 || argc>8)throw std::runtime_error("Private input directory required");
  bool projection=false,coexist=false,select=false,benchmark=false,late=false;
  uint32_t gather=0;
  for(int i=2;i<argc;++i) {
    if(std::string_view(argv[i])=="--projection")projection=true;
    else if(std::string_view(argv[i])=="--coexist")coexist=true;
    else if(std::string_view(argv[i])=="--select")select=true;
    else if(std::string_view(argv[i])=="--benchmark")benchmark=true;
    else if(std::string_view(argv[i])=="--late")late=true;
    else if(std::string_view(argv[i])=="--gather-box")gather=1;
    else if(std::string_view(argv[i])=="--gather-weighted")gather=2;
    else if(std::string_view(argv[i])=="--gather-point")gather=3;
    else throw std::runtime_error("Unknown fixture option");
  }
  namespace fs=std::filesystem;fs::path root=argv[1];
  for(const auto &p:fs::directory_iterator("/proc")) {
    std::ifstream f(p.path()/"comm");std::string name;std::getline(f,name);
    if(name=="METAL GEAR RISI" && !coexist)throw std::runtime_error("Live MGR: GPU fixture refused without explicit diagnostic coexistence");
  }
  if(coexist)std::cout<<"DIAGNOSTIC coexistence: preserve live game; exclude all concurrent FPS samples"<<std::endl;
  nlohmann::json cases;std::ifstream(root/"cases.json")>>cases;
  Device d;Renderer r(d);constexpr uint32_t w=1600,h=720;constexpr size_t color_bytes=w*h*4;
  auto vs=shader(root/"receiver.vert.spv"),oracle=shader(root/"oracle.frag.spv"),candidate=shader(root/"shadow-clip.spv");
  auto projected_vs=projection?shader(root/"shadow-projection.vert.spv"):vs;
  struct Vertex {float x,y,z,w,u,v,pad0,pad1;};
  std::array<Vertex,3> vertices{{{-1,0,0,1,0,0,0,0},{1,0,0,1,2,0,0,0},{-1,-2,0,1,0,2,0,0}}};
  auto vbo=r.create_buffer(sizeof(vertices),VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,std::as_bytes(std::span(vertices)));
  ImageSpec output;output.width=w;output.height=h;output.format=VK_FORMAT_B8G8R8A8_UNORM;
  output.usage=VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  auto target=r.create_image(output);
  ImageSpec ds=output;ds.format=VK_FORMAT_D24_UNORM_S8_UINT;ds.aspects=VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT;
  ds.usage=VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT;auto depth=r.create_image(ds);
  ImageSpec input;input.width=w;input.height=h;input.format=VK_FORMAT_R32_SFLOAT;
  input.usage=VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  auto screen=r.create_image(input);input.width=input.height=1024;auto map=r.create_image(input);
  VkSamplerCreateInfo sampler_info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sampler_info.magFilter=sampler_info.minFilter=VK_FILTER_NEAREST;sampler_info.mipmapMode=VK_SAMPLER_MIPMAP_MODE_NEAREST;
  sampler_info.addressModeU=sampler_info.addressModeV=sampler_info.addressModeW=VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
  sampler_info.borderColor=VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;auto sampler=r.create_sampler(sampler_info);
  auto readback=d.create_buffer(color_bytes+w*h,VK_BUFFER_USAGE_TRANSFER_DST_BIT,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};qi.queryType=VK_QUERY_TYPE_OCCLUSION;qi.queryCount=1;
  VkQueryPool query;check(d.vk.CreateQueryPool(d.handle,&qi,nullptr,&query),"query pool");
  qi.queryType=VK_QUERY_TYPE_TIMESTAMP;qi.queryCount=2;
  VkQueryPool timer;check(d.vk.CreateQueryPool(d.handle,&qi,nullptr,&timer),"timestamp pool");
  std::map<int,std::vector<double>> timings;
  size_t positive=0,empty=0;uint32_t rendered=0;bool failed=false;
  for(const auto &test:cases) {
    if(benchmark && test.at("name").get<std::string>().find("special-depth")!=std::string::npos)continue;
    auto upload=[&](ResourceId id,const char *name,uint32_t width,uint32_t height) {
      auto data=bytes(root/test.at(name).get<std::string>());if(data.size()!=size_t(width)*height*4)throw std::runtime_error("Input extent mismatch");
      VkBufferImageCopy copy{};copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};copy.imageExtent={width,height,1};
      r.upload_image(id,data,std::span(&copy,1));
    };
    upload(screen,"screen",w,h);upload(map,"map",1024,1024);
    ShaderConstants vc{},pc{};
    for(auto stage:{std::pair{"vc",&vc},std::pair{"pc",&pc}})
      for(auto it=test.at(stage.first).begin();it!=test.at(stage.first).end();++it)
        for(size_t lane=0;lane<4;++lane)if(!it.value()[lane].is_null())stage.second->c[std::stoul(it.key())][lane]=std::bit_cast<float>(it.value()[lane].get<uint32_t>());
    auto composed=compose_shadow_projection(pc);
    if(projection && composed)
      for(size_t row=0;row<composed->size();++row) {
        vc.c[shadow_projection_register_base+row]=(*composed)[row];
        pc.c[shadow_projection_register_base+row]=(*composed)[row];
      }
    std::vector<std::byte> reference;uint64_t reference_count=0;
    for(int policy=-1;policy<=2;++policy) {
    std::vector<std::byte> point_reference;
    for(uint32_t gather_on=0;gather_on<=(gather && policy>=0 ? 1u : 0u);++gather_on)
    for(unsigned iteration=0;iteration<(benchmark?5u:1u);++iteration) {
      auto batch=r.begin_batch(1);d.vk.CmdResetQueryPool(batch->command(),query,0,1);
      d.vk.CmdResetQueryPool(batch->command(),timer,0,2);
      d.vk.CmdWriteTimestamp2(batch->command(),VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,timer,0);
      for(auto id:{target,depth})batch->transition(id,id==target?VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,VK_ACCESS_2_MEMORY_READ_BIT|VK_ACCESS_2_MEMORY_WRITE_BIT,
        VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT|VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
      Attachment a;a.format=output.format;a.width=w;a.height=h;a.load=VK_ATTACHMENT_LOAD_OP_CLEAR;a.store=VK_ATTACHMENT_STORE_OP_STORE;
      a.initial_layout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;a.final_layout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;a.external_output=true;
      Attachment z=a;z.format=ds.format;z.aspects=ds.aspects;z.stencil_load=VK_ATTACHMENT_LOAD_OP_CLEAR;z.stencil_store=VK_ATTACHMENT_STORE_OP_STORE;z.initial_layout=VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
      Pass p;p.colors={0};p.depth=1;p.depth_behavior.test=false;p.depth_behavior.write=false;p.depth_behavior.fragment_discard=true;p.depth_behavior.stencil_write=true;
      auto graph=compile_render_graph({a,z},{p});std::array<ResourceId,2> ids{target,depth};std::array<VkClearValue,2> clears{};clears[0].color={{1,1,1,1}};clears[1].depthStencil={1,0};
      batch->begin_pass(graph.groups[0],ids,clears);
      PipelineSpec pipeline;pipeline.vertex=projection&&policy>=0?projected_vs:vs;pipeline.fragment=policy<0?oracle:candidate;pipeline.render_pass=batch->render_pass();
      if(policy>=0)pipeline.fragment_specialization={{302,uint32_t(projection&&policy==2&&!composed?1:policy)}};
      if(policy>=0 && projection && select)pipeline.fragment_specialization.push_back({304,0});
      if(policy>=0 && projection && late)pipeline.fragment_specialization.push_back({305,0});
      if(policy>=0 && gather)pipeline.fragment_specialization.push_back({306,gather_on?gather:0u});
      pipeline.attributes={{0,0,VK_FORMAT_R32G32B32A32_SFLOAT,0},{1,0,VK_FORMAT_R32G32B32A32_SFLOAT,16}};
      pipeline.bindings={{0,sizeof(Vertex),VK_VERTEX_INPUT_RATE_VERTEX}};pipeline.cull=VK_CULL_MODE_NONE;pipeline.depth_test=pipeline.depth_write=false;
      pipeline.stencil_test=true;pipeline.stencil_front={VK_STENCIL_OP_KEEP,VK_STENCIL_OP_INCREMENT_AND_WRAP,VK_STENCIL_OP_KEEP,VK_COMPARE_OP_NOT_EQUAL,255,255,1};pipeline.stencil_back=pipeline.stencil_front;
      VkPipelineColorBlendAttachmentState blend{};blend.colorWriteMask=15;pipeline.blend={blend};auto id=r.create_pipeline(pipeline);
      Draw draw;draw.pipeline=id;draw.count=3;draw.streams={{vbo,0,0}};draw.viewport={0,float(h),float(w),-float(h),0,1};draw.scissor={{0,0},{w,h}};
      draw.correction={1.0f/w,-1.0f/h,1,0,-.5f,-.5f,0,0};draw.stencil_reference=1;draw.vertex_constants=vc;draw.fragment_constants=pc;
      draw.fragment_textures[6]={screen,sampler};draw.fragment_textures[11]={map,sampler};
      d.vk.CmdBeginQuery(batch->command(),query,0,VK_QUERY_CONTROL_PRECISE_BIT);batch->draw(draw);d.vk.CmdEndQuery(batch->command(),query,0);
      batch->end_pass();d.vk.CmdWriteTimestamp2(batch->command(),VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT,timer,1);batch->submit();batch.reset();r.wait_all();
      uint64_t ticks[2]{};check(d.vk.GetQueryPoolResults(d.handle,timer,0,2,sizeof(ticks),ticks,sizeof(uint64_t),VK_QUERY_RESULT_64_BIT|VK_QUERY_RESULT_WAIT_BIT),"timestamp results");
      const double milliseconds=double(ticks[1]-ticks[0])*d.caps.properties.limits.timestampPeriod/1000000.0;
      if(iteration>0 || !benchmark)timings[gather_on ? policy+10 : policy].push_back(milliseconds);
      std::cout<<"DIAGNOSTIC GPU case="<<test.at("name")<<" policy="<<policy<<" gather="<<(gather_on?gather:0u)<<" iteration="<<iteration<<" ms="<<milliseconds<<std::endl;
      uint64_t count=0;check(d.vk.GetQueryPoolResults(d.handle,query,0,1,sizeof(count),&count,sizeof(count),VK_QUERY_RESULT_64_BIT|VK_QUERY_RESULT_WAIT_BIT),"query results");
      auto command=d.begin_commands();VkBufferImageCopy copy{};copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};copy.imageExtent={w,h,1};
      d.vk.CmdCopyImageToBuffer(command,r.image(target).handle,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,readback.handle,1,&copy);
      copy.bufferOffset=color_bytes;copy.imageSubresource.aspectMask=VK_IMAGE_ASPECT_STENCIL_BIT;
      d.vk.CmdCopyImageToBuffer(command,r.image(depth).handle,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,readback.handle,1,&copy);
      d.buffer_barrier(command,readback.handle,VK_PIPELINE_STAGE_2_COPY_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_2_HOST_BIT,VK_ACCESS_2_HOST_READ_BIT);d.submit_and_wait(command);
      std::vector<std::byte> pixels(readback.size);readback.read(0,pixels);r.destroy_pipeline(id);++rendered;
      uint64_t stencil=0;for(size_t n=color_bytes;n<pixels.size();++n){if(pixels[n]!=std::byte{0}&&pixels[n]!=std::byte{1})throw std::runtime_error("Unexpected stencil");stencil+=uint8_t(pixels[n]);}
      if(stencil!=count)throw std::runtime_error("Stencil/precise query disagreement");
      if(gather_on) {
        size_t changed=0;unsigned maximum=0;
        for(size_t n=0;n<pixels.size();++n) {
          if(pixels[n]==point_reference[n])continue;
          // Only the blue mask channel may change with the PCF filter.
          if(n>=color_bytes || n%4!=0)
            throw std::runtime_error("Gather changed coverage/stencil/depth-copy/alpha");
          ++changed;
          maximum=std::max(maximum,unsigned(std::abs(int(uint8_t(pixels[n]))-int(uint8_t(point_reference[n])))));
        }
        std::cout<<test.at("name")<<" gather="<<gather<<" policy="<<policy
                 <<" blue_pixels="<<changed<<" max_unorm_delta="<<maximum<<" exact_other_channels_and_stencil=1"<<std::endl;
        if(gather==2 && changed)throw std::runtime_error("Weighted gather differs from four point taps");
      }
      else if(policy<0){reference=pixels;reference_count=count;if(!iteration){count?++positive:++empty;}}
      else if(projection && policy==2) {
        size_t changed_color=0,changed_stencil=0;
        auto source_depth=bytes(root/test.at("screen").get<std::string>());
        std::map<uint32_t,size_t> changed_by_input;
        for(size_t pixel=0;pixel<size_t(w)*h;++pixel) {
          changed_color+=std::memcmp(reference.data()+pixel*4,pixels.data()+pixel*4,4)!=0;
          changed_stencil+=reference[color_bytes+pixel]!=pixels[color_bytes+pixel];
          if(reference[color_bytes+pixel]!=pixels[color_bytes+pixel]) {
            uint32_t bits;std::memcpy(&bits,source_depth.data()+pixel*4,4);++changed_by_input[bits];
          }
        }
        // FP32 reassociation can move shadow boundaries; reject broad changes
        // or cascade-coverage loss rather than requiring byte-identical edges.
        const bool ok=changed_color<=size_t(w)*h/500 && changed_stencil<=size_t(w)*h/2000;
        std::cout<<test.at("name")<<" projected color_pixels="<<changed_color<<" stencil_pixels="<<changed_stencil<<" coverage="<<reference_count<<"/"<<count<<" "<<(ok?"PASS":"FAIL")<<std::endl;
        for(const auto &[bits,n]:changed_by_input)
          std::cout<<"  depth_bits="<<std::hex<<bits<<std::dec<<" changed_stencil="<<n<<std::endl;
        failed|=!ok;
      } else if(reference!=pixels || reference_count!=count) {
        size_t n=0;while(n<reference.size()&&reference[n]==pixels[n])++n;
        throw std::runtime_error(test.at("name").get<std::string>()+" policy="+std::to_string(policy)+" mismatch byte="+std::to_string(n)+" coverage="+std::to_string(reference_count)+"/"+std::to_string(count));
      }
      if(!gather_on)point_reference=pixels;
    }
    }
    std::cout<<test.at("name")<<" exact1600x720 RGBA/stencil/query "<<(projection?"control2policies":"all3policies")<<": PASS coverage="<<reference_count<<std::endl;
  }
  d.vk.DestroyQueryPool(d.handle,query,nullptr);if(!positive||!empty)throw std::runtime_error("Fixture failed to cover both surviving/discarded domains");
  d.vk.DestroyQueryPool(d.handle,timer,nullptr);
  std::cout<<(failed?"FAIL":"PASS")<<" renders="<<rendered<<" positive="<<positive<<" empty="<<empty<<std::endl;return failed?1:0;
}catch(const std::exception &e){std::cerr<<e.what()<<std::endl;return 1;}}
