#include "render_graph.h"
#include <cassert>
#include <iostream>
#include <stdexcept>

using namespace mgr::vulkan;
namespace {
Attachment color(const char *name) {
  Attachment a;a.name=name;a.format=VK_FORMAT_R8G8B8A8_UNORM;a.width=1280;a.height=720;
  a.load=VK_ATTACHMENT_LOAD_OP_CLEAR;return a;
}
Attachment depth() {
  auto a=color("depth");a.format=VK_FORMAT_D24_UNORM_S8_UINT;
  a.aspects=VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT;
  a.stencil_load=VK_ATTACHMENT_LOAD_OP_CLEAR;return a;
}
template<class Fn> void rejects(Fn fn) {
  bool failed=false;try{fn();}catch(const std::invalid_argument&){failed=true;}assert(failed);
}
VKAPI_ATTR VkResult VKAPI_CALL fake_create(VkDevice,const VkRenderPassCreateInfo2 *info,
                                         const VkAllocationCallbacks*,VkRenderPass *out) {
  assert(info->sType==VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2);
  assert(info->subpassCount==3 && info->attachmentCount==3);
  assert(info->pSubpasses[1].preserveAttachmentCount==1);
  assert(info->pSubpasses[2].inputAttachmentCount==1);
  assert(info->pSubpasses[2].pInputAttachments[0].attachment==0);
  assert(info->pSubpasses[0].pColorAttachments[0].attachment==0);
  bool input_dependency=false;
  for(uint32_t i=0;i<info->dependencyCount;++i) {
    const auto &d=info->pDependencies[i];
    if(d.srcSubpass==0&&d.dstSubpass==2) {
      input_dependency=true;
      assert(d.dependencyFlags&VK_DEPENDENCY_BY_REGION_BIT);
      assert(d.dstAccessMask&VK_ACCESS_INPUT_ATTACHMENT_READ_BIT);
    }
  }
  assert(input_dependency);
  *out=reinterpret_cast<VkRenderPass>(uintptr_t{42});return VK_SUCCESS;
}
}
int main() {
  std::vector<Attachment> a{color("g-buffer"),color("unrelated"),color("output")};
  Pass first;first.name="producer";first.colors={0};
  Pass middle;middle.name="intervening";middle.colors={1};
  Pass last;last.name="local pixel consumer";last.colors={2};last.reads={{0,ReadKind::InputAttachment}};
  auto plan=compile_render_graph(a,{first,middle,last});
  assert(plan.groups.size()==1);
  assert(plan.groups[0].subpasses[1].preserve==std::vector<uint32_t>{0});
  assert(plan.groups[0].transient_attachments.size()==3);
  VkRenderPass handle{};
  assert(create_render_pass(VK_NULL_HANDLE,fake_create,plan.groups[0],&handle)==VK_SUCCESS);
  assert(handle==reinterpret_cast<VkRenderPass>(uintptr_t{42}));

  // A neighborhood sampled texture is not converted into an input attachment.
  last.reads[0].kind=ReadKind::SampledTexture;
  plan=compile_render_graph(a,{first,last});
  assert(plan.groups.size()==2);
  assert(plan.groups[1].subpasses[0].inputs.empty());
  assert(plan.groups[0].attachments[0].storeOp==VK_ATTACHMENT_STORE_OP_STORE);
  assert(plan.groups[0].transient_attachments.empty());
  assert(plan.barriers.size()==1);
  assert(plan.barriers[0].new_layout==VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  assert(plan.barriers[0].src_access&VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);

  // Sampling and overwriting a texture in one subpass must be rejected.
  Pass feedback=first;feedback.reads={{0,ReadKind::SampledTexture}};
  rejects([&]{compile_render_graph(a,{feedback});});
  Pass uninitialized=last;
  rejects([&]{compile_render_graph(a,{uninitialized});});

  // Writing a previously sampled image starts a new group and transitions to
  // an initial layout which agrees with the explicit inter-group barrier.
  a[0].external_input=true;a[0].initial_layout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  plan=compile_render_graph(a,{last,first});
  assert(plan.groups.size()==2);
  assert(plan.groups[1].attachments[0].initialLayout==VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
  assert(plan.barriers.back().old_layout==VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  assert(plan.barriers.back().new_layout==VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

  a[0].final_layout=VK_IMAGE_LAYOUT_GENERAL;
  plan=compile_render_graph(a,{first,last});
  assert(plan.barriers.back().before_pass==2);
  assert(plan.barriers.back().old_layout==VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  assert(plan.barriers.back().new_layout==VK_IMAGE_LAYOUT_GENERAL);

  // Aliases cannot retain content through a different bound image.
  a={color("alias A"),color("alias B")};a[0].alias_group=a[1].alias_group=7;
  Pass b=first;b.colors={1};
  plan=compile_render_graph(a,{first,b});
  assert(plan.groups.size()==2);
  assert(plan.barriers.back().alias_memory_barrier);
  assert(plan.groups[1].attachments[0].initialLayout==VK_IMAGE_LAYOUT_UNDEFINED);
  rejects([&]{compile_render_graph(a,{first,b,first});});
  Pass overlap=first;overlap.colors={0,1};
  rejects([&]{compile_render_graph(a,{overlap});});

  // Full loadOp clear + monotonic depth is an LRZ opportunity, not a command.
  a={color("output"),depth()};
  Pass z=first;z.depth=1;
  plan=compile_render_graph(a,{z,z});
  assert(plan.groups[0].subpasses[0].lrz.candidate);
  assert(plan.groups[0].subpasses[1].lrz.candidate);
  Pass reversed=z;reversed.depth_behavior.compare=VK_COMPARE_OP_GREATER;
  plan=compile_render_graph(a,{z,reversed,z});
  assert(!plan.groups[0].subpasses[1].lrz.candidate);
  assert(!plan.groups[0].subpasses[2].lrz.candidate);
  Pass discard=z;discard.depth_behavior.fragment_discard=true;
  plan=compile_render_graph(a,{discard});
  assert(!plan.groups[0].subpasses[0].lrz.candidate);
  Pass depthout=z;depthout.depth_behavior.fragment_depth_output=true;
  plan=compile_render_graph(a,{depthout});
  assert(!plan.groups[0].subpasses[0].lrz.candidate);

  // Tile footprint is explicit, counts samples and MRT, never total framebuffer.
  PlannerOptions opts;opts.gmem_budget_hint_bytes=512*1024;
  a={color("msaa"),color("resolve")};a[0].samples=VK_SAMPLE_COUNT_4_BIT;
  Pass ms;ms.colors={0};ms.resolves={1};
  plan=compile_render_graph(a,{ms},opts);
  assert(plan.groups[0].estimated_tile_bytes==32*32*4*5);
  assert(!plan.groups[0].exceeds_gmem_hint);
  opts.gmem_budget_hint_bytes=4096;
  plan=compile_render_graph(a,{ms},opts);
  assert(plan.groups[0].exceeds_gmem_hint && !plan.diagnostics.empty());
  a[1].samples=VK_SAMPLE_COUNT_4_BIT;
  rejects([&]{compile_render_graph(a,{ms});});
  a[1]=color("resolve");a[1].width=640;
  rejects([&]{compile_render_graph(a,{ms});});
  a[0]=color("bad load");a[0].load=VK_ATTACHMENT_LOAD_OP_LOAD;
  rejects([&]{compile_render_graph(a,{first});});

  // External outputs are always stored and cannot use lazily allocated memory.
  a={color("present")};a[0].external_output=true;a[0].final_layout=VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
  plan=compile_render_graph(a,{first});
  assert(plan.groups[0].transient_attachments.empty());
  assert(plan.groups[0].attachments[0].storeOp==VK_ATTACHMENT_STORE_OP_STORE);
  assert(plan.groups[0].attachments[0].finalLayout==VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
  assert(create_render_pass(VK_NULL_HANDLE,nullptr,plan.groups[0],&handle)==VK_ERROR_INITIALIZATION_FAILED);

  // The game records precise image barriers before opening its pass. A color
  // output's automatic shader-read transition needs only the actual writer and
  // graphics reader scopes; unchanged depth has no duplicate boundary flush.
  PlannerOptions explicit_barriers;explicit_barriers.explicit_attachment_barriers=true;
  a={color("game-color"),depth()};
  a[0].load=VK_ATTACHMENT_LOAD_OP_LOAD;
  a[0].initial_layout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  a[0].final_layout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  a[0].external_input=a[0].external_output=true;
  a[1].load=a[1].stencil_load=VK_ATTACHMENT_LOAD_OP_LOAD;
  a[1].initial_layout=a[1].final_layout=VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
  a[1].external_input=a[1].external_output=true;
  z=first;z.depth=1;
  plan=compile_render_graph(a,{z},explicit_barriers);
  assert(plan.groups[0].dependencies.size()==1);
  const auto color_to_sample=plan.groups[0].dependencies.front();
  assert(color_to_sample.srcSubpass==0&&color_to_sample.dstSubpass==VK_SUBPASS_EXTERNAL);
  assert(color_to_sample.srcStageMask==VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
  assert(color_to_sample.srcAccessMask&VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
  assert(color_to_sample.dstStageMask==(VK_PIPELINE_STAGE_VERTEX_SHADER_BIT|VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT));
  assert(color_to_sample.dstAccessMask==VK_ACCESS_SHADER_READ_BIT);
  assert(!(color_to_sample.srcStageMask&VK_PIPELINE_STAGE_ALL_COMMANDS_BIT));
  assert(!(color_to_sample.dstStageMask&VK_PIPELINE_STAGE_ALL_COMMANDS_BIT));

  // Arbitrary external users do not silently inherit that caller contract.
  auto generic=compile_render_graph(a,{z});
  assert(generic.groups[0].dependencies.size()==4);
  assert(generic.groups[0].dependencies.front().srcStageMask==VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);

  // Discarded first use still gets an exact initial-transition dependency.
  a={color("new-output")};
  a[0].final_layout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  plan=compile_render_graph(a,{first},explicit_barriers);
  assert(plan.groups[0].dependencies.size()==2);
  const auto discard_to_color=plan.groups[0].dependencies.front();
  assert(discard_to_color.srcSubpass==VK_SUBPASS_EXTERNAL);
  assert(discard_to_color.srcStageMask==VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT);
  assert(discard_to_color.srcAccessMask==0);
  assert(discard_to_color.dstStageMask==VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
  a[0].initial_layout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  rejects([&]{compile_render_graph(a,{first},explicit_barriers);});

  // Input-attachment fusion keeps its true subpass dependencies and preserve
  // ranges. It must not reintroduce a blanket boundary at every subpass.
  a={color("snapshot-source"),color("intervening"),color("snapshot-copy")};
  for(auto &attachment:a) {
    attachment.initial_layout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.final_layout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  }
  last.reads={{0,ReadKind::InputAttachment}};
  plan=compile_render_graph(a,{first,middle,last},explicit_barriers);
  assert(plan.groups.size()==1);
  assert(plan.groups[0].subpasses[1].preserve==std::vector<uint32_t>{0});
  bool color_to_input=false;
  for(const auto &dep:plan.groups[0].dependencies) {
    assert(!(dep.srcStageMask&VK_PIPELINE_STAGE_ALL_COMMANDS_BIT));
    assert(!(dep.dstStageMask&VK_PIPELINE_STAGE_ALL_COMMANDS_BIT));
    assert(!(dep.srcAccessMask&(VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT)));
    assert(!(dep.dstAccessMask&(VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT)));
    assert(dep.srcSubpass!=VK_SUBPASS_EXTERNAL);
    if(dep.srcSubpass==0&&dep.dstSubpass==2) {
      color_to_input=true;
      assert(dep.dstAccessMask==VK_ACCESS_INPUT_ATTACHMENT_READ_BIT);
      assert(dep.dependencyFlags&VK_DEPENDENCY_BY_REGION_BIT);
    }
  }
  assert(color_to_input);
  std::cout<<"Vulkan pass planner: preservation, sampling barriers, alias rejection, LRZ and GMEM checks passed\n";
}
