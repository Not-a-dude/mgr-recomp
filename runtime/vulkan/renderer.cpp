#include "renderer.h"
#include "upload_validation.h"
#include "attachment_copy_vert.h"
#include "attachment_copy_frag.h"
#include "attachment_copy_dual_frag.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <sstream>
#include <unordered_map>
#include <utility>
#include <unistd.h>

namespace mgr::vulkan {
namespace {
ConstantUsage coalesce_constant_slots(const std::array<bool, 288> &used) {
  ConstantUsage out;
  uint16_t run_start = 0;
  bool in_run = false;
  for (uint32_t s = 0; s < 288; ++s) {
    if (used[s]) {
      if (!in_run) {
        run_start = static_cast<uint16_t>(s * 16);
        in_run = true;
      }
    } else if (in_run) {
      uint16_t end = static_cast<uint16_t>(s * 16);
      out.spans.push_back({run_start, static_cast<uint16_t>(end - run_start)});
      out.total_bytes += end - run_start;
      in_run = false;
    }
  }
  if (in_run) {
    constexpr uint16_t end = 288 * 16;
    out.spans.push_back({run_start, static_cast<uint16_t>(end - run_start)});
    out.total_bytes += end - run_start;
  }
  out.full = out.spans.size() == 1 && out.spans[0].offset == 0 &&
             out.spans[0].size == sizeof(ShaderConstants);
  return out;
}
struct SamplerKey4 {
  uint32_t mask = 0;
  std::array<VkSampler, 4> samplers{};
  std::array<VkImageView, 4> views{};
  bool operator==(const SamplerKey4 &o) const = default;
};
struct SamplerKey16 {
  uint32_t mask = 0;
  std::array<VkSampler, 16> samplers{};
  std::array<VkImageView, 16> views{};
  bool operator==(const SamplerKey16 &o) const {
    if (mask != o.mask)
      return false;
    uint32_t m = mask;
    while (m) {
      uint32_t i = static_cast<uint32_t>(std::countr_zero(m));
      m &= m - 1;
      if (samplers[i] != o.samplers[i] || views[i] != o.views[i])
        return false;
    }
    return true;
  }
};
struct SamplerKey16Hash {
  size_t operator()(const SamplerKey16 &k) const noexcept {
    uint64_t h = 14695981039346656037ull ^ k.mask;
    uint32_t m = k.mask;
    while (m) {
      uint32_t i = static_cast<uint32_t>(std::countr_zero(m));
      m &= m - 1;
      h = (h ^ reinterpret_cast<uintptr_t>(k.samplers[i])) * 1099511628211ull;
      h = (h ^ reinterpret_cast<uintptr_t>(k.views[i])) * 1099511628211ull;
    }
    h ^= h >> 33;
    return static_cast<size_t>(h);
  }
};
uint32_t sampler_mask(std::span<const uint32_t> code, uint32_t expected_set,
                      uint32_t maximum) {
  if (code.size() < 5 || code[0] != 0x07230203)
    throw std::invalid_argument("Invalid SPIR-V header");
  struct Decorations {
    uint32_t set = UINT32_MAX, binding = UINT32_MAX;
  };
  std::unordered_map<uint32_t, Decorations> decorations;
  for (size_t o = 5; o < code.size();) {
    uint32_t n = code[o] >> 16, op = code[o] & 0xffff;
    if (!n || n > code.size() - o)
      throw std::invalid_argument("Invalid SPIR-V instruction extent");
    if (op == 71 && n >= 4) {
      if (code[o + 2] == 34)
        decorations[code[o + 1]].set = code[o + 3];
      if (code[o + 2] == 33)
        decorations[code[o + 1]].binding = code[o + 3];
    }
    o += n;
  }
  uint32_t mask = 0;
  for (const auto &[id, d] : decorations) {
    (void)id;
    if (d.set == UINT32_MAX)
      continue;
    if (d.set == 0) {
      if (expected_set == 2 && d.binding == 2)
        continue; // Fragment-only query-counter storage ABI.
      if (d.binding == 3)
        continue; // Batch SSBO storage ABI (VS + FS).
      if (d.binding != expected_set - 1)
        throw std::invalid_argument("Unsupported constants binding");
      continue;
    }
    if (d.set != expected_set || d.binding >= maximum)
      throw std::invalid_argument("Shader descriptor ABI mismatch");
    mask |= 1u << d.binding;
  }
  return mask;
}
VkDeviceSize aligned(VkDeviceSize n, VkDeviceSize alignment) {
  return (n + alignment - 1) / alignment * alignment;
}
std::vector<uint32_t> compatibility(const RenderPassPlan &p) {
  std::vector<uint32_t> key;
  key.push_back(p.attachments.size());
  for (const auto &a : p.attachments) {
    key.push_back(a.format);
    key.push_back(a.samples);
    key.push_back(a.flags);
  }
  key.push_back(p.subpasses.size());
  for (const auto &s : p.subpasses) {
    key.push_back(s.multisampled_to_single.value_or(VkSampleCountFlagBits(0)));
    for (const auto *refs : {&s.colors, &s.resolves, &s.inputs}) {
      key.push_back(refs->size());
      for (const auto &r : *refs) {
        key.push_back(r.attachment);
        key.push_back(r.aspectMask);
      }
    }
    key.push_back(s.depth ? s.depth->attachment : VK_ATTACHMENT_UNUSED);
  }
  return key;
}
template <class T> void append_pod(std::string &out, const T &value) {
  out.append(reinterpret_cast<const char *>(&value), sizeof(T));
}
std::string render_pass_key(const RenderPassPlan &plan) {
  std::string key;
  key.reserve(256);
  auto append_ref = [&](const VkAttachmentReference2 &r) {
    append_pod(key, r.attachment);
    append_pod(key, r.layout);
    append_pod(key, r.aspectMask);
  };
  uint32_t att_count = static_cast<uint32_t>(plan.attachments.size());
  append_pod(key, att_count);
  for (const auto &a : plan.attachments) {
    append_pod(key, a.flags);
    append_pod(key, a.format);
    append_pod(key, a.samples);
    append_pod(key, a.loadOp);
    append_pod(key, a.storeOp);
    append_pod(key, a.stencilLoadOp);
    append_pod(key, a.stencilStoreOp);
    append_pod(key, a.initialLayout);
    append_pod(key, a.finalLayout);
  }
  uint32_t sub_count = static_cast<uint32_t>(plan.subpasses.size());
  append_pod(key, sub_count);
  for (const auto &s : plan.subpasses) {
    uint32_t msrtss = s.multisampled_to_single ? uint32_t(*s.multisampled_to_single) : 0u;
    append_pod(key, msrtss);
    for (const auto *refs : {&s.colors, &s.resolves, &s.inputs}) {
      uint32_t n = static_cast<uint32_t>(refs->size());
      append_pod(key, n);
      for (const auto &r : *refs)
        append_ref(r);
    }
    uint8_t has_depth = s.depth.has_value() ? 1 : 0;
    append_pod(key, has_depth);
    if (s.depth)
      append_ref(*s.depth);
    uint32_t pres_count = static_cast<uint32_t>(s.preserve.size());
    append_pod(key, pres_count);
    for (uint32_t p : s.preserve)
      append_pod(key, p);
  }
  uint32_t dep_count = static_cast<uint32_t>(plan.dependencies.size());
  append_pod(key, dep_count);
  for (const auto &d : plan.dependencies) {
    append_pod(key, d.srcSubpass);
    append_pod(key, d.dstSubpass);
    append_pod(key, d.srcStageMask);
    append_pod(key, d.dstStageMask);
    append_pod(key, d.srcAccessMask);
    append_pod(key, d.dstAccessMask);
    append_pod(key, d.dependencyFlags);
    append_pod(key, d.viewOffset);
  }
  return key;
}
std::string framebuffer_key(VkRenderPass pass, uint32_t width, uint32_t height,
                            std::span<const VkImageView> views) {
  std::string key;
  key.reserve(sizeof(pass) + 8 + views.size() * sizeof(VkImageView));
  append_pod(key, pass);
  append_pod(key, width);
  append_pod(key, height);
  for (VkImageView v : views)
    append_pod(key, v);
  return key;
}
} // namespace
ConstantUsage analyze_shader_constants(std::span<const uint32_t> code,
                                       uint32_t expected_binding) {
  if (code.size() < 5 || code[0] != 0x07230203)
    throw std::invalid_argument("Invalid SPIR-V header");
  std::unordered_map<uint32_t, uint32_t> dec_set, dec_binding;
  std::unordered_map<uint64_t, uint32_t> member_offset;
  std::unordered_map<uint32_t, bool> int_types;
  std::unordered_map<uint32_t, uint32_t> int_constants;
  std::unordered_map<uint32_t, uint32_t> ptr_pointee;
  std::unordered_map<uint32_t, uint32_t> array_lengths;
  std::unordered_map<uint32_t, std::vector<uint32_t>> struct_members;
  std::vector<std::pair<uint32_t, uint32_t>> uniform_vars; // var_id, struct_type
  for (size_t o = 5; o < code.size();) {
    uint32_t n = code[o] >> 16, op = code[o] & 0xffff;
    if (!n || n > code.size() - o)
      throw std::invalid_argument("Invalid SPIR-V instruction extent");
    if (op == 71 && n >= 4) {
      if (code[o + 2] == 34)
        dec_set[code[o + 1]] = code[o + 3];
      else if (code[o + 2] == 33)
        dec_binding[code[o + 1]] = code[o + 3];
    } else if (op == 72 && n >= 5 && code[o + 3] == 35) {
      uint64_t key = (uint64_t(code[o + 1]) << 32) | code[o + 2];
      member_offset[key] = code[o + 4];
    } else if (op == 21 && n >= 4 && code[o + 2] == 32) {
      int_types[code[o + 1]] = true;
    } else if (op == 43 && n == 4 && int_types.contains(code[o + 1])) {
      int_constants[code[o + 2]] = code[o + 3];
    } else if (op == 28 && n >= 4) {
      if (auto it = int_constants.find(code[o + 3]); it != int_constants.end())
        array_lengths[code[o + 1]] = it->second;
      else
        array_lengths[code[o + 1]] = UINT32_MAX;
    } else if (op == 30 && n >= 2) {
      struct_members[code[o + 1]].assign(code.begin() + o + 2,
                                         code.begin() + o + n);
    } else if (op == 32 && n >= 4) {
      ptr_pointee[code[o + 1]] = code[o + 3];
    } else if (op == 59 && n >= 4 && code[o + 3] == 2) {
      uniform_vars.emplace_back(code[o + 2], ptr_pointee[code[o + 1]]);
    }
    o += n;
  }
  std::vector<uint32_t> target_vars;
  std::array<bool, 288> used{};
  for (auto [var_id, struct_type] : uniform_vars) {
    auto set_it = dec_set.find(var_id);
    auto bind_it = dec_binding.find(var_id);
    if (set_it == dec_set.end() || bind_it == dec_binding.end() ||
        set_it->second != 0 || bind_it->second != expected_binding)
      continue;
    auto st_it = struct_members.find(struct_type);
    if (st_it == struct_members.end() || st_it->second.size() > 3) {
      used.fill(true);
      return coalesce_constant_slots(used);
    }
    for (uint32_t m = 0; m < st_it->second.size(); ++m) {
      uint64_t mkey = (uint64_t(struct_type) << 32) | m;
      auto off_it = member_offset.find(mkey);
      uint32_t expected_off = m == 0 ? 0u : (m == 1 ? 4096u : 4352u);
      auto arr_it = array_lengths.find(st_it->second[m]);
      uint32_t expected_len = m == 0 ? 256u : 16u;
      if (off_it == member_offset.end() || off_it->second != expected_off ||
          arr_it == array_lengths.end() || arr_it->second != expected_len) {
        used.fill(true);
        return coalesce_constant_slots(used);
      }
    }
    target_vars.push_back(var_id);
  }
  if (target_vars.empty())
    return {};
  auto is_target_var = [&](uint32_t id) {
    return std::find(target_vars.begin(), target_vars.end(), id) !=
           target_vars.end();
  };
  bool in_fn = false;
  for (size_t o = 5; o < code.size();) {
    uint32_t n = code[o] >> 16, op = code[o] & 0xffff;
    if (op == 54) {
      in_fn = true;
    } else if (op == 56) {
      in_fn = false;
    } else if (in_fn && (op == 65 || op == 66) && n >= 5 &&
               is_target_var(code[o + 3])) {
      auto m_it = int_constants.find(code[o + 4]);
      if (m_it == int_constants.end() || m_it->second > 2) {
        used.fill(true);
        break;
      }
      uint32_t member = m_it->second;
      auto mark_member = [&] {
        if (member == 0)
          std::fill(used.begin(), used.begin() + 256, true);
        else if (member == 1)
          std::fill(used.begin() + 256, used.begin() + 272, true);
        else
          std::fill(used.begin() + 272, used.end(), true);
      };
      if (n >= 6) {
        auto idx_it = int_constants.find(code[o + 5]);
        if (idx_it == int_constants.end()) {
          mark_member();
        } else {
          uint32_t idx = idx_it->second;
          if (member == 0 && idx < 256)
            used[idx] = true;
          else if (member == 1 && idx < 16)
            used[256 + idx] = true;
          else if (member == 2 && idx < 16)
            used[272 + idx] = true;
          else
            mark_member();
        }
      } else {
        mark_member();
      }
    } else if (in_fn) {
      for (uint32_t k = 1; k < n; ++k)
        if (is_target_var(code[o + k])) {
          used.fill(true);
          return coalesce_constant_slots(used);
        }
    }
    o += n;
  }
  return coalesce_constant_slots(used);
}
ConstantUsage merge_constant_usage(const ConstantUsage &a,
                                   const ConstantUsage &b) {
  std::array<bool, 288> used{};
  for (const auto *u : {&a, &b})
    for (const auto &s : u->spans) {
      uint32_t first = s.offset / 16;
      uint32_t last = std::min<uint32_t>(288, (uint32_t(s.offset) + s.size) / 16);
      for (uint32_t i = first; i < last; ++i)
        used[i] = true;
    }
  return coalesce_constant_slots(used);
}
struct Batch::Work {
  Device *device = nullptr;
  VkCommandBuffer command = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  uint64_t submission_sequence = 0;
  VkDescriptorPool constants_pool = VK_NULL_HANDLE;
  VkDescriptorSet constants_set = VK_NULL_HANDLE;
  VkDescriptorPool descriptors = VK_NULL_HANDLE;
  Buffer constants;
  Buffer dummy_query_counter;
  Buffer batch_ssbo;
  uint32_t batch_item_count = 0;
  bool query_counter_configured = false;
  VkDeviceSize query_counter_bytes = 0;
  VkBuffer bound_constants_handle = VK_NULL_HANDLE;
  Buffer staging_arena;
  VkDeviceSize staging_offset = 0;
  std::vector<Buffer> staging_uploads;
  std::vector<std::pair<SamplerKey4, VkDescriptorSet>> vs_set_cache;
  std::unordered_map<SamplerKey16, VkDescriptorSet, SamplerKey16Hash>
      ps_set_cache;
  std::unordered_map<ResourceId, VkDescriptorSet> input_set_cache;
  VkDeviceSize stride = 0;
  uint32_t max_draws = 0, draws = 0, pool_capacity = 0;
  ~Work() {
    if (!device)
      return;
    if (descriptors)
      device->vk.DestroyDescriptorPool(device->handle, descriptors, nullptr);
    if (constants_pool)
      device->vk.DestroyDescriptorPool(device->handle, constants_pool, nullptr);
    if (fence)
      device->vk.DestroyFence(device->handle, fence, nullptr);
    if (command)
      device->vk.FreeCommandBuffers(device->handle, device->command_pool, 1,
                                    &command);
  }
};
Renderer::Sampler::Sampler(Device &d, VkSampler h) : device(&d), handle(h) {}
Renderer::Sampler::~Sampler() {
  if (device && handle)
    device->vk.DestroySampler(device->handle, handle, nullptr);
}
Renderer::Sampler::Sampler(Sampler &&x) noexcept { *this = std::move(x); }
Renderer::Sampler &Renderer::Sampler::operator=(Sampler &&x) noexcept {
  if (this != &x) {
    if (device && handle)
      device->vk.DestroySampler(device->handle, handle, nullptr);
    device = std::exchange(x.device, nullptr);
    handle = std::exchange(x.handle, VK_NULL_HANDLE);
  }
  return *this;
}
Renderer::Pipeline::~Pipeline() {
  if (device && handle)
    device->vk.DestroyPipeline(device->handle, handle, nullptr);
}
Renderer::Pipeline::Pipeline(Pipeline &&x) noexcept { *this = std::move(x); }
Renderer::Pipeline &Renderer::Pipeline::operator=(Pipeline &&x) noexcept {
  if (this != &x) {
    if (device && handle)
      device->vk.DestroyPipeline(device->handle, handle, nullptr);
    device = std::exchange(x.device, nullptr);
    handle = std::exchange(x.handle, VK_NULL_HANDLE);
    subpass = x.subpass;
    vs_samplers = x.vs_samplers;
    ps_samplers = x.ps_samplers;
    vs_constants = std::move(x.vs_constants);
    ps_constants = std::move(x.ps_constants);
    compatibility = std::move(x.compatibility);
  }
  return *this;
}
Renderer::Renderer(Device &d) : device_(d), layout_(d.create_shader_layout()) {}
Renderer::~Renderer() {
  try {
    wait_all();
  } catch (...) {
    device_.wait_idle();
    pending_.clear();
  }
  recycled_work_.clear();
  for (auto &[key, pipeline] : color_copy_pipelines_)
    device_.vk.DestroyPipeline(device_.handle, pipeline, nullptr);
  color_copy_pipelines_.clear();
  for (auto &[key, fb] : framebuffer_cache_)
    if (fb.handle)
      device_.vk.DestroyFramebuffer(device_.handle, fb.handle, nullptr);
  framebuffer_cache_.clear();
  for (auto &[key, pass] : render_pass_cache_)
    if (pass)
      device_.vk.DestroyRenderPass(device_.handle, pass, nullptr);
  render_pass_cache_.clear();
}
void Renderer::require_mutable() const {
  if (recording_ || (!pending_.empty() && !async_resources_))
    throw std::logic_error(
        "Resource mutation requires retired batches; call wait_all first");
}
void Renderer::require_retired() const {
  if (recording_ || !pending_.empty())
    throw std::logic_error(
        "Resource mutation requires retired batches; call wait_all first");
}
bool Renderer::defer_destroy(std::vector<ResourceId> &list, ResourceId id) {
  if (!async_resources_ || (!recording_ && pending_.empty()))
    return false;
  list.push_back(id);
  return true;
}
ResourceId Renderer::create_buffer(VkDeviceSize size, VkBufferUsageFlags usage,
                                   std::span<const std::byte> initial) {
  require_mutable();
  if (initial.size() > size)
    throw std::invalid_argument("Initial buffer data too large");
  auto b =
      device_.create_buffer(size, usage, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (!initial.empty())
    b.write(0, initial);
  return buffers_.insert(BufferResource{std::move(b), usage});
}
void Renderer::write_buffer(ResourceId id, VkDeviceSize offset,
                            std::span<const std::byte> data) {
  require_mutable();
  buffers_.get(id).buffer.write(offset, data);
}
ResourceId Renderer::create_image(const ImageSpec &spec) {
  require_mutable();
  Texture texture;
  texture.image = device_.create_image(spec);
  return textures_.insert(std::move(texture));
}
void Renderer::upload_image(ResourceId id, std::span<const std::byte> data,
                            std::span<const VkBufferImageCopy> regions) {
  require_retired();
  auto &t = textures_.get(id);
  if (data.empty() || regions.empty() ||
      !(t.image.spec.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
      !(t.image.spec.usage & VK_IMAGE_USAGE_SAMPLED_BIT) ||
      t.image.spec.transient)
    throw std::invalid_argument(
        "Texture upload requires nontransient TRANSFER_DST image and data");
  validate_upload(t.image.spec, data.size(), regions);
  auto staging =
      device_.create_buffer(data.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  staging.write(0, data);
  auto cmd = device_.begin_commands();
  VkImageSubresourceRange range{t.image.spec.aspects, 0, t.image.spec.mips, 0,
                                t.image.spec.layers};
  device_.image_barrier(
      cmd, t.image.handle, range, t.layout,
      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      t.layout == VK_IMAGE_LAYOUT_UNDEFINED
          ? VK_PIPELINE_STAGE_2_NONE
          : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
      t.layout == VK_IMAGE_LAYOUT_UNDEFINED
          ? VK_ACCESS_2_NONE
          : VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
      VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
  device_.vk.CmdCopyBufferToImage(cmd, staging.handle, t.image.handle,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  regions.size(), regions.data());
  device_.image_barrier(
      cmd, t.image.handle, range, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
      VK_ACCESS_2_TRANSFER_WRITE_BIT,
      VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
      VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
  device_.submit_and_wait(cmd);
  t.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}
ResourceId Renderer::create_sampler(const VkSamplerCreateInfo &spec) {
  require_mutable();
  return samplers_.insert(Sampler(device_, device_.create_sampler(spec)));
}
ResourceId Renderer::create_pipeline(PipelineSpec spec) {
  if (!active_ || !active_->in_pass_ ||
      spec.render_pass != active_->render_pass() ||
      spec.subpass >= active_->subpass_count_)
    throw std::invalid_argument(
        "Create renderer pipeline against an active batch renderpass");
  const auto &shape = active_->shapes_.at(spec.subpass);
  if (spec.blend.size() != shape.colors || spec.samples != shape.samples)
    throw std::invalid_argument(
        "Pipeline color count/sample count disagrees with subpass");
  if ((spec.depth_test || spec.depth_write) &&
      !(shape.depth_aspects & VK_IMAGE_ASPECT_DEPTH_BIT))
    throw std::invalid_argument(
        "Pipeline depth state requires depth attachment");
  if (spec.stencil_test && !(shape.depth_aspects & VK_IMAGE_ASPECT_STENCIL_BIT))
    throw std::invalid_argument(
        "Pipeline stencil state requires stencil attachment");
  if (spec.layout && spec.layout != layout_.handle)
    throw std::invalid_argument(
        "Renderer pipeline must use native shader ABI layout");
  spec.layout = layout_.handle;
  Pipeline p;
  p.device = &device_;
  p.subpass = spec.subpass;
  p.vs_samplers = sampler_mask(spec.vertex, 1, 4);
  p.ps_samplers = sampler_mask(spec.fragment, 2, 16);
  p.vs_constants = analyze_shader_constants(spec.vertex, 0);
  p.ps_constants = analyze_shader_constants(spec.fragment, 1);
  p.compatibility = active_->compatibility_;
  p.handle = device_.create_pipeline(spec);
  return pipelines_.insert(std::move(p));
}
void Renderer::destroy_buffer(ResourceId id) {
  if (defer_destroy(deferred_buffers_, id))
    return;
  require_retired();
  buffers_.erase(id);
}
void Renderer::destroy_image(ResourceId id) {
  if (defer_destroy(deferred_images_, id))
    return;
  require_retired();
  for (auto it = framebuffer_cache_.begin(); it != framebuffer_cache_.end();) {
    const auto &ids = it->second.image_ids;
    if (std::find(ids.begin(), ids.end(), id) != ids.end()) {
      if (it->second.handle)
        device_.vk.DestroyFramebuffer(device_.handle, it->second.handle,
                                      nullptr);
      it = framebuffer_cache_.erase(it);
    } else {
      ++it;
    }
  }
  textures_.erase(id);
}
void Renderer::destroy_sampler(ResourceId id) {
  if (defer_destroy(deferred_samplers_, id))
    return;
  require_retired();
  samplers_.erase(id);
}
void Renderer::destroy_pipeline(ResourceId id) {
  if (defer_destroy(deferred_pipelines_, id))
    return;
  require_retired();
  pipelines_.erase(id);
}
std::unique_ptr<Batch> Renderer::begin_batch(uint32_t max_draws) {
  if (recording_)
    throw std::logic_error("One recorder per Renderer");
  return std::unique_ptr<Batch>(new Batch(*this, max_draws));
}
void Renderer::wait_all() {
  if (recording_) {
    std::ostringstream msg;
    msg << "Cannot retire while a batch is recording (owner_tid="
        << recording_tid_ << " cur_tid=" << static_cast<long>(gettid())
        << " active=" << static_cast<const void *>(active_)
        << " pending=" << pending_.size() << ")";
    throw std::logic_error(msg.str());
  }
  retire_pending_work();
  auto drain = [](std::vector<ResourceId> &list, auto &&destroy) {
    std::vector<ResourceId> ids;
    ids.swap(list);
    for (auto id : ids)
      destroy(id);
  };
  drain(deferred_images_, [&](ResourceId id) { destroy_image(id); });
  drain(deferred_buffers_, [&](ResourceId id) { destroy_buffer(id); });
  drain(deferred_samplers_, [&](ResourceId id) { destroy_sampler(id); });
  drain(deferred_pipelines_, [&](ResourceId id) { destroy_pipeline(id); });
}
void Renderer::retire_previous_while_recording() {
  if (!async_resources_ || !recording_ || !active_ || pending_.size() > 1)
    throw std::logic_error(
        "Previous-work retirement requires an async recorder and at most one submission");
  // The current command buffer may reference any resource in the deferred
  // queues, even if the previous fence is now complete. Do not drain them.
  retire_pending_work();
}
void Renderer::retire_pending_work() {
  for (auto &work : pending_) {
    check(device_.vk.WaitForFences(device_.handle, 1, &work->fence, VK_TRUE,
                                   UINT64_MAX),
          "vkWaitForFences(batch)");
    completed_sequence_ =
        std::max(completed_sequence_, work->submission_sequence);
  }
  for (auto &work : pending_) {
    work->staging_uploads.clear();
    work->staging_offset = 0;
    work->draws = 0;
    if (recycled_work_.size() < 4)
      recycled_work_.push_back(std::move(work));
  }
  pending_.clear();
}
bool Renderer::submission_complete(uint64_t sequence) {
  if (!sequence || sequence > submitted_sequence_)
    throw std::invalid_argument("Invalid native submission sequence");
  if (sequence <= completed_sequence_)
    return true;
  for (const auto &work : pending_) {
    if (work->submission_sequence != sequence)
      continue;
    VkResult status = device_.vk.WaitForFences(
        device_.handle, 1, &work->fence, VK_TRUE, 0);
    if (status == VK_TIMEOUT)
      return false;
    check(status, "vkWaitForFences(event poll)");
    completed_sequence_ = std::max(completed_sequence_, sequence);
    return true;
  }
  throw std::logic_error("Unretired submission has no pending work");
}
Batch::Batch(Renderer &r, uint32_t maximum)
    : renderer_(&r),
      work_(r.recycled_work_.empty() ? std::make_unique<Work>()
                                     : [&] {
                                         auto w = std::move(
                                             r.recycled_work_.back());
                                         r.recycled_work_.pop_back();
                                         return w;
                                       }()) {
  if (!maximum || maximum > 65536)
    throw std::invalid_argument("Draw batch capacity must be 1..65536");
  auto &d = r.device_;
  work_->device = &d;
  work_->max_draws = maximum;
  work_->draws = 0;
  work_->batch_item_count = 0;
  work_->query_counter_configured = false;
  work_->query_counter_bytes = 0;
  work_->staging_offset = 0;
  work_->vs_set_cache.clear();
  work_->ps_set_cache.clear();
  work_->input_set_cache.clear();
  work_->stride = aligned(
      sizeof(ShaderConstants),
      std::max<VkDeviceSize>(
          16, d.caps.properties.limits.minUniformBufferOffsetAlignment));
  VkDeviceSize needed_constants = work_->stride * maximum * 2;
  if (!work_->constants.handle || work_->constants.size < needed_constants) {
    VkDeviceSize alloc_bytes =
        std::max(needed_constants, work_->constants.size * 2);
    work_->constants = d.create_buffer(alloc_bytes,
                                       VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  }
  if (!work_->constants_pool) {
    std::array<VkDescriptorPoolSize, 2> pool_sizes{{
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2}}};
    VkDescriptorPoolCreateInfo pool{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.maxSets = 1;
    pool.poolSizeCount = pool_sizes.size();
    pool.pPoolSizes = pool_sizes.data();
    check(d.vk.CreateDescriptorPool(d.handle, &pool, nullptr,
                                    &work_->constants_pool),
          "vkCreateDescriptorPool(constants)");
    VkDescriptorSetAllocateInfo alloc{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool = work_->constants_pool;
    alloc.descriptorSetCount = 1;
    alloc.pSetLayouts = &r.layout_.sets[0];
    check(d.vk.AllocateDescriptorSets(d.handle, &alloc, &work_->constants_set),
          "vkAllocateDescriptorSets(constants)");
    work_->bound_constants_handle = VK_NULL_HANDLE;
  }
  if (work_->bound_constants_handle != work_->constants.handle) {
    std::array<VkDescriptorBufferInfo, 2> infos = {
        {{work_->constants.handle, 0, sizeof(ShaderConstants)},
         {work_->constants.handle, 0, sizeof(ShaderConstants)}}};
    std::array<VkWriteDescriptorSet, 2> writes{};
    for (uint32_t i = 0; i < 2; ++i) {
      writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      writes[i].dstSet = work_->constants_set;
      writes[i].dstBinding = i;
      writes[i].descriptorCount = 1;
      writes[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
      writes[i].pBufferInfo = &infos[i];
    }
    d.vk.UpdateDescriptorSets(d.handle, writes.size(), writes.data(), 0,
                              nullptr);
    work_->bound_constants_handle = work_->constants.handle;
  }
  if (!work_->dummy_query_counter.handle) {
    work_->dummy_query_counter = d.create_buffer(
        sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    const uint32_t zero = 0;
    work_->dummy_query_counter.write(0, std::as_bytes(std::span(&zero, 1)));
  }
  // A recycled Work may still refer to a caller's previous borrowed buffer.
  // Restore a valid private dummy before recording, even for legacy batches.
  VkDescriptorBufferInfo dummy_info{work_->dummy_query_counter.handle, 0,
                                    sizeof(uint32_t)};
  VkWriteDescriptorSet dummy_write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  dummy_write.dstSet = work_->constants_set;
  dummy_write.dstBinding = 2;
  dummy_write.descriptorCount = 1;
  dummy_write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  dummy_write.pBufferInfo = &dummy_info;
  d.vk.UpdateDescriptorSets(d.handle, 1, &dummy_write, 0, nullptr);
  if (!work_->batch_ssbo.handle) {
    work_->batch_ssbo = d.create_buffer(
        262144, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  }
  VkDescriptorBufferInfo batch_info{work_->batch_ssbo.handle, 0, 262144};
  VkWriteDescriptorSet batch_write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  batch_write.dstSet = work_->constants_set;
  batch_write.dstBinding = 3;
  batch_write.descriptorCount = 1;
  batch_write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  batch_write.pBufferInfo = &batch_info;
  d.vk.UpdateDescriptorSets(d.handle, 1, &batch_write, 0, nullptr);
  if (!work_->descriptors || work_->pool_capacity < maximum) {
    if (work_->descriptors) {
      d.vk.DestroyDescriptorPool(d.handle, work_->descriptors, nullptr);
      work_->descriptors = VK_NULL_HANDLE;
    }
    uint32_t cap = std::min<uint32_t>(
        65536, std::max(maximum, work_->pool_capacity * 2));
    std::array<VkDescriptorPoolSize, 2> sizes{{
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, cap * 20},
        {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, cap}}};
    VkDescriptorPoolCreateInfo pool{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.maxSets = cap * 3;
    pool.poolSizeCount = sizes.size();
    pool.pPoolSizes = sizes.data();
    check(
        d.vk.CreateDescriptorPool(d.handle, &pool, nullptr, &work_->descriptors),
        "vkCreateDescriptorPool(batch)");
    work_->pool_capacity = cap;
  } else {
    check(d.vk.ResetDescriptorPool(d.handle, work_->descriptors, 0),
          "vkResetDescriptorPool(batch)");
  }
  if (work_->fence) {
    check(d.vk.ResetFences(d.handle, 1, &work_->fence), "vkResetFences(batch)");
  }
  if (work_->command) {
    check(d.vk.ResetCommandBuffer(work_->command, 0),
          "vkResetCommandBuffer(batch)");
    VkCommandBufferBeginInfo begin{
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(d.vk.BeginCommandBuffer(work_->command, &begin),
          "vkBeginCommandBuffer(batch)");
  } else {
    work_->command = d.begin_commands();
  }
  r.recording_ = true;
  r.recording_tid_ = static_cast<long>(gettid());
  r.active_ = this;
}
Batch::~Batch() {
  if (work_) {
    renderer_->recording_ = false;
    renderer_->active_ = nullptr;
  }
}
VkCommandBuffer Batch::command() const {
  if (!work_)
    throw std::logic_error("Batch already submitted");
  return work_->command;
}
void Batch::set_query_counter_buffer(VkBuffer buffer, VkDeviceSize byte_range) {
  if (!work_ || descriptor_bindings_frozen_ || in_pass_ || work_->draws ||
      work_->query_counter_configured)
    throw std::logic_error("Query counter binding must be configured once before any pass");
  auto &d = renderer_->device_;
  if (!buffer || byte_range < sizeof(uint32_t) || byte_range % sizeof(uint32_t) ||
      byte_range > d.caps.properties.limits.maxStorageBufferRange)
    throw std::invalid_argument("Invalid query counter storage buffer/range");
  VkDescriptorBufferInfo info{buffer, 0, byte_range};
  VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  write.dstSet = work_->constants_set;
  write.dstBinding = 2;
  write.descriptorCount = 1;
  write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  write.pBufferInfo = &info;
  d.vk.UpdateDescriptorSets(d.handle, 1, &write, 0, nullptr);
  work_->query_counter_configured = true;
  work_->query_counter_bytes = byte_range;
}
VkImageLayout Batch::layout(ResourceId id) {
  for (auto it = layouts_.rbegin(); it != layouts_.rend(); ++it)
    if (it->first == id)
      return it->second;
  return renderer_->textures_.get(id).layout;
}
void Batch::set_layout(ResourceId id, VkImageLayout next) {
  for (auto &p : layouts_)
    if (p.first == id) {
      p.second = next;
      return;
    }
  layouts_.emplace_back(id, next);
}
void Batch::transition(ResourceId id, VkImageLayout next,
                       VkPipelineStageFlags2 src_stage,
                       VkAccessFlags2 src_access,
                       VkPipelineStageFlags2 dst_stage,
                       VkAccessFlags2 dst_access) {
  if (!work_ || in_pass_)
    throw std::logic_error("Image barrier must be outside a renderpass");
  auto &t = renderer_->textures_.get(id);
  renderer_->device_.image_barrier(
      command(), t.image.handle,
      {t.image.spec.aspects, 0, t.image.spec.mips, 0, t.image.spec.layers},
      layout(id), next, src_stage, src_access, dst_stage, dst_access);
  set_layout(id, next);
}
void Batch::upload_image(ResourceId id, std::span<const std::byte> data,
                         std::span<const VkBufferImageCopy> regions) {
  if (!work_ || in_pass_)
    throw std::logic_error(
        "Batch upload requires an open batch outside renderpass");
  auto &texture = renderer_->textures_.get(id);
  const auto &spec = texture.image.spec;
  if (data.empty() || regions.empty() ||
      !(spec.usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
      !(spec.usage & VK_IMAGE_USAGE_SAMPLED_BIT) || spec.transient)
    throw std::invalid_argument("Batch upload requires nontransient sampled "
                                "TRANSFER_DST image and data");
  validate_upload(spec, data.size(), regions);
  VkImageLayout before = layout(id);
  switch (before) {
  case VK_IMAGE_LAYOUT_UNDEFINED:
  case VK_IMAGE_LAYOUT_GENERAL:
  case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
  case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
  case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
  case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
  case VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL:
  case VK_IMAGE_LAYOUT_ATTACHMENT_OPTIMAL:
    break;
  default:
    throw std::invalid_argument(
        "Batch upload has unsupported tracked color layout");
  }
  // All validation, CPU copying and potential container allocations precede
  // any recorded upload barrier/copy. The caller may release its bytes now.
  auto &device = renderer_->device_;
  VkBuffer staging_handle = VK_NULL_HANDLE;
  std::vector<VkBufferImageCopy> adjusted;
  std::span<const VkBufferImageCopy> copy_regions = regions;
  constexpr VkDeviceSize kMaxArenaUpload = 16 * 1024 * 1024;
  if (data.size() > kMaxArenaUpload) {
    auto staging =
        device.create_buffer(data.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    staging.write(0, data);
    work_->staging_uploads.reserve(work_->staging_uploads.size() + 1);
    work_->staging_uploads.push_back(std::move(staging));
    staging_handle = work_->staging_uploads.back().handle;
  } else {
    VkDeviceSize align = std::max<VkDeviceSize>(
        256, device.caps.properties.limits.optimalBufferCopyOffsetAlignment);
    VkDeviceSize off = aligned(work_->staging_offset, align);
    if (!work_->staging_arena.handle || off > work_->staging_arena.size ||
        data.size() > work_->staging_arena.size - off) {
      VkDeviceSize next_size =
          std::max<VkDeviceSize>({VkDeviceSize(256 * 1024), data.size(),
                                  work_->staging_arena.size * 2});
      auto next_buf =
          device.create_buffer(next_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
      if (work_->staging_arena.handle && work_->staging_offset > 0) {
        work_->staging_uploads.reserve(work_->staging_uploads.size() + 1);
        work_->staging_uploads.push_back(std::move(work_->staging_arena));
      }
      work_->staging_arena = std::move(next_buf);
      off = 0;
    }
    adjusted.assign(regions.begin(), regions.end());
    for (auto &r : adjusted)
      r.bufferOffset += off;
    work_->staging_arena.write(off, data);
    work_->staging_offset = off + data.size();
    staging_handle = work_->staging_arena.handle;
    copy_regions = adjusted;
  }
  layouts_.reserve(layouts_.size() + 1);
  transition(id, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
             before == VK_IMAGE_LAYOUT_UNDEFINED
                 ? VK_PIPELINE_STAGE_2_NONE
                 : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
             before == VK_IMAGE_LAYOUT_UNDEFINED
                 ? VK_ACCESS_2_NONE
                 : VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
             VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
  device.vk.CmdCopyBufferToImage(command(), staging_handle, texture.image.handle,
                                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 copy_regions.size(), copy_regions.data());
  transition(id, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
             VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
             VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
             VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
}
void Batch::begin_pass(const RenderPassPlan &plan,
                       std::span<const ResourceId> ids,
                       std::span<const VkClearValue> clears) {
  begin_pass(plan, ids, clears, false);
}
void Batch::begin_pass(const RenderPassPlan &plan,
                       std::span<const ResourceId> ids,
                       std::span<const VkClearValue> clears,
                       bool final_shader_resolve) {
  if (!work_ || in_pass_)
    throw std::logic_error("Invalid begin_pass state");
  if (plan.attachments.size() != ids.size() ||
      plan.attachment_ids.size() != ids.size() || ids.empty() ||
      plan.subpasses.empty())
    throw std::invalid_argument("Renderpass attachment binding mismatch");
  std::vector<VkImageView> views;
  pass_final_.clear();
  for (size_t i = 0; i < ids.size(); ++i) {
    const auto &t = renderer_->textures_.get(ids[i]);
    const auto &a = plan.attachments[i];
    const auto &s = t.image.spec;
    // Vulkan permits an attachment view larger than the framebuffer/render
    // area. In particular, D3D9 reuses a full-size depth buffer with smaller
    // color targets. Preserve its storage and constrain work to the plan.
    const bool is_fdm = (i == plan.fdm_attachment);
    if ((a.format != s.format &&
         (a.format != s.srgb_format || !t.image.srgb_view)) ||
        a.samples != s.samples ||
        (!is_fdm && (plan.width > s.width || plan.height > s.height)) ||
        s.layers != 1 || s.mips != 1)
      throw std::invalid_argument(
          "Framebuffer image does not match renderpass plan");
    if (a.initialLayout != VK_IMAGE_LAYOUT_UNDEFINED &&
        layout(ids[i]) != a.initialLayout)
      throw std::invalid_argument(
          "Tracked image layout does not match renderpass initialLayout");
    if (s.transient &&
        std::find(plan.transient_attachments.begin(),
                  plan.transient_attachments.end(),
                  plan.attachment_ids[i]) == plan.transient_attachments.end())
      throw std::invalid_argument(
          "Transient image content escapes renderpass lifetime");
    if ((a.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ||
         a.stencilLoadOp == VK_ATTACHMENT_LOAD_OP_CLEAR) &&
        clears.size() <= i)
      throw std::invalid_argument("Missing attachment clear value");
    if (std::find(ids.begin(), ids.begin() + i, ids[i]) != ids.begin() + i)
      throw std::invalid_argument(
          "Aliased framebuffer slots unsupported by frontend");
    views.push_back(a.format == s.format ? t.image.view : t.image.srgb_view);
    pass_final_.emplace_back(ids[i], a.finalLayout);
  }
  auto &d = renderer_->device_;
  if (final_shader_resolve &&
      std::find(d.caps.extensions.begin(), d.caps.extensions.end(),
                VK_QCOM_RENDER_PASS_SHADER_RESOLVE_EXTENSION_NAME) ==
          d.caps.extensions.end())
    throw std::invalid_argument("QCOM shader resolve is unavailable");
  std::string rp_key = render_pass_key(plan);
  append_pod(rp_key, final_shader_resolve);
  append_pod(rp_key, plan.fdm_attachment);
  VkRenderPass pass = VK_NULL_HANDLE;
  if (auto it = renderer_->render_pass_cache_.find(rp_key);
      it != renderer_->render_pass_cache_.end()) {
    pass = it->second;
  } else {
    check(create_render_pass(d.handle, d.vk.CreateRenderPass2, plan, &pass,
                             final_shader_resolve),
          "vkCreateRenderPass2(batch)");
    try {
      renderer_->render_pass_cache_.emplace(std::move(rp_key), pass);
    } catch (...) {
      d.vk.DestroyRenderPass(d.handle, pass, nullptr);
      throw;
    }
  }
  std::string fb_key = framebuffer_key(pass, plan.width, plan.height, views);
  VkFramebuffer fb = VK_NULL_HANDLE;
  if (auto it = renderer_->framebuffer_cache_.find(fb_key);
      it != renderer_->framebuffer_cache_.end()) {
    fb = it->second.handle;
  } else {
    VkFramebufferCreateInfo framebuffer{
        VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    framebuffer.renderPass = pass;
    framebuffer.attachmentCount = views.size();
    framebuffer.pAttachments = views.data();
    framebuffer.width = plan.width;
    framebuffer.height = plan.height;
    framebuffer.layers = 1;
    check(d.vk.CreateFramebuffer(d.handle, &framebuffer, nullptr, &fb),
          "vkCreateFramebuffer(batch)");
    try {
      renderer_->framebuffer_cache_.emplace(
          std::move(fb_key),
          Renderer::CachedFramebuffer{
              fb, std::vector<ResourceId>(ids.begin(), ids.end())});
    } catch (...) {
      d.vk.DestroyFramebuffer(d.handle, fb, nullptr);
      throw;
    }
  }
  VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  begin.renderPass = pass;
  begin.framebuffer = fb;
  begin.renderArea = {{0, 0}, {plan.width, plan.height}};
  begin.clearValueCount = clears.size();
  begin.pClearValues = clears.data();
  compatibility_ = compatibility(plan);
  compatibility_.push_back(final_shader_resolve ? 1u : 0u);
  shapes_.clear();
  for (const auto &sub : plan.subpasses) {
    SubpassShape shape;
    for (auto input : sub.inputs)
      shape.inputs.push_back(ids[input.attachment]);
    if (sub.multisampled_to_single &&
        !renderer_->device_.caps.multisampled_to_single)
      throw std::invalid_argument(
          "Native multisampled-to-single feature unavailable");
    shape.colors = sub.colors.size();
    bool have_samples = false;
    auto use = [&](uint32_t index) {
      if (index == VK_ATTACHMENT_UNUSED)
        return;
      if (index >= plan.attachments.size())
        throw std::invalid_argument("Invalid subpass attachment index");
      auto samples = plan.attachments[index].samples;
      if (sub.multisampled_to_single) {
        if (samples != VK_SAMPLE_COUNT_1_BIT &&
            samples != *sub.multisampled_to_single)
          throw std::invalid_argument("Invalid multisampled-to-single shape");
        if (samples == VK_SAMPLE_COUNT_1_BIT &&
            !renderer_->textures_.get(ids[index])
                 .image.spec.multisampled_to_single)
          throw std::invalid_argument(
              "Single-sample image lacks render-to-single flag");
        shape.samples = *sub.multisampled_to_single;
        have_samples = true;
        return;
      }
      if (have_samples && shape.samples != samples)
        throw std::invalid_argument("Mixed raster samples in native subpass");
      shape.samples = samples;
      have_samples = true;
    };
    for (auto ref : sub.colors)
      use(ref.attachment);
    if (sub.depth && sub.depth->attachment != VK_ATTACHMENT_UNUSED) {
      use(sub.depth->attachment);
      shape.depth_aspects = renderer_->textures_.get(ids[sub.depth->attachment])
                                .image.spec.aspects;
    }
    shapes_.push_back(shape);
  }
  VkSubpassBeginInfo sub{VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO};
  sub.contents = VK_SUBPASS_CONTENTS_INLINE;
  d.vk.CmdBeginRenderPass2(command(), &begin, &sub);
  pass_ = pass;
  subpass_ = 0;
  subpass_count_ = plan.subpasses.size();
  pass_width_ = plan.width;
  pass_height_ = plan.height;
  in_pass_ = true;
  descriptor_bindings_frozen_ = true;
  reset_bound_state();
}
void Batch::reset_bound_state() {
  bound_pipeline_ = VK_NULL_HANDLE;
  bound_set1_ = VK_NULL_HANDLE;
  bound_set2_ = VK_NULL_HANDLE;
  has_viewport_ = false;
  has_scissor_ = false;
  has_blend_ = false;
  has_stencil_ = false;
  has_correction_ = false;
}
void Batch::next_subpass() {
  if (!work_ || !in_pass_ || subpass_ + 1 >= subpass_count_)
    throw std::logic_error("No next subpass");
  VkSubpassBeginInfo begin{VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO};
  begin.contents = VK_SUBPASS_CONTENTS_INLINE;
  VkSubpassEndInfo end{VK_STRUCTURE_TYPE_SUBPASS_END_INFO};
  renderer_->device_.vk.CmdNextSubpass2(command(), &begin, &end);
  ++subpass_;
  reset_bound_state();
}
void Batch::copy_color_input(ResourceId source) {
  if (!work_ || !in_pass_)
    throw std::logic_error("Color input copy requires an active subpass");
  const auto &shape = shapes_.at(subpass_);
  const auto &image = renderer_->textures_.get(source).image;
  if (shape.inputs != std::vector<ResourceId>{source} ||
      (shape.colors != 1 && shape.colors != 2) ||
      shape.depth_aspects || shape.samples != VK_SAMPLE_COUNT_1_BIT ||
      !(image.spec.usage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) ||
      (image.spec.format != VK_FORMAT_R8G8B8A8_UNORM &&
       image.spec.format != VK_FORMAT_B8G8R8A8_UNORM))
    throw std::invalid_argument("Unsupported full color input copy");
  auto &r = *renderer_;
  auto &d = r.device_;
  std::string key;
  for (auto value : compatibility_)
    append_pod(key, value);
  append_pod(key, subpass_);
  VkPipeline pipeline;
  if (auto found = r.color_copy_pipelines_.find(key);
      found != r.color_copy_pipelines_.end()) {
    pipeline = found->second;
  } else {
    PipelineSpec spec;
    spec.render_pass = pass_;
    spec.subpass = subpass_;
    spec.layout = r.layout_.handle;
    spec.vertex = mgr_attachment_copy_vert;
    spec.fragment = shape.colors == 2 ? std::span<const uint32_t>(mgr_attachment_copy_dual_frag)
                                     : std::span<const uint32_t>(mgr_attachment_copy_frag);
    VkPipelineColorBlendAttachmentState blend{};
    blend.colorWriteMask = 15;
    spec.blend.assign(shape.colors, blend);
    pipeline = d.create_pipeline(spec);
    try {
      r.color_copy_pipelines_.emplace(std::move(key), pipeline);
    } catch (...) {
      d.vk.DestroyPipeline(d.handle, pipeline, nullptr);
      throw;
    }
  }
  VkDescriptorSet set;
  if (auto found = work_->input_set_cache.find(source);
      found != work_->input_set_cache.end()) {
    set = found->second;
  } else {
    VkDescriptorSetAllocateInfo alloc{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool = work_->descriptors;
    alloc.descriptorSetCount = 1;
    alloc.pSetLayouts = &r.layout_.sets[3];
    check(d.vk.AllocateDescriptorSets(d.handle, &alloc, &set),
          "vkAllocateDescriptorSets(color input)");
    work_->input_set_cache.emplace(source, set);
    VkDescriptorImageInfo input{VK_NULL_HANDLE, image.view,
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = set;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
    write.pImageInfo = &input;
    d.vk.UpdateDescriptorSets(d.handle, 1, &write, 0, nullptr);
  }
  VkViewport viewport{0, 0, float(pass_width_), float(pass_height_), 0, 1};
  VkRect2D scissor{{0, 0}, {pass_width_, pass_height_}};
  d.vk.CmdBindPipeline(command(), VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
  d.vk.CmdBindDescriptorSets(command(), VK_PIPELINE_BIND_POINT_GRAPHICS,
                             r.layout_.handle, 3, 1, &set, 0, nullptr);
  d.vk.CmdSetViewport(command(), 0, 1, &viewport);
  d.vk.CmdSetScissor(command(), 0, 1, &scissor);
  d.vk.CmdDraw(command(), 3, 1, 0, 0);
  reset_bound_state();
}
void Batch::end_pass() {
  if (!work_ || !in_pass_ || subpass_ + 1 != subpass_count_)
    throw std::logic_error("Renderpass subpasses not complete");
  VkSubpassEndInfo end{VK_STRUCTURE_TYPE_SUBPASS_END_INFO};
  renderer_->device_.vk.CmdEndRenderPass2(command(), &end);
  in_pass_ = false;
  for (auto p : pass_final_)
    set_layout(p.first, p.second);
  pass_final_.clear();
  pass_ = VK_NULL_HANDLE;
}
void Batch::draw(const Draw &d) {
  draw_impl(d, d.streams, &d, nullptr, {}, nullptr, {}, {});
}
uint32_t Batch::push_batch_item(std::span<const std::byte> item_bytes) {
  uint32_t idx = work_->batch_item_count++;
  work_->batch_ssbo.write(VkDeviceSize(idx) * item_bytes.size(), item_bytes);
  return idx;
}
void Batch::draw_packed(const DrawState &d,
                        std::span<const VertexStream> streams,
                        const ConstantUsage &vs_usage,
                        std::span<const std::byte> packed_vs,
                        const ConstantUsage &ps_usage,
                        std::span<const std::byte> packed_ps,
                        std::span<const ConstantOverride> vs_overrides) {
  draw_impl(d, streams, nullptr, &vs_usage, packed_vs, &ps_usage, packed_ps,
            vs_overrides);
}
void Batch::draw_impl(const DrawState &draw,
                      std::span<const VertexStream> streams,
                      const Draw *full_draw, const ConstantUsage *vs_usage,
                      std::span<const std::byte> packed_vs,
                      const ConstantUsage *ps_usage,
                      std::span<const std::byte> packed_ps,
                      std::span<const ConstantOverride> vs_overrides) {
  if (!work_ || !in_pass_)
    throw std::logic_error("Draw outside renderpass");
  if (work_->draws >= work_->max_draws)
    throw std::length_error("Batch descriptor capacity exceeded");
  if (draw.query_counter_slot != UINT32_MAX &&
      (!work_->query_counter_configured ||
       uint64_t(draw.query_counter_slot) >= work_->query_counter_bytes / sizeof(uint32_t)))
    throw std::invalid_argument("Query counter slot requires configured in-range storage");
  auto &r = *renderer_;
  auto &d = r.device_;
  auto &p = r.pipelines_.get(draw.pipeline);
  if (p.subpass != subpass_ || p.compatibility != compatibility_)
    throw std::invalid_argument(
        "Pipeline subpass/renderpass compatibility mismatch");
  if (!draw.count || !draw.instances)
    throw std::invalid_argument("Empty draw");
  if (!std::isfinite(draw.viewport.x) || !std::isfinite(draw.viewport.y) ||
      !std::isfinite(draw.viewport.width) ||
      !std::isfinite(draw.viewport.height) ||
      !std::isfinite(draw.viewport.minDepth) ||
      !std::isfinite(draw.viewport.maxDepth) || draw.viewport.width <= 0 ||
      draw.viewport.height == 0 || draw.viewport.minDepth < 0 ||
      draw.viewport.minDepth > 1 || draw.viewport.maxDepth < 0 ||
      draw.viewport.maxDepth > 1)
    throw std::invalid_argument("Invalid viewport");
  if (draw.scissor.offset.x < 0 || draw.scissor.offset.y < 0 ||
      uint64_t(draw.scissor.offset.x) + draw.scissor.extent.width > INT32_MAX ||
      uint64_t(draw.scissor.offset.y) + draw.scissor.extent.height > INT32_MAX)
    throw std::invalid_argument("Invalid scissor bounds");
  if (!full_draw) {
    if (!vs_usage || packed_vs.size() != vs_usage->total_bytes ||
        !ps_usage || packed_ps.size() != ps_usage->total_bytes)
      throw std::invalid_argument("Packed constant size mismatch");
    for (const auto &ov : vs_overrides)
      if (ov.index >= 256)
        throw std::invalid_argument("Constant override index out of range");
  }
  SamplerKey4 vs_key;
  vs_key.mask = p.vs_samplers;
  SamplerKey16 ps_key;
  ps_key.mask = p.ps_samplers;
  // Resolve all IDs and descriptor requirements before recording commands.
  for (uint32_t stage = 0; stage < 2; ++stage) {
    uint32_t required = stage ? p.ps_samplers : p.vs_samplers;
    uint32_t m = required;
    while (m) {
      uint32_t i = static_cast<uint32_t>(std::countr_zero(m));
      m &= m - 1;
      auto binding =
          stage ? draw.fragment_textures[i] : draw.vertex_textures[i];
      if (!binding.image || !binding.sampler)
        throw std::invalid_argument(
            "Shader-required texture/sampler is unbound");
      const auto &t = r.textures_.get(binding.image);
      const auto &sampler = r.samplers_.get(binding.sampler);
      if (!(t.image.spec.usage & VK_IMAGE_USAGE_SAMPLED_BIT) ||
          t.image.spec.transient ||
          layout(binding.image) != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        std::ostringstream error;
        error << "Sampled texture usage/layout mismatch stage=" << stage
              << " slot=" << i << " image=" << binding.image
              << " usage=" << t.image.spec.usage
              << " layout=" << layout(binding.image)
              << " transient=" << t.image.spec.transient
              << " extent=" << t.image.spec.width << 'x' << t.image.spec.height
              << " format=" << t.image.spec.format
              << " samples=" << t.image.spec.samples;
        throw std::invalid_argument(error.str());
      }
      if (std::any_of(pass_final_.begin(), pass_final_.end(),
                      [&](auto x) { return x.first == binding.image; }))
        throw std::invalid_argument("Texture sampling an active attachment is "
                                    "unsupported; split renderpass");
      VkImageView selected =
          t.image.sampled_view ? t.image.sampled_view : t.image.view;
      if (binding.srgb) {
        selected = t.image.srgb_sampled_view ? t.image.srgb_sampled_view
                                             : t.image.srgb_view;
        if (!selected)
          throw std::invalid_argument("sRGB sampled view absent");
      }
      if (stage == 0) {
        vs_key.samplers[i] = sampler.handle;
        vs_key.views[i] = selected;
      } else {
        ps_key.samplers[i] = sampler.handle;
        ps_key.views[i] = selected;
      }
    }
  }
  for (const auto &stream : streams) {
    const auto &resource = r.buffers_.get(stream.buffer);
    const auto &b = resource.buffer;
    if (!(resource.usage & VK_BUFFER_USAGE_VERTEX_BUFFER_BIT))
      throw std::invalid_argument("Not a vertex buffer");
    if (stream.offset >= b.size)
      throw std::invalid_argument("Vertex buffer offset out of bounds");
  }
  if (draw.index_buffer) {
    const auto &resource = r.buffers_.get(*draw.index_buffer);
    const auto &b = resource.buffer;
    if (!(resource.usage & VK_BUFFER_USAGE_INDEX_BUFFER_BIT))
      throw std::invalid_argument("Not an index buffer");
    uint32_t bytes = draw.index_type == VK_INDEX_TYPE_UINT16   ? 2
                     : draw.index_type == VK_INDEX_TYPE_UINT32 ? 4
                                                               : 0;
    if (!bytes || draw.index_offset % bytes || draw.index_offset > b.size ||
        uint64_t(draw.first + uint64_t(draw.count)) * bytes >
            b.size - draw.index_offset)
      throw std::invalid_argument("Index buffer range invalid");
  }
  VkDescriptorSet desired_set1 = VK_NULL_HANDLE;
  VkDescriptorSet desired_set2 = VK_NULL_HANDLE;
  std::array<VkDescriptorImageInfo, 20> images{};
  std::array<VkWriteDescriptorSet, 20> writes{};
  uint32_t write_count = 0;
  if (vs_key.mask) {
    for (const auto &[k, set] : work_->vs_set_cache)
      if (k == vs_key) {
        desired_set1 = set;
        break;
      }
    if (!desired_set1) {
      VkDescriptorSetAllocateInfo alloc{
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      alloc.descriptorPool = work_->descriptors;
      alloc.descriptorSetCount = 1;
      alloc.pSetLayouts = &r.layout_.sets[1];
      check(d.vk.AllocateDescriptorSets(d.handle, &alloc, &desired_set1),
            "vkAllocateDescriptorSets(vs samplers)");
      work_->vs_set_cache.emplace_back(vs_key, desired_set1);
      uint32_t m = vs_key.mask;
      while (m) {
        uint32_t i = static_cast<uint32_t>(std::countr_zero(m));
        m &= m - 1;
        images[i] = {vs_key.samplers[i], vs_key.views[i],
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = desired_set1;
        w.dstBinding = i;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &images[i];
        writes[write_count++] = w;
      }
    }
  }
  if (ps_key.mask) {
    if (auto it = work_->ps_set_cache.find(ps_key);
        it != work_->ps_set_cache.end()) {
      desired_set2 = it->second;
    } else {
      VkDescriptorSetAllocateInfo alloc{
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      alloc.descriptorPool = work_->descriptors;
      alloc.descriptorSetCount = 1;
      alloc.pSetLayouts = &r.layout_.sets[2];
      check(d.vk.AllocateDescriptorSets(d.handle, &alloc, &desired_set2),
            "vkAllocateDescriptorSets(ps samplers)");
      work_->ps_set_cache.emplace(ps_key, desired_set2);
      uint32_t m = ps_key.mask;
      while (m) {
        uint32_t i = static_cast<uint32_t>(std::countr_zero(m));
        m &= m - 1;
        images[4 + i] = {ps_key.samplers[i], ps_key.views[i],
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = desired_set2;
        w.dstBinding = i;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &images[4 + i];
        writes[write_count++] = w;
      }
    }
  }
  if (write_count)
    d.vk.UpdateDescriptorSets(d.handle, write_count, writes.data(), 0, nullptr);
  VkDeviceSize base = work_->stride * work_->draws * 2;
  if (!work_->constants.mapped ||
      base + 2 * work_->stride > work_->constants.size)
    throw std::out_of_range("Constants buffer write");
  auto *mapped = static_cast<std::byte *>(work_->constants.mapped);
  if (full_draw) {
    const auto *vs_src =
        reinterpret_cast<const std::byte *>(&full_draw->vertex_constants);
    for (const auto &s : p.vs_constants.spans)
      std::memcpy(mapped + base + s.offset, vs_src + s.offset, s.size);
    const auto *ps_src =
        reinterpret_cast<const std::byte *>(&full_draw->fragment_constants);
    for (const auto &s : p.ps_constants.spans)
      std::memcpy(mapped + base + work_->stride + s.offset, ps_src + s.offset,
                  s.size);
  } else {
    size_t vs_cursor = 0;
    for (const auto &s : vs_usage->spans) {
      std::memcpy(mapped + base + s.offset, packed_vs.data() + vs_cursor,
                  s.size);
      vs_cursor += s.size;
    }
    for (const auto &ov : vs_overrides)
      std::memcpy(mapped + base + ov.index * 16, ov.bits.data(), 16);
    size_t ps_cursor = 0;
    for (const auto &s : ps_usage->spans) {
      std::memcpy(mapped + base + work_->stride + s.offset,
                  packed_ps.data() + ps_cursor, s.size);
      ps_cursor += s.size;
    }
  }
  if (!(work_->constants.properties & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
    VkDeviceSize atom = d.caps.properties.limits.nonCoherentAtomSize;
    VkDeviceSize first = (base / atom) * atom;
    VkDeviceSize end = std::min(
        work_->constants.allocation_size,
        ((base + 2 * work_->stride + atom - 1) / atom) * atom);
    VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    range.memory = work_->constants.memory;
    range.offset = first;
    range.size = end - first;
    check(d.vk.FlushMappedMemoryRanges(d.handle, 1, &range),
          "vkFlushMappedMemoryRanges(constants)");
  }
  VkCommandBuffer cmd = command();
  if (p.handle != bound_pipeline_) {
    d.vk.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p.handle);
    bound_pipeline_ = p.handle;
  }
  std::array<uint32_t, 2> dyn_offsets{uint32_t(base),
                                      uint32_t(base + work_->stride)};
  bool bind_s1 = desired_set1 && desired_set1 != bound_set1_;
  bool bind_s2 = desired_set2 && desired_set2 != bound_set2_;
  if (bind_s1 && bind_s2) {
    std::array<VkDescriptorSet, 3> bind_sets{work_->constants_set, desired_set1,
                                             desired_set2};
    d.vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                               r.layout_.handle, 0, bind_sets.size(),
                               bind_sets.data(), dyn_offsets.size(),
                               dyn_offsets.data());
    bound_set1_ = desired_set1;
    bound_set2_ = desired_set2;
  } else if (bind_s1) {
    std::array<VkDescriptorSet, 2> bind_sets{work_->constants_set,
                                             desired_set1};
    d.vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                               r.layout_.handle, 0, bind_sets.size(),
                               bind_sets.data(), dyn_offsets.size(),
                               dyn_offsets.data());
    bound_set1_ = desired_set1;
  } else {
    d.vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                               r.layout_.handle, 0, 1, &work_->constants_set,
                               dyn_offsets.size(), dyn_offsets.data());
    if (bind_s2) {
      d.vk.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                 r.layout_.handle, 2, 1, &desired_set2, 0,
                                 nullptr);
      bound_set2_ = desired_set2;
    }
  }
  if (!has_correction_ || bound_correction_ != draw.correction) {
    d.vk.CmdPushConstants(cmd, r.layout_.handle,
                          VK_SHADER_STAGE_VERTEX_BIT |
                              VK_SHADER_STAGE_FRAGMENT_BIT,
                          0, sizeof(draw.correction), draw.correction.data());
    bound_correction_ = draw.correction;
    has_correction_ = true;
  }
  if (bound_query_counter_slot_ != draw.query_counter_slot) {
    d.vk.CmdPushConstants(cmd, r.layout_.handle,
                          VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                          32, sizeof(draw.query_counter_slot), &draw.query_counter_slot);
    bound_query_counter_slot_ = draw.query_counter_slot;
  }
  if (!has_viewport_ ||
      std::memcmp(&bound_viewport_, &draw.viewport, sizeof(VkViewport)) != 0) {
    d.vk.CmdSetViewport(cmd, 0, 1, &draw.viewport);
    bound_viewport_ = draw.viewport;
    has_viewport_ = true;
  }
  if (!has_scissor_ ||
      std::memcmp(&bound_scissor_, &draw.scissor, sizeof(VkRect2D)) != 0) {
    d.vk.CmdSetScissor(cmd, 0, 1, &draw.scissor);
    bound_scissor_ = draw.scissor;
    has_scissor_ = true;
  }
  if (!has_blend_ || bound_blend_ != draw.blend_constants) {
    d.vk.CmdSetBlendConstants(cmd, draw.blend_constants.data());
    bound_blend_ = draw.blend_constants;
    has_blend_ = true;
  }
  if (!has_stencil_ || bound_stencil_ != draw.stencil_reference) {
    d.vk.CmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK,
                                draw.stencil_reference);
    bound_stencil_ = draw.stencil_reference;
    has_stencil_ = true;
  }
  for (const auto &stream : streams) {
    VkBuffer b = r.buffers_.get(stream.buffer).buffer.handle;
    d.vk.CmdBindVertexBuffers(cmd, stream.binding, 1, &b, &stream.offset);
  }
  if (draw.index_buffer) {
    d.vk.CmdBindIndexBuffer(cmd,
                            r.buffers_.get(*draw.index_buffer).buffer.handle,
                            draw.index_offset, draw.index_type);
    d.vk.CmdDrawIndexed(cmd, draw.count, draw.instances, draw.first,
                        draw.base_vertex, draw.first_instance);
  } else
    d.vk.CmdDraw(cmd, draw.count, draw.instances, draw.first,
                 draw.first_instance);
  ++work_->draws;
}
uint64_t Batch::submit() {
  if (!work_ || in_pass_)
    throw std::logic_error(
        "Cannot submit an incomplete/already submitted batch");
  auto &r = *renderer_;
  auto &d = r.device_;
  if (r.submitted_sequence_ == UINT64_MAX)
    throw std::overflow_error("Native submission sequence exhausted");
  check(d.vk.EndCommandBuffer(command()), "vkEndCommandBuffer(batch)");
  if (!work_->fence) {
    VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    check(d.vk.CreateFence(d.handle, &fence, nullptr, &work_->fence),
          "vkCreateFence(batch)");
  }
  r.pending_.push_back(
      nullptr); // Any allocation failure happens before submission.
  VkCommandBufferSubmitInfo cmd{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
  cmd.commandBuffer = command();
  VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
  submit.commandBufferInfoCount = 1;
  submit.pCommandBufferInfos = &cmd;
  try {
    d.submit(std::span(&submit, 1), work_->fence);
  } catch (...) {
    r.pending_.pop_back();
    throw;
  }
  for (auto [id, next] : layouts_)
    r.textures_.get(id).layout = next;
  const uint64_t sequence = ++r.submitted_sequence_;
  work_->submission_sequence = sequence;
  r.pending_.back() = std::move(work_);
  r.recording_ = false;
  r.active_ = nullptr;
  return sequence;
}
} // namespace mgr::vulkan
