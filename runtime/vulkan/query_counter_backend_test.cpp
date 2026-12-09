#include "renderer.h"
#include <cassert>
#include <cstring>
#include <fstream>
#include <iostream>
using namespace mgr::vulkan;
namespace {
std::vector<uint32_t> read(const std::string &path) {
  std::ifstream f(path,std::ios::binary|std::ios::ate);
  const auto n=f.tellg();
  if(n<20||uint64_t(n)%4)throw std::runtime_error("Missing synthetic shader "+path);
  std::vector<uint32_t> words(size_t(n)/4);f.seekg(0);
  f.read(reinterpret_cast<char *>(words.data()),n);
  if(!f)throw std::runtime_error("Synthetic shader read failed");
  return words;
}
template<class F>void rejects(F &&f) {
  bool rejected=false;try {f();}catch(const std::exception &){rejected=true;}
  if(!rejected)throw std::runtime_error("Counter ABI accepted invalid operation");
}
struct Spy {
  Device &d;
  PFN_vkUpdateDescriptorSets update;
  PFN_vkCmdPushConstants push;
  uint32_t storage_writes=0;
  std::vector<uint32_t> slots;
  static inline Spy *active=nullptr;
  static VKAPI_ATTR void VKAPI_CALL updates(VkDevice d,uint32_t count,
      const VkWriteDescriptorSet *writes,uint32_t copies,const VkCopyDescriptorSet *copy) {
    auto &s=*active;
    for(uint32_t i=0;i<count;++i)
      if(writes[i].dstBinding==2&&writes[i].descriptorType==VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
        ++s.storage_writes;
        if(writes[i].descriptorCount!=1||!writes[i].pBufferInfo->buffer||
           writes[i].pBufferInfo->range<4)throw std::runtime_error("Invalid dummy/real storage binding");
      }
    s.update(d,count,writes,copies,copy);
  }
  static VKAPI_ATTR void VKAPI_CALL pushes(VkCommandBuffer cmd,VkPipelineLayout layout,
      VkShaderStageFlags stages,uint32_t offset,uint32_t size,const void *data) {
    auto &s=*active;
    if(offset==32) {
      if(size!=4||stages!=(VK_SHADER_STAGE_VERTEX_BIT|VK_SHADER_STAGE_FRAGMENT_BIT))
        throw std::runtime_error("Counter slot push ABI mismatch");
      uint32_t slot;std::memcpy(&slot,data,4);s.slots.push_back(slot);
    }
    s.push(cmd,layout,stages,offset,size,data);
  }
  explicit Spy(Device &device):d(device),update(d.vk.UpdateDescriptorSets),push(d.vk.CmdPushConstants) {
    active=this;d.vk.UpdateDescriptorSets=updates;d.vk.CmdPushConstants=pushes;
  }
  ~Spy() {d.vk.UpdateDescriptorSets=update;d.vk.CmdPushConstants=push;active=nullptr;}
};
}
int main(int argc,char **argv) {
  try {
    if(argc!=2)throw std::runtime_error("counter test needs synthetic shader directory");
    Device d;
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    d.vk.GetPhysicalDeviceFeatures2(d.physical,&features);
    if(!features.features.fragmentStoresAndAtomics)
      throw std::runtime_error("Host fixture requires fragmentStoresAndAtomics");
    Spy spy(d);Renderer renderer(d);
    const auto vertex=read(std::string(argv[1])+"/counter.vert.spv");
    const auto ordinary=read(std::string(argv[1])+"/ordinary.frag.spv");
    const auto fragment=read(std::string(argv[1])+"/counter.frag.spv");
    ImageSpec image;image.width=32;image.height=16;
    image.format=VK_FORMAT_R8G8B8A8_UNORM;
    image.usage=VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const auto target=renderer.create_image(image);
    Attachment a;a.width=32;a.height=16;a.format=image.format;
    a.load=VK_ATTACHMENT_LOAD_OP_CLEAR;a.store=VK_ATTACHMENT_STORE_OP_STORE;
    a.external_output=true;a.final_layout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    Pass pass;pass.colors={0};auto plan=compile_render_graph({a},{pass});
    const std::array<ResourceId,1> ids{target};const std::array<VkClearValue,1> clear{};
    auto counters=d.create_buffer(8,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    const std::array<uint32_t,2> zero{};counters.write(0,std::as_bytes(std::span(zero)));
    ResourceId original=0,counting=0;
    auto open=[&](Batch &batch) {
      batch.begin_pass(plan.groups[0],ids,clear);
      if(!original) {
        PipelineSpec p;p.render_pass=batch.render_pass();p.vertex=vertex;p.fragment=ordinary;
        VkPipelineColorBlendAttachmentState blend{};blend.colorWriteMask=15;p.blend={blend};
        original=renderer.create_pipeline(p);p.fragment=fragment;
        counting=renderer.create_pipeline(p);
      }
    };
    DrawState draw;draw.count=3;draw.viewport={0,0,32,16,0,1};draw.scissor={{0,0},{32,16}};
    ConstantUsage empty;
    auto emit=[&](Batch &batch,ResourceId pipeline,uint32_t slot) {
      draw.pipeline=pipeline;draw.query_counter_slot=slot;
      batch.draw_packed(draw,{},empty,{},empty,{});
    };
    { // Valid dummy is present, but no extra query-slot push for legacy draws.
      auto batch=renderer.begin_batch(2);open(*batch);
      rejects([&]{emit(*batch,counting,0);});
      rejects([&]{batch->set_query_counter_buffer(counters.handle,8);});
      emit(*batch,original,UINT32_MAX);emit(*batch,original,UINT32_MAX);
      if(!spy.slots.empty())throw std::runtime_error("Legacy draws emitted counter slot pushes");
      batch->end_pass();batch->submit();renderer.wait_all();
    }
    {
      auto batch=renderer.begin_batch(6);
      rejects([&]{batch->set_query_counter_buffer(VK_NULL_HANDLE,8);});
      rejects([&]{batch->set_query_counter_buffer(counters.handle,0);});
      rejects([&]{batch->set_query_counter_buffer(counters.handle,6);});
      rejects([&]{batch->set_query_counter_buffer(counters.handle,VK_WHOLE_SIZE);});
      batch->set_query_counter_buffer(counters.handle,8);
      rejects([&]{batch->set_query_counter_buffer(counters.handle,8);});
      open(*batch);const auto writes=spy.storage_writes;
      rejects([&]{emit(*batch,counting,2);});
      emit(*batch,counting,0);
      batch->end_pass();open(*batch); // Slot push is also cached across passes.
      emit(*batch,counting,0);emit(*batch,counting,1);
      emit(*batch,original,UINT32_MAX);emit(*batch,original,UINT32_MAX);
      emit(*batch,counting,1);
      if(spy.storage_writes!=writes||spy.slots!=std::vector<uint32_t>{0,1,UINT32_MAX,1})
        throw std::runtime_error("Per-draw descriptor rewrite or uncached slot pushes");
      batch->end_pass();
      d.buffer_barrier(batch->command(),counters.handle,VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
          VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,VK_PIPELINE_STAGE_2_HOST_BIT,VK_ACCESS_2_HOST_READ_BIT);
      batch->submit();renderer.wait_all();
      std::array<uint32_t,2> actual{};counters.read(0,std::as_writable_bytes(std::span(actual)));
      if(actual!=std::array<uint32_t,2>{1024,1024})
        throw std::runtime_error("Actual fragment counter slot results differ");
    }
    const auto pushes=spy.slots.size();
    {
      auto batch=renderer.begin_batch(1);open(*batch);
      rejects([&]{emit(*batch,counting,0);}); // Recycled Work must forget real buffer.
      emit(*batch,original,UINT32_MAX);batch->end_pass();batch->submit();renderer.wait_all();
    }
    if(spy.slots.size()!=pushes)throw std::runtime_error("Recycled legacy batch pushed counter slot");
    auto pixels=d.create_buffer(32*16*4,VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    auto cmd=d.begin_commands();VkBufferImageCopy region{};
    region.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};region.imageExtent={32,16,1};
    d.vk.CmdCopyImageToBuffer(cmd,renderer.image(target).handle,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        pixels.handle,1,&region);
    d.buffer_barrier(cmd,pixels.handle,VK_PIPELINE_STAGE_2_COPY_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_HOST_BIT,VK_ACCESS_2_HOST_READ_BIT);d.submit_and_wait(cmd);
    std::array<uint8_t,32*16*4> bytes{};pixels.read(0,std::as_writable_bytes(std::span(bytes)));
    for(size_t i=0;i<bytes.size();++i) {
      const std::array<int,4> expected{64,128,191,255};
      if(std::abs(int(bytes[i])-expected[i%4])>1)throw std::runtime_error("Legacy pixels changed");
    }
    std::cout<<"Counter backend: real fragment atomic slots1024/1024, one fixed descriptor, "
               "cached4slot pushes, valid recycled dummy, bounds/lifetime guards, "
               "unchanged512legacy pixels: PASS\n";
  }catch(const std::exception &e) {std::cerr<<e.what()<<'\n';return 1;}
}
