#include "render_graph.h"

#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <unordered_map>

namespace mgr::vulkan {
namespace {
struct Use {
  AttachmentId id;
  VkImageLayout layout;
  VkPipelineStageFlags stage;
  VkAccessFlags access;
  bool write, sampled;
};
bool depth_format(VkFormat format) {
  switch (format) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32:
    case VK_FORMAT_D32_SFLOAT: case VK_FORMAT_S8_UINT:
    case VK_FORMAT_D16_UNORM_S8_UINT: case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return true;
    default: return false;
  }
}
VkImageLayout attachment_layout(const Attachment &a) {
  return depth_format(a.format) ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
                               : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
}
VkImageLayout read_layout(const Attachment &a) {
  return depth_format(a.format) ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                               : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}
VkAttachmentReference2 reference(uint32_t index, const Use &use,
                                  const Attachment &a) {
  VkAttachmentReference2 r{};
  r.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2;
  r.attachment = index; r.layout = use.layout; r.aspectMask = a.aspects;
  return r;
}
uint64_t checked_mul(uint64_t a, uint64_t b) {
  if (b && a > std::numeric_limits<uint64_t>::max() / b)
    throw std::invalid_argument("GMEM estimate overflow");
  return a*b;
}
int direction(VkCompareOp op) {
  if (op == VK_COMPARE_OP_LESS || op == VK_COMPARE_OP_LESS_OR_EQUAL) return -1;
  if (op == VK_COMPARE_OP_GREATER || op == VK_COMPARE_OP_GREATER_OR_EQUAL) return 1;
  return 0;
}
VkSubpassDependency2 dependency(uint32_t src, uint32_t dst,
                               const Use &from, const Use &to,
                               bool by_region) {
  VkSubpassDependency2 d{};
  d.sType = VK_STRUCTURE_TYPE_SUBPASS_DEPENDENCY_2;
  d.srcSubpass = src; d.dstSubpass = dst;
  d.srcStageMask = from.stage; d.srcAccessMask = from.access;
  d.dstStageMask = to.stage; d.dstAccessMask = to.access;
  d.dependencyFlags = by_region ? VK_DEPENDENCY_BY_REGION_BIT : 0;
  return d;
}
Use final_transition_scope(AttachmentId id, VkImageLayout layout) {
  switch(layout) {
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
      return {id,layout,VK_PIPELINE_STAGE_VERTEX_SHADER_BIT|VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
              VK_ACCESS_SHADER_READ_BIT,false,false};
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
      return {id,layout,VK_PIPELINE_STAGE_VERTEX_SHADER_BIT|VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT|
                         VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
              VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT,false,false};
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
      return {id,layout,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
              VK_ACCESS_COLOR_ATTACHMENT_READ_BIT|VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,true,false};
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
      return {id,layout,VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
              VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT|VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,true,false};
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
      return {id,layout,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_READ_BIT,false,false};
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
      return {id,layout,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,true,false};
    case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
      return {id,layout,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,0,false,false};
    default:
      throw std::invalid_argument("explicit attachment barriers need a known final-layout scope");
  }
}
}

uint32_t attachment_bytes_per_sample(VkFormat f) {
  switch (f) {
    case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SNORM:
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_S8_UINT: return 1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SNORM:
    case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R16_UNORM: case VK_FORMAT_R16_SNORM:
    case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT: case VK_FORMAT_R16_SFLOAT:
    case VK_FORMAT_R5G6B5_UNORM_PACK16: case VK_FORMAT_B5G6R5_UNORM_PACK16:
    case VK_FORMAT_R5G5B5A1_UNORM_PACK16: case VK_FORMAT_B5G5R5A1_UNORM_PACK16:
    case VK_FORMAT_A1R5G5B5_UNORM_PACK16: case VK_FORMAT_R4G4B4A4_UNORM_PACK16:
    case VK_FORMAT_B4G4R4A4_UNORM_PACK16: case VK_FORMAT_D16_UNORM: return 2;
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SNORM:
    case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R16G16_SNORM:
    case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32_SFLOAT:
    case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D24_UNORM_S8_UINT:
    case VK_FORMAT_D32_SFLOAT: case VK_FORMAT_D16_UNORM_S8_UINT: return 4;
    case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_R16G16B16A16_SNORM:
    case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32_SFLOAT:
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return 8;
    case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT:
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
    default: throw std::invalid_argument("unsupported render attachment format in tile estimate");
  }
}

RenderGraphPlan compile_render_graph(const std::vector<Attachment> &attachments,
                                    const std::vector<Pass> &passes,
                                    const PlannerOptions &options) {
  if (!options.maximum_subpasses || !options.tile_width_hint || !options.tile_height_hint)
    throw std::invalid_argument("zero planner limit/tile dimensions");
  RenderGraphPlan result;
  if (passes.empty()) return result;
  const auto count = attachments.size();
  std::vector<std::vector<Use>> uses(passes.size());
  std::vector<std::vector<uint32_t>> sites(count);
  for (size_t id=0; id<count; ++id) {
    const auto &a=attachments[id];
    const auto s=static_cast<uint32_t>(a.samples);
    if (!a.width || !a.height || !s || (s&(s-1)) || s>64 || a.format==VK_FORMAT_UNDEFINED)
      throw std::invalid_argument("invalid attachment extent/format/samples");
    const auto ds=a.aspects&(VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT);
    if ((depth_format(a.format) && (!ds || (a.aspects&VK_IMAGE_ASPECT_COLOR_BIT))) ||
        (!depth_format(a.format) && a.aspects!=VK_IMAGE_ASPECT_COLOR_BIT))
      throw std::invalid_argument("attachment aspect/format mismatch");
    if ((a.load==VK_ATTACHMENT_LOAD_OP_LOAD || a.stencil_load==VK_ATTACHMENT_LOAD_OP_LOAD || a.external_input)
        && a.initial_layout==VK_IMAGE_LAYOUT_UNDEFINED)
      throw std::invalid_argument("external/load attachment needs defined initial layout");
    attachment_bytes_per_sample(a.format);
  }
  std::vector<bool> defined(count);
  std::unordered_map<uint32_t,AttachmentId> last_alias;
  std::set<AttachmentId> retired_aliases;
  for (size_t id=0; id<count; ++id) defined[id]=attachments[id].external_input ||
      attachments[id].load==VK_ATTACHMENT_LOAD_OP_LOAD || attachments[id].stencil_load==VK_ATTACHMENT_LOAD_OP_LOAD;
  for (uint32_t pi=0; pi<passes.size(); ++pi) {
    const auto &p=passes[pi];
    if (!p.resolves.empty() && p.resolves.size()!=p.colors.size())
      throw std::invalid_argument("resolve slot count differs from color count");
    auto valid=[&](AttachmentId id)->const Attachment& {
      if (id>=count) throw std::invalid_argument("attachment ID out of range");
      return attachments[id];
    };
    auto add=[&](Use u) {
      valid(u.id);
      auto existing=std::find_if(uses[pi].begin(),uses[pi].end(),[&](const Use &x){return x.id==u.id;});
      if (existing!=uses[pi].end()) {
        // A depth read-only attachment can also be a subpass input. Other
        // read/write feedback needs specialized extension support, not guessing.
        if (u.write || existing->write || u.sampled || existing->sampled || u.layout!=existing->layout)
          throw std::invalid_argument("same-subpass attachment feedback/duplicate output unsupported");
        existing->access|=u.access; existing->stage|=u.stage;
      } else uses[pi].push_back(u);
    };
    std::optional<VkSampleCountFlagBits> raster_samples=p.multisampled_to_single;
    if(p.multisampled_to_single) {
      auto n=uint32_t(*p.multisampled_to_single);
      if(n<=1 || n>64 || (n&(n-1)) || !p.resolves.empty())
        throw std::invalid_argument("Invalid multisampled-to-single subpass");
    }
    uint32_t width=0,height=0;
    auto raster=[&](AttachmentId id) {
      const auto &a=valid(id);
      if (width && (width!=a.width || height!=a.height)) throw std::invalid_argument("subpass attachment extent mismatch");
      width=a.width;height=a.height;
      if(p.multisampled_to_single) {
        if(a.samples!=*p.multisampled_to_single &&
           (a.samples!=VK_SAMPLE_COUNT_1_BIT || depth_format(a.format)))
          throw std::invalid_argument("Unsupported multisampled-to-single attachment samples");
      } else {
        if (raster_samples && *raster_samples!=a.samples) throw std::invalid_argument("subpass raster samples mismatch");
        raster_samples=a.samples;
      }
    };
    for (size_t slot=0;slot<p.colors.size();++slot) {
      const auto id=p.colors[slot];
      if (id==unused_attachment) {
        if(!p.resolves.empty()&&p.resolves[slot]!=unused_attachment)
          throw std::invalid_argument("resolve provided for unused color slot");
        continue;
      }
      const auto &a=valid(id); raster(id);
      if (depth_format(a.format)) throw std::invalid_argument("depth format in color slot");
      add({id,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
           VK_ACCESS_COLOR_ATTACHMENT_READ_BIT|VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,true,false});
      if (!p.resolves.empty() && p.resolves[slot]!=unused_attachment) {
        const auto resolve_id=p.resolves[slot]; const auto &r=valid(resolve_id);
        if (a.samples==VK_SAMPLE_COUNT_1_BIT || r.samples!=VK_SAMPLE_COUNT_1_BIT ||
            a.format!=r.format || a.width!=r.width || a.height!=r.height)
          throw std::invalid_argument("invalid multisample resolve");
        add({resolve_id,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,true,false});
      }
    }
    if (p.depth) {
      const auto &a=valid(*p.depth);raster(*p.depth);
      if (!depth_format(a.format)) throw std::invalid_argument("color format in depth slot");
      if (p.depth_read_only && (p.depth_behavior.write || p.depth_behavior.stencil_write))
        throw std::invalid_argument("read-only depth attachment declares depth/stencil writes");
      const bool write=!p.depth_read_only&&(p.depth_behavior.write||p.depth_behavior.stencil_write);
      add({*p.depth,p.depth_read_only?VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
           VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
           static_cast<VkAccessFlags>(VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT|(write?VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT:0)),write,false});
    }
    std::set<AttachmentId> read_ids;
    for (const auto &r:p.reads) {
      const auto &a=valid(r.attachment);
      if (!read_ids.insert(r.attachment).second) throw std::invalid_argument("duplicate attachment read");
      if (r.kind==ReadKind::InputAttachment) {
        if (width && (width!=a.width || height!=a.height))
          throw std::invalid_argument("input attachment extent mismatch (use sampled texture)");
        width=a.width;height=a.height;
      }
      add({r.attachment,read_layout(a),VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
           r.kind==ReadKind::InputAttachment?VK_ACCESS_INPUT_ATTACHMENT_READ_BIT:VK_ACCESS_SHADER_READ_BIT,
           false,r.kind==ReadKind::SampledTexture});
    }
    if (!width) throw std::invalid_argument("graphics pass has no framebuffer attachment");
    std::map<uint32_t,AttachmentId> aliases;
    for (const auto &u:uses[pi]) {
      const auto &a=attachments[u.id];
      if (a.alias_group && aliases.contains(a.alias_group) && aliases[a.alias_group]!=u.id)
        throw std::invalid_argument("same-pass aliased images unsupported");
      aliases[a.alias_group]=u.id;
      if (a.alias_group && last_alias.contains(a.alias_group) && last_alias[a.alias_group]!=u.id) {
        if (retired_aliases.contains(u.id)) throw std::invalid_argument("reusing overwritten alias image unsupported");
        if (!u.write || a.load==VK_ATTACHMENT_LOAD_OP_LOAD || a.stencil_load==VK_ATTACHMENT_LOAD_OP_LOAD)
          throw std::invalid_argument("alias switch cannot preserve prior image contents");
        retired_aliases.insert(last_alias[a.alias_group]);
      }
      if (a.alias_group) last_alias[a.alias_group]=u.id;
      if (!u.write && sites[u.id].empty() && !u.sampled &&
          (a.load==VK_ATTACHMENT_LOAD_OP_CLEAR||a.stencil_load==VK_ATTACHMENT_LOAD_OP_CLEAR))
        throw std::invalid_argument("first-use input/read-only attachment cannot be cleared");
      if (!u.write && !defined[u.id])
        throw std::invalid_argument("attachment read has no external content or preceding producer");
      if (u.write) defined[u.id]=true;
      sites[u.id].push_back(pi);
    }
  }
  // Build conservative contiguous groups. Never reorder logical passes/draws.
  std::vector<std::vector<uint32_t>> groups;
  std::set<AttachmentId> active, sampled;
  std::map<uint32_t,AttachmentId> aliases;
  uint32_t width=0,height=0;
  for (uint32_t pi=0;pi<passes.size();++pi) {
    uint32_t pw=0,ph=0;
    for (const auto &u:uses[pi]) if (!u.sampled) {pw=attachments[u.id].width;ph=attachments[u.id].height;break;}
    bool split=groups.empty() || groups.back().size()>=options.maximum_subpasses || width!=pw || height!=ph;
    for (const auto &u:uses[pi]) {
      if ((u.sampled && active.contains(u.id)) || (!u.sampled && sampled.contains(u.id))) split=true;
      const auto alias=attachments[u.id].alias_group;
      if (alias && aliases.contains(alias) && aliases[alias]!=u.id) split=true;
    }
    if (split) {groups.emplace_back();active.clear();sampled.clear();aliases.clear();width=pw;height=ph;}
    groups.back().push_back(pi);
    for (const auto &u:uses[pi]) {
      (u.sampled?sampled:active).insert(u.id);
      if (attachments[u.id].alias_group) aliases[attachments[u.id].alias_group]=u.id;
    }
  }
  std::vector<uint32_t> pass_group(passes.size());
  for (uint32_t gi=0;gi<groups.size();++gi) for (auto pi:groups[gi]) pass_group[pi]=gi;
  struct Previous {Use use; uint32_t pass;};
  std::unordered_map<AttachmentId,Previous> previous;
  std::unordered_map<uint32_t,Previous> previous_alias;
  for (uint32_t gi=0;gi<groups.size();++gi) {
    RenderPassPlan plan;std::map<AttachmentId,uint32_t> local;
    const auto &indices=groups[gi];
    for (auto pi:indices) for (const auto &u:uses[pi]) if (!u.sampled && !local.contains(u.id)) {
      local[u.id]=static_cast<uint32_t>(plan.attachment_ids.size());plan.attachment_ids.push_back(u.id);
    }
    const auto &first=attachments[plan.attachment_ids.front()];plan.width=first.width;plan.height=first.height;
    for (auto id:plan.attachment_ids) {
      const auto &a=attachments[id];const bool first_group=pass_group[sites[id].front()]==gi;
      const bool last_group=pass_group[sites[id].back()]==gi;
      VkAttachmentDescription2 d{};d.sType=VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2;
      d.format=a.format;d.samples=a.samples;
      d.loadOp=first_group?a.load:VK_ATTACHMENT_LOAD_OP_LOAD;
      d.stencilLoadOp=first_group?a.stencil_load:VK_ATTACHMENT_LOAD_OP_LOAD;
      d.storeOp=(!last_group||a.external_output)?VK_ATTACHMENT_STORE_OP_STORE:a.store;
      d.stencilStoreOp=(!last_group||a.external_output)?VK_ATTACHMENT_STORE_OP_STORE:a.stencil_store;
      // Match the explicit inter-renderpass barrier, which transitions to the
      // first subpass layout. Initial external uses rely on renderpass transitions.
      VkImageLayout group_first_layout=attachment_layout(a);
      for(auto pi:indices) {
        const auto it=std::find_if(uses[pi].begin(),uses[pi].end(),[&](const Use &u){return u.id==id&&!u.sampled;});
        if(it!=uses[pi].end()){group_first_layout=it->layout;break;}
      }
      d.initialLayout=first_group?a.initial_layout:group_first_layout;
      if(a.alias_group && previous_alias.contains(a.alias_group) &&
          previous_alias[a.alias_group].use.id!=id)
        d.initialLayout=VK_IMAGE_LAYOUT_UNDEFINED; // New alias content is discarded.
      d.finalLayout=last_group&&a.final_layout!=VK_IMAGE_LAYOUT_UNDEFINED?a.final_layout:attachment_layout(a);
      plan.attachments.push_back(d);
      if (first_group && last_group && !a.external_input && !a.external_output &&
          a.load!=VK_ATTACHMENT_LOAD_OP_LOAD && a.stencil_load!=VK_ATTACHMENT_LOAD_OP_LOAD &&
          a.store==VK_ATTACHMENT_STORE_OP_DONT_CARE && a.stencil_store==VK_ATTACHMENT_STORE_OP_DONT_CARE &&
          (a.final_layout==VK_IMAGE_LAYOUT_UNDEFINED||a.final_layout==attachment_layout(a)) &&
          std::none_of(sites[id].begin(),sites[id].end(),[&](uint32_t pi){
            return std::any_of(uses[pi].begin(),uses[pi].end(),[&](const Use &u){return u.id==id&&u.sampled;});
          })) plan.transient_attachments.push_back(id);
    }
    std::unordered_map<AttachmentId,int> depth_direction;
    std::unordered_map<AttachmentId,bool> depth_invalid;
    for (uint32_t si=0;si<indices.size();++si) {
      const auto pi=indices[si];const auto &p=passes[pi];SubpassPlan s;s.source_pass=pi;
      s.multisampled_to_single=p.multisampled_to_single;
      auto ref=[&](AttachmentId id) {
        if(id==unused_attachment) {VkAttachmentReference2 r{};r.sType=VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2;r.attachment=VK_ATTACHMENT_UNUSED;return r;}
        const auto use=std::find_if(uses[pi].begin(),uses[pi].end(),[&](const Use &u){return u.id==id;});
        return reference(local.at(id),*use,attachments[id]);
      };
      for(auto id:p.colors)s.colors.push_back(ref(id));
      for(auto id:p.resolves)s.resolves.push_back(ref(id));
      if(p.depth)s.depth=ref(*p.depth);
      for(const auto &r:p.reads)if(r.kind==ReadKind::InputAttachment)s.inputs.push_back(ref(r.attachment));
      for(auto id:plan.attachment_ids) {
        bool before=false,after=false,present=false;
        for(auto where:sites[id])if(pass_group[where]==gi) {
          before|=where<pi;after|=where>pi;present|=where==pi;
        }
        if(before&&after&&!present)s.preserve.push_back(local[id]);
      }
      s.lrz={false,"no depth attachment"};
      if(p.depth) {
        const auto id=*p.depth;const auto &db=p.depth_behavior;const int dir=direction(db.compare);
        const bool cleared=attachments[id].load==VK_ATTACHMENT_LOAD_OP_CLEAR &&
            pass_group[sites[id].front()]==gi;
        std::string reason;
        if(!db.test)reason="depth test disabled";
        else if(!dir)reason="non-monotonic depth comparison";
        else if(db.fragment_depth_output)reason="fragment shader writes depth";
        else if(db.fragment_discard)reason="fragment discard can inhibit early depth/LRZ updates";
        else if(db.stencil_write)reason="stencil writes: conservative LRZ policy";
        else if(depth_direction.contains(id)&&depth_direction[id]!=dir)reason="depth comparison direction changed without a clear";
        else if(depth_invalid[id])reason="earlier incompatible depth state in this renderpass";
        else if(!cleared)reason="no known full depth clear establishes LRZ contents";
        if(!reason.empty())depth_invalid[id]=true;
        if(dir)depth_direction[id]=dir;
        s.lrz={reason.empty(),reason.empty()?"monotonic depth after full clear; driver decides actual LRZ use":reason};
      }
      plan.subpasses.push_back(std::move(s));
    }
    // Every pair of conflicting accesses is connected; readers before a later
    // writer are not lost by tracking only the most recent reader.
    for(uint32_t di=0;di<indices.size();++di)for(uint32_t si=0;si<di;++si)
      for(const auto &src:uses[indices[si]])for(const auto &dst:uses[indices[di]])
        if(src.id==dst.id&&!src.sampled&&!dst.sampled&&(src.write||dst.write))
          plan.dependencies.push_back(dependency(si,di,src,dst,true));
    for(auto pi:indices)for(const auto &u:uses[pi]) {
      const auto &a=attachments[u.id];
      if(previous.contains(u.id) && pass_group[previous[u.id].pass]!=gi) {
        const auto &prev=previous[u.id];
        VkImageLayout old=prev.use.sampled?prev.use.layout:attachment_layout(a);
        if(pass_group[sites[u.id].back()]==pass_group[prev.pass]&&a.final_layout!=VK_IMAGE_LAYOUT_UNDEFINED)old=a.final_layout;
        result.barriers.push_back({u.id,pi,old,u.layout,prev.use.stage,u.stage,prev.use.access,u.access,false});
      } else if(!previous.contains(u.id)&&u.sampled) {
        result.barriers.push_back({u.id,pi,a.initial_layout,u.layout,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,u.stage,
                                   VK_ACCESS_MEMORY_WRITE_BIT,u.access,false});
      }
      if(a.alias_group && previous_alias.contains(a.alias_group) && previous_alias[a.alias_group].use.id!=u.id) {
        const auto &prev=previous_alias[a.alias_group];
        result.barriers.push_back({u.id,pi,VK_IMAGE_LAYOUT_UNDEFINED,u.layout,prev.use.stage,u.stage,prev.use.access,u.access,true});
      }
      if(a.alias_group)previous_alias[a.alias_group]={u,pi};
      previous[u.id]={u,pi};
    }
    std::set<AttachmentId> external_first_uses;
    for(uint32_t si=0;si<indices.size();++si)for(const auto &u:uses[indices[si]])if(!u.sampled) {
      if(!options.explicit_attachment_barriers) {
        // Generic graphs have no contract for arbitrary external producers or
        // consumers. Keep their conservative boundary until callers supply
        // explicit barriers rather than guessing stages from the image layout.
        Use outside{u.id,u.layout,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT,true,false};
        plan.dependencies.push_back(dependency(VK_SUBPASS_EXTERNAL,si,outside,u,false));
        plan.dependencies.push_back(dependency(si,VK_SUBPASS_EXTERNAL,u,outside,false));
        continue;
      }
      const auto &description=plan.attachments[local.at(u.id)];
      if(external_first_uses.insert(u.id).second) {
        if(description.initialLayout==VK_IMAGE_LAYOUT_UNDEFINED) {
          // A discarded attachment still needs its initial layout transition;
          // there are no prior memory accesses to flush or make visible.
          Use discard{u.id,VK_IMAGE_LAYOUT_UNDEFINED,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,0,false,false};
          plan.dependencies.push_back(dependency(VK_SUBPASS_EXTERNAL,si,discard,u,false));
        } else if(description.initialLayout!=u.layout) {
          throw std::invalid_argument("explicit attachment barrier did not establish first-use layout");
        }
      }
      // Stores and automatic final transitions remain synchronized with real
      // graphics consumers. An unchanged layout needs no external dependency:
      // its next use is covered by the caller's explicit image barrier.
      if(description.finalLayout!=u.layout)
        plan.dependencies.push_back(dependency(si,VK_SUBPASS_EXTERNAL,u,
            final_transition_scope(u.id,description.finalLayout),false));
    }
    uint64_t bytes=0;
    for(auto id:plan.attachment_ids) {
      const auto &a=attachments[id];
      const auto tile=checked_mul(std::min(options.tile_width_hint,a.width),std::min(options.tile_height_hint,a.height));
      uint32_t effective_samples=a.samples;
      for(auto pi:indices) {
        const auto &pass=passes[pi];
        if(pass.multisampled_to_single && std::find(pass.colors.begin(),pass.colors.end(),id)!=pass.colors.end())
          effective_samples=std::max(effective_samples,uint32_t(*pass.multisampled_to_single));
      }
      const auto amount=checked_mul(checked_mul(tile,attachment_bytes_per_sample(a.format)),effective_samples);
      if(bytes>std::numeric_limits<uint64_t>::max()-amount)throw std::invalid_argument("tile footprint overflow");
      bytes+=amount;
    }
    plan.estimated_tile_bytes=bytes;
    plan.exceeds_gmem_hint=options.gmem_budget_hint_bytes&&bytes>options.gmem_budget_hint_bytes;
    if(plan.exceeds_gmem_hint)result.diagnostics.push_back("attachment footprint exceeds GMEM tuning hint; driver tiling may shrink tiles or use sysmem");
    result.groups.push_back(std::move(plan));
  }
  // A last use as a sampled texture is outside VkRenderPass attachment final
  // transitions. Honor an explicitly requested external layout separately.
  for(const auto &[id,prev]:previous) {
    const auto &a=attachments[id];
    if(prev.use.sampled && a.final_layout!=VK_IMAGE_LAYOUT_UNDEFINED && a.final_layout!=prev.use.layout)
      result.barriers.push_back({id,static_cast<uint32_t>(passes.size()),prev.use.layout,a.final_layout,
          prev.use.stage,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,prev.use.access,VK_ACCESS_MEMORY_READ_BIT,false});
  }
  return result;
}

VkResult create_render_pass(VkDevice device, PFN_vkCreateRenderPass2 create,
                            const RenderPassPlan &plan, VkRenderPass *result,
                            const VkAllocationCallbacks *allocator) {
  return create_render_pass(device, create, plan, result, false, allocator);
}
VkResult create_render_pass(VkDevice device, PFN_vkCreateRenderPass2 create,
                            const RenderPassPlan &plan, VkRenderPass *result,
                            bool final_shader_resolve,
                            const VkAllocationCallbacks *allocator) {
  if (!create || !result || plan.subpasses.empty()) return VK_ERROR_INITIALIZATION_FAILED;
  *result=VK_NULL_HANDLE;
  if (final_shader_resolve) {
    const auto &last = plan.subpasses.back();
    // The dedicated path is a full, single-sample color input copy, with no
    // depth, multisample resolve, or incoming destination contents to retain.
    if (plan.subpasses.size() < 2 || last.inputs.size() != 1 ||
        last.colors.empty() || last.colors.size() > 2 || last.depth ||
        !last.resolves.empty() || last.multisampled_to_single)
      return VK_ERROR_INITIALIZATION_FAILED;
    for (const auto &color : last.colors) {
      if (color.attachment >= plan.attachments.size() ||
          plan.attachments[color.attachment].samples != VK_SAMPLE_COUNT_1_BIT)
        return VK_ERROR_INITIALIZATION_FAILED;
      // A scene output may have been read as an external input by a seed
      // subpass. LOAD preserves that earlier read; the shader resolve itself
      // fully overwrites it. Never allow a previous GMEM color/depth producer.
      const auto &attachment = plan.attachments[color.attachment];
      if (attachment.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD) {
        bool read = false;
        for (size_t i = 0; i + 1 < plan.subpasses.size(); ++i) {
          const auto &subpass = plan.subpasses[i];
          for (const auto &input : subpass.inputs)
            read |= input.attachment == color.attachment;
          if (std::any_of(subpass.colors.begin(), subpass.colors.end(),
                  [&](const auto &ref) { return ref.attachment == color.attachment; }) ||
              (subpass.depth && subpass.depth->attachment == color.attachment))
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (!read)
          return VK_ERROR_INITIALIZATION_FAILED;
      } else if (attachment.loadOp != VK_ATTACHMENT_LOAD_OP_DONT_CARE) {
        return VK_ERROR_INITIALIZATION_FAILED;
      }
    }
  }
  std::vector<VkSubpassDescription2> subpasses;
  std::vector<VkMultisampledRenderToSingleSampledInfoEXT> msrtss(plan.subpasses.size());
  size_t subpass_index=0;
  for(const auto &s:plan.subpasses) {
    VkSubpassDescription2 d{};d.sType=VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2;
    if(s.multisampled_to_single) {
      auto &m=msrtss[subpass_index];
      m.sType=VK_STRUCTURE_TYPE_MULTISAMPLED_RENDER_TO_SINGLE_SAMPLED_INFO_EXT;
      m.multisampledRenderToSingleSampledEnable=VK_TRUE;
      m.rasterizationSamples=*s.multisampled_to_single;
      d.pNext=&m;
    }
    ++subpass_index;
    if (final_shader_resolve && subpass_index == plan.subpasses.size())
      d.flags = VK_SUBPASS_DESCRIPTION_SHADER_RESOLVE_BIT_QCOM;
    d.pipelineBindPoint=VK_PIPELINE_BIND_POINT_GRAPHICS;
    d.colorAttachmentCount=static_cast<uint32_t>(s.colors.size());d.pColorAttachments=s.colors.data();
    d.pResolveAttachments=s.resolves.empty()?nullptr:s.resolves.data();
    d.inputAttachmentCount=static_cast<uint32_t>(s.inputs.size());d.pInputAttachments=s.inputs.data();
    d.pDepthStencilAttachment=s.depth?&*s.depth:nullptr;
    d.preserveAttachmentCount=static_cast<uint32_t>(s.preserve.size());d.pPreserveAttachments=s.preserve.data();
    subpasses.push_back(d);
  }
  VkRenderPassCreateInfo2 info{};info.sType=VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2;
  VkRenderPassFragmentDensityMapCreateInfoEXT fdm_info{
      VK_STRUCTURE_TYPE_RENDER_PASS_FRAGMENT_DENSITY_MAP_CREATE_INFO_EXT};
  if (plan.fdm_attachment != VK_ATTACHMENT_UNUSED) {
    fdm_info.fragmentDensityMapAttachment.attachment = plan.fdm_attachment;
    fdm_info.fragmentDensityMapAttachment.layout = VK_IMAGE_LAYOUT_FRAGMENT_DENSITY_MAP_OPTIMAL_EXT;
    info.pNext = &fdm_info;
  }
  info.attachmentCount=static_cast<uint32_t>(plan.attachments.size());info.pAttachments=plan.attachments.data();
  info.subpassCount=static_cast<uint32_t>(subpasses.size());info.pSubpasses=subpasses.data();
  info.dependencyCount=static_cast<uint32_t>(plan.dependencies.size());info.pDependencies=plan.dependencies.data();
  return create(device,&info,allocator,result);
}
} // namespace mgr::vulkan
