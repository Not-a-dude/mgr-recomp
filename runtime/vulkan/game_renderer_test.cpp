// Synthetic COM-packet -> real native renderer test. No game files or window.
#include "game_renderer.h"
#include "renderer.h"
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <sys/mman.h>
#include <unistd.h>
#include <thread>
using namespace mgr::vulkan;
namespace {
std::vector<std::byte> read_file(const std::string &path) {
  std::ifstream f(path, std::ios::binary | std::ios::ate);
  auto n = f.tellg();
  if (n < 0)
    throw std::runtime_error("Fixture absent " + path);
  std::vector<std::byte> b(n);
  f.seekg(0);
  f.read(reinterpret_cast<char *>(b.data()), n);
  if (!f)
    throw std::runtime_error("Fixture read");
  return b;
}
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
// Forward every command to the real Vulkan driver while checking query scope.
// Counting actual render-pass calls detects an accidental query-induced split.
struct QuerySpy {
  Device &device;
  PFN_vkCmdBeginRenderPass2 real_begin_pass;
  PFN_vkCmdEndRenderPass2 real_end_pass;
  PFN_vkCmdNextSubpass2 real_next_subpass;
  PFN_vkCmdBeginQuery real_begin_query;
  PFN_vkCmdEndQuery real_end_query;
  PFN_vkCmdResetQueryPool real_reset;
  PFN_vkCmdBlitImage real_blit;
  PFN_vkCmdCopyImage real_copy;
  PFN_vkCmdResolveImage real_resolve;
  PFN_vkCreateImage real_create_image;
  PFN_vkCmdDraw real_draw;
  PFN_vkCmdDrawIndexed real_draw_indexed;
  PFN_vkCreateQueryPool real_create_query_pool;
  PFN_vkDestroyQueryPool real_destroy_query_pool;
  PFN_vkGetQueryPoolResults real_query_results;
  PFN_vkCreateRenderPass2 real_create_render_pass;
  struct PassDescription {
    std::vector<VkAttachmentDescription2> attachments;
    std::vector<VkSubpassDependency2> dependencies;
    bool final_shader_resolve = false;
  };
  std::map<VkRenderPass, PassDescription> pass_descriptions;
  std::vector<PassDescription> begun_passes;
  bool in_pass = false, active = false;
  uint32_t passes = 0, begins = 0, ends = 0;
  uint32_t subpass_changes = 0;
  uint32_t shader_resolve_passes = 0;
  uint32_t image_allocations = 0;
  uint32_t draws = 0, indexed_draws = 0;
  uint32_t timestamp_pools = 0;
  uint32_t occlusion_pools = 0, occlusion_resets = 0, occlusion_destroys = 0;
  std::map<VkQueryPool, VkQueryType> pool_types;
  std::map<VkQueryPool, std::set<uint32_t>> ended_indices;
  std::vector<VkQueryPool> occlusion_history;
  std::vector<uint32_t> indexed_counts;
  VkQueryPool active_pool = VK_NULL_HANDLE;
  uint32_t active_index = 0;
  std::map<VkQueryPool, uint32_t> next_index;
  std::map<VkQueryPool, uint32_t> reset_capacity;
  uint32_t reset_slots = 0;
  uint32_t blits = 0, resolves = 0;
  static inline QuerySpy *current = nullptr;
  static VKAPI_ATTR VkResult VKAPI_CALL create_render_pass(
      VkDevice device, const VkRenderPassCreateInfo2 *info,
      const VkAllocationCallbacks *allocator, VkRenderPass *pass) {
    auto &s = *current;
    const auto result = s.real_create_render_pass(device, info, allocator, pass);
    if (result == VK_SUCCESS) {
      PassDescription description;
      for (uint32_t subpass = 0; subpass < info->subpassCount; ++subpass) {
        if (info->pSubpasses[subpass].flags & VK_SUBPASS_DESCRIPTION_SHADER_RESOLVE_BIT_QCOM) {
          if (subpass + 1 != info->subpassCount)
            throw std::runtime_error("Shader resolve must be final");
          description.final_shader_resolve = true;
        }
      }
      if (info->attachmentCount)
        description.attachments.assign(info->pAttachments,
                                       info->pAttachments + info->attachmentCount);
      if (info->dependencyCount)
        description.dependencies.assign(info->pDependencies,
                                        info->pDependencies + info->dependencyCount);
      s.pass_descriptions[*pass] = std::move(description);
    }
    return result;
  }
  static VKAPI_ATTR VkResult VKAPI_CALL create_query_pool(
      VkDevice device, const VkQueryPoolCreateInfo *info,
      const VkAllocationCallbacks *allocator, VkQueryPool *pool) {
    auto &s = *current;
    VkResult result = s.real_create_query_pool(device, info, allocator, pool);
    if (result == VK_SUCCESS) {
      s.pool_types[*pool] = info->queryType;
      if (info->queryType == VK_QUERY_TYPE_TIMESTAMP)
        ++s.timestamp_pools;
      if (info->queryType == VK_QUERY_TYPE_OCCLUSION) {
        ++s.occlusion_pools;
        s.occlusion_history.push_back(*pool);
      }
    }
    return result;
  }
  static VKAPI_ATTR void VKAPI_CALL destroy_query_pool(
      VkDevice device, VkQueryPool pool, const VkAllocationCallbacks *allocator) {
    auto &s = *current;
    if (!s.pool_types.contains(pool))
      throw std::runtime_error("Query spy: unknown or duplicate pool destruction");
    if (s.pool_types.at(pool) == VK_QUERY_TYPE_OCCLUSION)
      ++s.occlusion_destroys;
    s.pool_types.erase(pool);
    s.next_index.erase(pool);
    s.reset_capacity.erase(pool);
    s.ended_indices.erase(pool);
    s.real_destroy_query_pool(device, pool, allocator);
  }
  static VKAPI_ATTR VkResult VKAPI_CALL query_results(
      VkDevice device, VkQueryPool pool, uint32_t first, uint32_t count,
      size_t bytes, void *data, VkDeviceSize stride, VkQueryResultFlags flags) {
    auto &s = *current;
    if (!s.pool_types.contains(pool))
      throw std::runtime_error("Query spy: result from destroyed pool");
    if (s.pool_types.at(pool) == VK_QUERY_TYPE_OCCLUSION) {
      if (!count || uint64_t(first) + count > s.reset_capacity.at(pool))
        throw std::runtime_error("Query spy: result range exceeds reset pool");
      for (uint32_t index = first; index < first + count; ++index)
        if (!s.ended_indices[pool].contains(index))
          throw std::runtime_error("Query spy: result read includes unissued slot");
    }
    return s.real_query_results(device, pool, first, count, bytes, data, stride, flags);
  }
  static VKAPI_ATTR void VKAPI_CALL draw(
      VkCommandBuffer command, uint32_t vertices, uint32_t instances,
      uint32_t first_vertex, uint32_t first_instance) {
    auto &s = *current;
    ++s.draws;
    s.real_draw(command, vertices, instances, first_vertex, first_instance);
  }
  static VKAPI_ATTR void VKAPI_CALL draw_indexed(
      VkCommandBuffer command, uint32_t indices, uint32_t instances,
      uint32_t first_index, int32_t vertex_offset, uint32_t first_instance) {
    auto &s = *current;
    ++s.indexed_draws;
    s.indexed_counts.push_back(indices);
    s.real_draw_indexed(command, indices, instances, first_index, vertex_offset,
                        first_instance);
  }
  static VKAPI_ATTR VkResult VKAPI_CALL create_image(
      VkDevice device, const VkImageCreateInfo *info,
      const VkAllocationCallbacks *allocator, VkImage *image) {
    auto &s = *current;
    VkResult result = s.real_create_image(device, info, allocator, image);
    if (result == VK_SUCCESS)
      ++s.image_allocations;
    return result;
  }
  static VKAPI_ATTR void VKAPI_CALL blit(
      VkCommandBuffer command, VkImage source, VkImageLayout source_layout,
      VkImage destination, VkImageLayout destination_layout, uint32_t count,
      const VkImageBlit *regions, VkFilter filter) {
    auto &s = *current;
    ++s.blits;
    s.real_blit(command, source, source_layout, destination, destination_layout,
                count, regions, filter);
  }
  static VKAPI_ATTR void VKAPI_CALL copy(
      VkCommandBuffer command, VkImage source, VkImageLayout source_layout,
      VkImage destination, VkImageLayout destination_layout, uint32_t count,
      const VkImageCopy *regions) {
    auto &s = *current;
    ++s.blits;
    s.real_copy(command, source, source_layout, destination, destination_layout,
                count, regions);
  }
  static VKAPI_ATTR void VKAPI_CALL resolve(
      VkCommandBuffer command, VkImage source, VkImageLayout source_layout,
      VkImage destination, VkImageLayout destination_layout, uint32_t count,
      const VkImageResolve *regions) {
    auto &s = *current;
    ++s.resolves;
    s.real_resolve(command, source, source_layout, destination,
                   destination_layout, count, regions);
  }
  static VKAPI_ATTR void VKAPI_CALL
  begin_pass(VkCommandBuffer command, const VkRenderPassBeginInfo *info,
             const VkSubpassBeginInfo *subpass) {
    auto &s = *current;
    if (s.in_pass || s.active)
      throw std::runtime_error("Query spy: nested render pass");
    s.real_begin_pass(command, info, subpass);
    s.begun_passes.push_back(s.pass_descriptions.at(info->renderPass));
    s.shader_resolve_passes += s.begun_passes.back().final_shader_resolve;
    s.in_pass = true;
    ++s.passes;
  }
  static VKAPI_ATTR void VKAPI_CALL end_pass(VkCommandBuffer command,
                                             const VkSubpassEndInfo *subpass) {
    auto &s = *current;
    if (!s.in_pass || s.active)
      throw std::runtime_error("Query spy: active query crosses render pass");
    s.real_end_pass(command, subpass);
    s.in_pass = false;
  }
  static VKAPI_ATTR void VKAPI_CALL next_subpass(
      VkCommandBuffer command, const VkSubpassBeginInfo *begin,
      const VkSubpassEndInfo *end) {
    auto &s = *current;
    if (!s.in_pass || s.active)
      throw std::runtime_error("Query crosses a subpass boundary");
    s.real_next_subpass(command, begin, end);
    ++s.subpass_changes;
  }
  static VKAPI_ATTR void VKAPI_CALL begin_query(VkCommandBuffer command,
                                                VkQueryPool pool,
                                                uint32_t index,
                                                VkQueryControlFlags flags) {
    auto &s = *current;
    if (!s.in_pass || s.active || !s.next_index.contains(pool) ||
        s.next_index.at(pool) > index || index >= s.reset_capacity.at(pool) ||
        flags != VK_QUERY_CONTROL_PRECISE_BIT)
      throw std::runtime_error("Query spy: invalid query begin/reset/index");
    s.real_begin_query(command, pool, index, flags);
    s.active = true;
    s.active_pool = pool;
    s.active_index = index;
    ++s.begins;
  }
  static VKAPI_ATTR void VKAPI_CALL end_query(VkCommandBuffer command,
                                              VkQueryPool pool,
                                              uint32_t index) {
    auto &s = *current;
    if (!s.in_pass || !s.active || s.active_pool != pool ||
        s.active_index != index)
      throw std::runtime_error("Query spy: invalid query end scope/index");
    s.real_end_query(command, pool, index);
    s.active = false;
    s.next_index.at(pool) = index + 1;
    s.ended_indices[pool].insert(index);
    ++s.ends;
  }
  static VKAPI_ATTR void VKAPI_CALL reset(VkCommandBuffer command,
                                          VkQueryPool pool, uint32_t first,
                                          uint32_t count) {
    auto &s = *current;
    if (s.in_pass || s.active || first != 0 || !count)
      throw std::runtime_error("Query spy: reset inside pass or invalid range");
    s.real_reset(command, pool, first, count);
    s.next_index[pool] = 0;
    s.ended_indices[pool].clear();
    s.reset_capacity[pool] = count;
    s.reset_slots += count;
    if (s.pool_types.at(pool) == VK_QUERY_TYPE_OCCLUSION)
      ++s.occlusion_resets;
  }
  explicit QuerySpy(Device &d)
      : device(d), real_begin_pass(d.vk.CmdBeginRenderPass2),
        real_end_pass(d.vk.CmdEndRenderPass2),
        real_begin_query(d.vk.CmdBeginQuery), real_end_query(d.vk.CmdEndQuery),
        real_reset(d.vk.CmdResetQueryPool), real_blit(d.vk.CmdBlitImage),
        real_copy(d.vk.CmdCopyImage), real_resolve(d.vk.CmdResolveImage) {
    real_next_subpass = d.vk.CmdNextSubpass2;
    real_create_image = d.vk.CreateImage;
    real_draw = d.vk.CmdDraw;
    real_draw_indexed = d.vk.CmdDrawIndexed;
    real_create_query_pool = d.vk.CreateQueryPool;
    real_destroy_query_pool = d.vk.DestroyQueryPool;
    real_query_results = d.vk.GetQueryPoolResults;
    real_create_render_pass = d.vk.CreateRenderPass2;
    current = this;
    d.vk.CmdBeginRenderPass2 = begin_pass;
    d.vk.CmdEndRenderPass2 = end_pass;
    d.vk.CmdNextSubpass2 = next_subpass;
    d.vk.CreateImage = create_image;
    d.vk.CmdDraw = draw;
    d.vk.CmdDrawIndexed = draw_indexed;
    d.vk.CreateQueryPool = create_query_pool;
    d.vk.DestroyQueryPool = destroy_query_pool;
    d.vk.GetQueryPoolResults = query_results;
    d.vk.CreateRenderPass2 = create_render_pass;
    d.vk.CmdBeginQuery = begin_query;
    d.vk.CmdEndQuery = end_query;
    d.vk.CmdResetQueryPool = reset;
    d.vk.CmdBlitImage = blit;
    d.vk.CmdCopyImage = copy;
    d.vk.CmdResolveImage = resolve;
  }
  ~QuerySpy() {
    device.vk.CmdBeginRenderPass2 = real_begin_pass;
    device.vk.CmdEndRenderPass2 = real_end_pass;
    device.vk.CmdNextSubpass2 = real_next_subpass;
    device.vk.CreateImage = real_create_image;
    device.vk.CmdDraw = real_draw;
    device.vk.CmdDrawIndexed = real_draw_indexed;
    device.vk.CreateQueryPool = real_create_query_pool;
    device.vk.DestroyQueryPool = real_destroy_query_pool;
    device.vk.GetQueryPoolResults = real_query_results;
    device.vk.CreateRenderPass2 = real_create_render_pass;
    device.vk.CmdBeginQuery = real_begin_query;
    device.vk.CmdEndQuery = real_end_query;
    device.vk.CmdResetQueryPool = real_reset;
    device.vk.CmdBlitImage = real_blit;
    device.vk.CmdCopyImage = real_copy;
    device.vk.CmdResolveImage = real_resolve;
    current = nullptr;
  }
};
uint32_t get(uint32_t p) { return *reinterpret_cast<uint32_t *>(uintptr_t(p)); }
// Observe actual driver calls without completing presentation on the CPU.
// A fence can already be signaled: command ordering must still be D,W,S.
struct OverlapSpy {
  Device &device;
  PFN_vkCmdDraw real_draw;
  PFN_vkQueueSubmit2 real_submit;
  PFN_vkWaitForFences real_wait;
  PFN_vkDestroyImage real_destroy;
  PFN_vkCmdCopyImageToBuffer real_readback;
  PFN_vkCreateBuffer real_create_buffer;
  PFN_vkDestroyBuffer real_destroy_buffer;
  std::map<VkBuffer, VkDeviceSize> readback_buffers;
  VkDeviceSize live_readback_bytes = 0, peak_readback_bytes = 0;
  bool trace_readbacks = false;
  std::string events;
  static inline OverlapSpy *current = nullptr;
  static VKAPI_ATTR void VKAPI_CALL draw(VkCommandBuffer cmd, uint32_t n,
      uint32_t instances, uint32_t first, uint32_t first_instance) {
    auto &s = *current;
    s.events += 'D';
    s.real_draw(cmd, n, instances, first, first_instance);
  }
  static VKAPI_ATTR VkResult VKAPI_CALL submit(VkQueue queue, uint32_t count,
      const VkSubmitInfo2 *infos, VkFence fence) {
    auto &s = *current;
    s.events += 'S';
    return s.real_submit(queue, count, infos, fence);
  }
  static VKAPI_ATTR VkResult VKAPI_CALL wait(VkDevice device, uint32_t count,
      const VkFence *fences, VkBool32 all, uint64_t timeout) {
    auto &s = *current;
    s.events += timeout == 0 ? 'P' : 'W';
    return s.real_wait(device, count, fences, all, timeout);
  }
  static VKAPI_ATTR void VKAPI_CALL destroy(VkDevice device, VkImage image,
      const VkAllocationCallbacks *allocator) {
    auto &s = *current;
    s.events += 'I';
    s.real_destroy(device, image, allocator);
  }
  static VKAPI_ATTR void VKAPI_CALL readback(VkCommandBuffer command,
      VkImage image, VkImageLayout layout, VkBuffer buffer, uint32_t count,
      const VkBufferImageCopy *regions) {
    auto &s = *current;
    if (s.trace_readbacks) s.events += 'C';
    s.real_readback(command, image, layout, buffer, count, regions);
  }
  static VKAPI_ATTR VkResult VKAPI_CALL create_buffer(VkDevice device,
      const VkBufferCreateInfo *info, const VkAllocationCallbacks *allocator,
      VkBuffer *buffer) {
    auto &s = *current;
    VkResult result = s.real_create_buffer(device, info, allocator, buffer);
    if (result == VK_SUCCESS && info->usage == VK_BUFFER_USAGE_TRANSFER_DST_BIT) {
      s.readback_buffers[*buffer] = info->size;
      s.live_readback_bytes += info->size;
      s.peak_readback_bytes = std::max(s.peak_readback_bytes, s.live_readback_bytes);
    }
    return result;
  }
  static VKAPI_ATTR void VKAPI_CALL destroy_buffer(VkDevice device,
      VkBuffer buffer, const VkAllocationCallbacks *allocator) {
    auto &s = *current;
    if (auto it = s.readback_buffers.find(buffer); it != s.readback_buffers.end()) {
      s.live_readback_bytes -= it->second;
      s.readback_buffers.erase(it);
    }
    s.real_destroy_buffer(device, buffer, allocator);
  }
  explicit OverlapSpy(Device &d)
      : device(d), real_draw(d.vk.CmdDraw), real_submit(d.vk.QueueSubmit2),
        real_wait(d.vk.WaitForFences), real_destroy(d.vk.DestroyImage),
        real_readback(d.vk.CmdCopyImageToBuffer),
        real_create_buffer(d.vk.CreateBuffer), real_destroy_buffer(d.vk.DestroyBuffer) {
    current = this;
    d.vk.CmdDraw = draw;
    d.vk.QueueSubmit2 = submit;
    d.vk.WaitForFences = wait;
    d.vk.DestroyImage = destroy;
    d.vk.CmdCopyImageToBuffer = readback;
    d.vk.CreateBuffer = create_buffer;
    d.vk.DestroyBuffer = destroy_buffer;
  }
  ~OverlapSpy() {
    device.vk.CmdDraw = real_draw;
    device.vk.QueueSubmit2 = real_submit;
    device.vk.WaitForFences = real_wait;
    device.vk.DestroyImage = real_destroy;
    device.vk.CmdCopyImageToBuffer = real_readback;
    device.vk.CreateBuffer = real_create_buffer;
    device.vk.DestroyBuffer = real_destroy_buffer;
    current = nullptr;
  }
};
// A real host-signaled timeline semaphore holds the queue incomplete, making
// S_FALSE deterministic without faking driver results or spinning on the CPU.
struct SubmissionGate {
  Device &device;
  VkSemaphore semaphore = VK_NULL_HANDLE;
  PFN_vkSignalSemaphore signal = nullptr;
  bool released = false;
  explicit SubmissionGate(Device &d) : device(d) {
    if (!d.caps.timeline)
      throw std::runtime_error("Event fixture requires real timeline semaphore support");
    signal = reinterpret_cast<PFN_vkSignalSemaphore>(
        d.vk.GetDeviceProcAddr(d.handle, "vkSignalSemaphore"));
    if (!signal) throw std::runtime_error("Event fixture host signal unavailable");
    VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    info.pNext = &type;
    check(d.vk.CreateSemaphore(d.handle, &info, nullptr, &semaphore),
          "vkCreateSemaphore(event fixture)");
    VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    wait.semaphore = semaphore;
    wait.value = 1;
    wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submit.waitSemaphoreInfoCount = 1;
    submit.pWaitSemaphoreInfos = &wait;
    d.submit(std::span(&submit, 1), VK_NULL_HANDLE);
  }
  void release() {
    if (released) return;
    VkSemaphoreSignalInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
    info.semaphore = semaphore;
    info.value = 1;
    check(signal(device.handle, &info), "vkSignalSemaphore(event fixture)");
    released = true;
  }
  ~SubmissionGate() {
    if (!released) {
      VkSemaphoreSignalInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
      info.semaphore = semaphore;
      info.value = 1;
      signal(device.handle, &info);
    }
    device.vk.DeviceWaitIdle(device.handle);
    device.vk.DestroySemaphore(device.handle, semaphore, nullptr);
  }
};
// Test-only observation of real pipeline specialization and binds, including
// pipeline-cache reuse. It does not alter shaders, states or draw commands.
struct ShadowZeroSpy {
  Device &device;
  PFN_vkCreateGraphicsPipelines create;
  PFN_vkCmdBindPipeline bind;
  struct Flags {
    bool cascade = false, bounds = false;
  };
  std::map<VkPipeline, Flags> zero;
  std::vector<Flags> bound;
  static inline ShadowZeroSpy *active = nullptr;
  static VKAPI_ATTR VkResult VKAPI_CALL create_pipeline(
      VkDevice device, VkPipelineCache cache, uint32_t count,
      const VkGraphicsPipelineCreateInfo *infos,
      const VkAllocationCallbacks *allocator, VkPipeline *pipelines) {
    auto &spy = *active;
    auto result = spy.create(device, cache, count, infos, allocator, pipelines);
    if (result == VK_SUCCESS)
      for (uint32_t i = 0; i < count; ++i) {
        Flags enabled;
        for (uint32_t stage = 0; stage < infos[i].stageCount; ++stage) {
          const auto &info = infos[i].pStages[stage];
          if (info.stage != VK_SHADER_STAGE_FRAGMENT_BIT ||
              !info.pSpecializationInfo)
            continue;
          const auto &spec = *info.pSpecializationInfo;
          for (uint32_t entry = 0; entry < spec.mapEntryCount; ++entry) {
            const auto &map = spec.pMapEntries[entry];
            if (map.constantID == 300 || map.constantID == 301) {
              if (map.size != 4 || uint64_t(map.offset) + 4 > spec.dataSize)
                throw std::runtime_error("Shadow SpecId300/301 ABI mismatch");
              uint32_t value;
              std::memcpy(
                  &value,
                  static_cast<const std::byte *>(spec.pData) + map.offset, 4);
              if (map.constantID == 300)
                enabled.cascade = value != 0;
              else
                enabled.bounds = value != 0;
            }
          }
        }
        spy.zero[pipelines[i]] = enabled;
      }
    return result;
  }
  static VKAPI_ATTR void VKAPI_CALL bind_pipeline(VkCommandBuffer command,
                                                  VkPipelineBindPoint point,
                                                  VkPipeline pipeline) {
    auto &spy = *active;
    if (point == VK_PIPELINE_BIND_POINT_GRAPHICS)
      spy.bound.push_back(spy.zero.contains(pipeline) ? spy.zero.at(pipeline)
                                                      : Flags{});
    spy.bind(command, point, pipeline);
  }
  explicit ShadowZeroSpy(Device &d)
      : device(d), create(d.vk.CreateGraphicsPipelines),
        bind(d.vk.CmdBindPipeline) {
    active = this;
    d.vk.CreateGraphicsPipelines = create_pipeline;
    d.vk.CmdBindPipeline = bind_pipeline;
  }
  ~ShadowZeroSpy() {
    device.vk.CreateGraphicsPipelines = create;
    device.vk.CmdBindPipeline = bind;
    active = nullptr;
  }
};
void clear_mode_fixture(const std::string &directory) {
  using Json = nlohmann::json;
  struct Environment {
    std::map<std::string, std::optional<std::string>> saved;
    void set(const char *name, const std::string &value) {
      if (!saved.contains(name)) {
        const char *previous = std::getenv(name);
        saved[name] =
            previous ? std::optional<std::string>(previous) : std::nullopt;
      }
      setenv(name, value.c_str(), 1);
    }
    ~Environment() {
      for (const auto &[name, value] : saved)
        if (value)
          setenv(name.c_str(), value->c_str(), 1);
        else
          unsetenv(name.c_str());
    }
  } environment;
  environment.set("MGR_NATIVE_PROFILE", "0");
  for (const char *mode : {"merge", "legacy", "ab"}) {
    environment.set("MGR_NATIVE_CLEAR_MODE", mode);
    std::string path = "/tmp/mgr-clear-policy-" + std::to_string(getpid()) +
                       "-" + mode + "-XXXXXX";
    std::vector<char> temporary(path.begin(), path.end());
    temporary.push_back(0);
    int fd = mkstemp(temporary.data());
    if (fd < 0)
      throw std::runtime_error("Clear policy fixture tempfile failed");
    close(fd);
    path = temporary.data();
    environment.set("MGR_NATIVE_FRAME_LOG", path);
    Device device;
    QuerySpy spy(device);
    Low low;
    if (!device.caps.multisampled_to_single)
      throw std::runtime_error(
          "Clear policy GPU fixture requires actual MSRTSS");
    auto sample_mask =
        device.caps.properties.limits.framebufferColorSampleCounts &
        device.caps.properties.limits.framebufferDepthSampleCounts;
    uint32_t samples = (sample_mask & VK_SAMPLE_COUNT_2_BIT) ? 2u : 4u;
    std::vector<std::byte> pixels;
    GameCallbacks cb;
    cb.allocate_low = [&](size_t size) { return low.allocate(size); };
    cb.free_low = [&](uint32_t pointer) { low.free(pointer); };
    cb.make_object = [&](uint32_t kind, uint32_t id) {
      return low.copy(MgrGraphicsObject{0, 1, kind, id});
    };
    cb.shader = [&](std::span<const std::byte> raw, bool alpha) {
      if (alpha)
        throw std::runtime_error("Unexpected clear policy alpha shader");
      uint32_t version;
      std::memcpy(&version, raw.data(), 4);
      bool vertex = version == 0xfffe0300;
      GameShader shader;
      auto data = read_file(directory +
                            (vertex ? "/smoke.vert.spv" : "/smoke.frag.spv"));
      shader.spirv.resize(data.size() / 4);
      std::memcpy(shader.spirv.data(), data.data(), data.size());
      if (vertex)
        shader.inputs = {{0, 0, 0}, {5, 0, 1}};
      else {
        shader.sampler_mask = 1;
        shader.sampler_dimensions[0] = 1;
      }
      return shader;
    };
    cb.present = [&](const Image &image) {
      auto read =
          device.create_buffer(32 * 16 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
      auto command = device.begin_commands();
      VkBufferImageCopy copy{};
      copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      copy.imageExtent = {32, 16, 1};
      device.vk.CmdCopyImageToBuffer(command, image.handle,
                                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                     read.handle, 1, &copy);
      device.buffer_barrier(command, read.handle, VK_PIPELINE_STAGE_2_COPY_BIT,
                            VK_ACCESS_2_TRANSFER_WRITE_BIT,
                            VK_PIPELINE_STAGE_2_HOST_BIT,
                            VK_ACCESS_2_HOST_READ_BIT);
      device.submit_and_wait(command);
      pixels.resize(32 * 16 * 4);
      read.read(0, pixels);
    };
    NativeGameRenderer game(device, cb);
    auto call = [&](uint32_t kind, uint32_t slot,
                    std::initializer_list<uint32_t> args) {
      MgrGraphicsCall packet{};
      packet.version = 1;
      packet.kind = kind;
      packet.method = slot;
      packet.argc = args.size();
      std::copy(args.begin(), args.end(), packet.args);
      auto result = game.dispatch(packet);
      if (result < 0)
        throw std::runtime_error("Clear policy packet failed " +
                                 std::to_string(kind) + ":" +
                                 std::to_string(slot));
      return uint32_t(result);
    };
    auto out = low.allocate(8), shell = cb.make_object(MGR_GFX_D3D9, 0);
    std::array<uint32_t, 14> pp{32, 16, 21, 1, 0, 0, 1, 0, 1, 0, 0, 0, 0, 0};
    call(MGR_GFX_D3D9, 16, {shell, 0, 1, 0, 0x44, low.copy(pp), out});
    auto dev = get(out);
    auto code = [&](const char *name) {
      auto bytes = read_file(directory + name);
      auto p = low.allocate(bytes.size());
      std::memcpy(reinterpret_cast<void *>(uintptr_t(p)), bytes.data(),
                  bytes.size());
      return p;
    };
    call(MGR_GFX_DEVICE, 91, {dev, code("/smoke.vso"), out});
    call(MGR_GFX_DEVICE, 92, {dev, get(out)});
    call(MGR_GFX_DEVICE, 106, {dev, code("/smoke.pso"), out});
    call(MGR_GFX_DEVICE, 107, {dev, get(out)});
    std::array<legacy::VertexElement, 3> elements{
        {{0, 0, 3, 0, 0, 0}, {0, 16, 3, 0, 5, 0}, {255, 0, 17, 0, 0, 0}}};
    call(MGR_GFX_DEVICE, 86, {dev, low.copy(elements), out});
    call(MGR_GFX_DEVICE, 87, {dev, get(out)});
    std::array<float, 24> vertices{-2, -2, .5, 1, 0,  0, 0,  0, 6, -2, .5, 1,
                                   2,  0,  0,  0, -2, 6, .5, 1, 0, 2,  0,  0};
    call(MGR_GFX_DEVICE, 26, {dev, sizeof(vertices), 0, 0, 1, out, 0});
    auto vb = get(out);
    call(MGR_GFX_VERTEXBUFFER, 11, {vb, 0, 0, out, 0});
    std::memcpy(reinterpret_cast<void *>(uintptr_t(get(out))), vertices.data(),
                sizeof(vertices));
    call(MGR_GFX_VERTEXBUFFER, 12, {vb});
    call(MGR_GFX_DEVICE, 100, {dev, 0, vb, 0, 32});
    call(MGR_GFX_DEVICE, 23, {dev, 1, 1, 1, 0, 21, 1, out, 0});
    auto texture = get(out);
    call(MGR_GFX_TEXTURE, 19, {texture, 0, out, 0, 0});
    *reinterpret_cast<uint32_t *>(uintptr_t(get(out + 4))) = 0xff336699;
    call(MGR_GFX_TEXTURE, 20, {texture, 0});
    call(MGR_GFX_DEVICE, 65, {dev, 0, texture});
    call(MGR_GFX_DEVICE, 29, {dev, 32, 16, 75, samples, 0, 0, out, 0});
    call(MGR_GFX_DEVICE, 39, {dev, get(out)});
    call(MGR_GFX_DEVICE, 57, {dev, 22, 1});
    call(MGR_GFX_DEVICE, 57, {dev, 7, 1});
    call(MGR_GFX_DEVICE, 57, {dev, 14, 1});
    call(MGR_GFX_DEVICE, 57, {dev, 52, 1});
    call(MGR_GFX_DEVICE, 57, {dev, 56, 3});
    call(MGR_GFX_DEVICE, 57, {dev, 57, 1});
    std::array<float, 4> white{1, 1, 1, 1}, red{1, 0, 0, 1};
    auto white_ptr = low.copy(white), red_ptr = low.copy(red);
    auto query = [&] {
      call(MGR_GFX_DEVICE, 118, {dev, 9, out});
      return get(out);
    };
    auto visible = query(), occluded = query();
    auto draw_query = [&](uint32_t q, uint32_t constant) {
      call(MGR_GFX_DEVICE, 109, {dev, 0, constant, 1});
      call(MGR_GFX_QUERY, 6, {q, 2});
      call(MGR_GFX_DEVICE, 81, {dev, 4, 0, 1});
      call(MGR_GFX_QUERY, 6, {q, 1});
    };
    auto result = [&](uint32_t q, uint32_t expected) {
      if (call(MGR_GFX_QUERY, 7, {q, out, 4, 1}) != 0 || get(out) != expected)
        throw std::runtime_error(
            "Clear policy GPU query/depth/stencil mismatch");
    };
    size_t records = 0;
    bool saw_merge = false, saw_legacy = false;
    auto present = [&](uint32_t pass_start, uint32_t expected_draws,
                       bool clear_only, bool probe_only) {
      call(MGR_GFX_DEVICE, 17, {dev, 0, 0, 0, 0});
      std::ifstream input(path);
      std::string line;
      std::vector<Json> rows;
      while (std::getline(input, line))
        rows.push_back(Json::parse(line));
      if (rows.size() != ++records)
        throw std::runtime_error("Frame log missing successful Present");
      const auto &row = rows.back();
      bool merged = row.at("clear_merge_bool");
      uint32_t expected_passes = clear_only   ? 2
                                 : probe_only ? 1
                                 : merged     ? 1
                                              : 3;
      if (spy.passes - pass_start != expected_passes ||
          row.at("frame_id") != records - 1 ||
          row.at("draws_since_lastPresent") != expected_draws ||
          row.at("source_width") != 32 || row.at("source_height") != 16)
        throw std::runtime_error(
            "Frame log policy/actual native pass count mismatch");
      if ((records == 1) != row.at("interval_ms").is_null() ||
          (records > 1 && row.at("interval_ms").get<double>() <= 0))
        throw std::runtime_error("Frame log successful-end interval mismatch");
      if (!clear_only && !probe_only) {
        saw_merge |= merged;
        saw_legacy |= !merged;
      }
      if (std::string(mode) == "merge" && !merged)
        throw std::runtime_error("Merge mode changed policy");
      if (std::string(mode) == "legacy" && merged)
        throw std::runtime_error("Legacy mode changed policy");
    };
    auto check_pixels = [&](std::array<uint8_t, 4> expected) {
      for (size_t i = 0; i < pixels.size(); ++i)
        if (abs(int(std::to_integer<uint8_t>(pixels[i])) - expected[i % 4]) > 1)
          throw std::runtime_error("Clear mode real GPU pixels differ");
    };
    for (uint32_t frame = 0; frame < 16; ++frame) {
      auto before = spy.passes;
      call(MGR_GFX_DEVICE, 57, {dev, 23, 4});
      if (frame % 2) {
        call(MGR_GFX_DEVICE, 43, {dev, 0, 0, 1, 0xff204060, 0, 0});
        call(MGR_GFX_DEVICE, 43,
             {dev, 0, 0, 6, 0, std::bit_cast<uint32_t>(1.f), 1});
      } else
        call(MGR_GFX_DEVICE, 43,
             {dev, 0, 0, 7, 0xff204060, std::bit_cast<uint32_t>(1.f), 1});
      draw_query(visible, white_ptr);
      call(MGR_GFX_DEVICE, 57, {dev, 23, 2});
      draw_query(occluded, red_ptr);
      result(visible, 512 * samples);
      result(occluded, 0);
      present(before, 2, false, false);
      check_pixels({153, 102, 51, 255});
    }
    if (std::string(mode) == "ab" && (!saw_merge || !saw_legacy))
      throw std::runtime_error("A/B did not observe both real policies");
    auto before = spy.passes;
    call(MGR_GFX_DEVICE, 43,
         {dev, 0, 0, 7, 0xff204060, std::bit_cast<uint32_t>(.25f), 7});
    present(before, 0, true, false);
    check_pixels({96, 64, 32, 255});
    before = spy.passes;
    call(MGR_GFX_DEVICE, 57, {dev, 23, 5});
    call(MGR_GFX_DEVICE, 57, {dev, 57, 7});
    draw_query(visible, white_ptr);
    result(visible, 512 * samples);
    present(before, 1, false, true);
    check_pixels({153, 102, 51, 255});
    std::cout << "Clear mode " << mode
              << ": 18realPresents, actualpixels/query/depth/stencil, "
                 "RPpolicy1vs3/clear-only2 +JSONL: PASS; log="
              << path << '\n';
  }
}
void record_overlap_fixture(const std::string &directory) {
  struct Environment {
    std::map<std::string, std::optional<std::string>> saved;
    void set(const char *key, const char *value) {
      if (!saved.contains(key)) {
        const char *old = std::getenv(key);
        saved[key] = old ? std::optional<std::string>(old) : std::nullopt;
      }
      setenv(key, value, 1);
    }
    ~Environment() {
      for (const auto &[key, value] : saved)
        if (value) setenv(key.c_str(), value->c_str(), 1);
        else unsetenv(key.c_str());
    }
  } environment;
  environment.set("MGR_NATIVE_PROFILE", "0");
  environment.set("MGR_NATIVE_PIPELINE", "1");
  for (const char *control : {"default", "0"}) {
    environment.set("MGR_NATIVE_RECORD_OVERLAP", control);
    if (*control != '0')
      unsetenv("MGR_NATIVE_RECORD_OVERLAP");
    Device d;
    QuerySpy queries(d);
    OverlapSpy spy(d);
    Low low;
    bool capture = false;
    std::vector<std::byte> pixels;
    GameCallbacks cb;
    cb.allocate_low = [&](size_t n) { return low.allocate(n); };
    cb.free_low = [&](uint32_t p) { low.free(p); };
    cb.make_object = [&](uint32_t kind, uint32_t id) {
      return low.copy(MgrGraphicsObject{0, 1, kind, id});
    };
    cb.shader = [&](std::span<const std::byte> raw, bool alpha) {
      if (alpha) throw std::runtime_error("Unexpected overlap alpha shader");
      uint32_t version;
      std::memcpy(&version, raw.data(), 4);
      bool vertex = version == 0xfffe0300;
      GameShader shader;
      auto bytes = read_file(directory + (vertex ? "/smoke.vert.spv"
                                                 : "/smoke.frag.spv"));
      shader.spirv.resize(bytes.size() / 4);
      std::memcpy(shader.spirv.data(), bytes.data(), bytes.size());
      if (vertex) shader.inputs = {{0, 0, 0}, {5, 0, 1}};
      else {
        shader.sampler_mask = 1;
        shader.sampler_dimensions[0] = 1;
      }
      return shader;
    };
    cb.present = [&](const Image &image) {
      if (!capture) return;
      auto read = d.create_buffer(32 * 16 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
      auto cmd = d.begin_commands();
      VkBufferImageCopy region{};
      region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      region.imageExtent = {32, 16, 1};
      d.vk.CmdCopyImageToBuffer(cmd, image.handle,
          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, read.handle, 1, &region);
      d.buffer_barrier(cmd, read.handle, VK_PIPELINE_STAGE_2_COPY_BIT,
          VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
          VK_ACCESS_2_HOST_READ_BIT);
      d.submit_and_wait(cmd);
      pixels.resize(32 * 16 * 4);
      read.read(0, pixels);
    };
    NativeGameRenderer game(d, cb);
    auto call = [&](uint32_t kind, uint32_t method,
                    std::initializer_list<uint32_t> args) {
      MgrGraphicsCall packet{};
      packet.version = 1;
      packet.kind = kind;
      packet.method = method;
      packet.argc = args.size();
      std::copy(args.begin(), args.end(), packet.args);
      auto result = game.dispatch(packet);
      if (result < 0) throw std::runtime_error("Overlap packet failed");
      return uint32_t(result);
    };
    auto out = low.allocate(8), shell = cb.make_object(MGR_GFX_D3D9, 0);
    std::array<uint32_t, 14> pp{32, 16, 21, 1, 0, 0, 1, 0, 1, 0, 0, 0, 0, 0};
    call(MGR_GFX_D3D9, 16, {shell, 0, 1, 0, 0x44, low.copy(pp), out});
    auto dev = get(out);
    auto code = [&](const char *name) {
      auto bytes = read_file(directory + name);
      auto p = low.allocate(bytes.size());
      std::memcpy(reinterpret_cast<void *>(uintptr_t(p)), bytes.data(), bytes.size());
      return p;
    };
    call(MGR_GFX_DEVICE, 91, {dev, code("/smoke.vso"), out});
    call(MGR_GFX_DEVICE, 92, {dev, get(out)});
    call(MGR_GFX_DEVICE, 106, {dev, code("/smoke.pso"), out});
    call(MGR_GFX_DEVICE, 107, {dev, get(out)});
    std::array<legacy::VertexElement, 3> elements{
        {{0, 0, 3, 0, 0, 0}, {0, 16, 3, 0, 5, 0}, {255, 0, 17, 0, 0, 0}}};
    call(MGR_GFX_DEVICE, 86, {dev, low.copy(elements), out});
    call(MGR_GFX_DEVICE, 87, {dev, get(out)});
    std::array<float, 24> vertices{-2, -2, .5, 1, 0, 0, 0, 0,
        6, -2, .5, 1, 2, 0, 0, 0, -2, 6, .5, 1, 0, 2, 0, 0};
    call(MGR_GFX_DEVICE, 26, {dev, sizeof(vertices), 0, 0, 1, out, 0});
    auto vb = get(out);
    call(MGR_GFX_VERTEXBUFFER, 11, {vb, 0, 0, out, 0});
    std::memcpy(reinterpret_cast<void *>(uintptr_t(get(out))), vertices.data(), sizeof(vertices));
    call(MGR_GFX_VERTEXBUFFER, 12, {vb});
    call(MGR_GFX_DEVICE, 100, {dev, 0, vb, 0, 32});
    call(MGR_GFX_DEVICE, 57, {dev, 22, 1});
    call(MGR_GFX_DEVICE, 57, {dev, 7, 0});
    auto texture = [&](uint32_t color) {
      call(MGR_GFX_DEVICE, 23, {dev, 1, 1, 1, 0, 21, 1, out, 0});
      auto tex = get(out);
      call(MGR_GFX_TEXTURE, 19, {tex, 0, out, 0, 0});
      *reinterpret_cast<uint32_t *>(uintptr_t(get(out + 4))) = color;
      call(MGR_GFX_TEXTURE, 20, {tex, 0});
      return tex;
    };
    auto old_texture = texture(0xff336699), new_texture = texture(0xff204060);
    call(MGR_GFX_DEVICE, 65, {dev, 0, old_texture});
    std::array<float, 4> white{1, 1, 1, 1};
    call(MGR_GFX_DEVICE, 109, {dev, 0, low.copy(white), 1});
    call(MGR_GFX_DEVICE, 118, {dev, 9, out});
    auto old_query = get(out);
    auto draw = [&](uint32_t query) {
      call(MGR_GFX_QUERY, 6, {query, 2});
      call(MGR_GFX_DEVICE, 81, {dev, 4, 0, 1});
      call(MGR_GFX_QUERY, 6, {query, 1});
    };
    auto present = [&] { call(MGR_GFX_DEVICE, 17, {dev, 0, 0, 0, 0}); };
    auto check_pixels = [&](std::array<uint8_t, 4> expected) {
      if (pixels.size() != 512 * 4) throw std::runtime_error("Overlap readback absent");
      for (size_t i = 0; i < pixels.size(); ++i)
        if (abs(int(std::to_integer<uint8_t>(pixels[i])) - expected[i % 4]) > 1)
          throw std::runtime_error("Overlap immutable version pixel mismatch");
    };
    draw(old_query);
    present(); // No readback/implicit CPU fence wait.
    spy.events.clear();
    draw(old_query); // Reissue retains the earlier independent query version.
    capture = true;
    present();
    std::string steady = spy.events;
    const std::string prefix = *control != '0' ? "DWS" : "WDS";
    if (!steady.starts_with(prefix))
      throw std::runtime_error("Overlap steady order: " + steady + " expected " + prefix);
    check_pixels({153, 102, 51, 255});
    capture = false;
    call(MGR_GFX_DEVICE, 65, {dev, 0, new_texture});
    game.release(MGR_GFX_TEXTURE,
                 reinterpret_cast<MgrGraphicsObject *>(uintptr_t(old_texture))->id);
    call(MGR_GFX_DEVICE, 118, {dev, 9, out});
    auto new_query = get(out);
    spy.events.clear();
    draw(new_query);
    present();
    std::string release = spy.events;
    // With overlap, the old image's last FrameOp pin is released only after
    // its fence. Its actual destruction must wait for the following frame.
    if (*control != '0' && (release != "DWS" || release.find('I') != std::string::npos))
      throw std::runtime_error("Overlap premature image destruction: " + release);
    spy.events.clear();
    draw(new_query);
    capture = true;
    present();
    std::string maintenance = spy.events;
    if (*control != '0' && !maintenance.starts_with("WIDS"))
      throw std::runtime_error("Overlap deferred maintenance order: " + maintenance);
    check_pixels({96, 64, 32, 255});
    for (auto query : {old_query, new_query})
      if (call(MGR_GFX_QUERY, 7, {query, out, 4, 1}) != 0 || get(out) != 512)
        throw std::runtime_error("Overlap delayed/reissued query result mismatch");
    std::cout << "Record overlap=" << control << " steady=" << steady
              << " release=" << release << " maintenance=" << maintenance
              << "; exact 512 pixels and delayed query versions: PASS\n";
    if (*control != '0') {
      call(MGR_GFX_DEVICE, 118, {dev, 8, out});
      auto event = get(out);
      // A small first draw and Issue(END) must stay queued for the subsequent
      // useful draw, instead of consuming the prior-frame wait on their own.
      capture = false;
      spy.events.clear();
      draw(new_query);
      call(MGR_GFX_QUERY, 6, {event, 1});
      if (!spy.events.empty())
        throw std::runtime_error("EVENT Issue unexpectedly submitted/waited");
      *reinterpret_cast<uint32_t *>(uintptr_t(out)) = 0xa5a5a5a5;
      if (call(MGR_GFX_QUERY, 7, {event, out, 4, 0}) != 1 ||
          get(out) != 0xa5a5a5a5 || !spy.events.empty())
        throw std::runtime_error("Unsubmitted EVENT fabricated readiness");
      draw(new_query);
      // Even two Issue calls must retain the old marker's lifetime and reset
      // the current logical query's readiness to its newest version.
      call(MGR_GFX_QUERY, 6, {event, 1});
      {
        SubmissionGate gate(d);
        spy.events.clear();
        if (call(MGR_GFX_QUERY, 7, {event, out, 4, 1}) != 1 ||
            get(out) != 0xa5a5a5a5 || spy.events != "DDWSP")
          throw std::runtime_error("Gated EVENT flush/order mismatch: " + spy.events);
        spy.events.clear();
        if (call(MGR_GFX_QUERY, 7, {event, out, 4, 1}) != 1 || spy.events != "P")
          throw std::runtime_error("EVENT GetData resubmitted/busy-waited");
        gate.release();
        d.wait_idle();
        if (call(MGR_GFX_QUERY, 7, {event, out, 4, 0}) != 0 || get(out) != 1)
          throw std::runtime_error("Completed real EVENT did not become ready");
      }
      call(MGR_GFX_QUERY, 6, {event, 1});
      if (call(MGR_GFX_QUERY, 7, {event, out, 4, 0}) != 1)
        throw std::runtime_error("Reissued EVENT reused old completed version");
      draw(new_query);
      capture = true;
      present();
      check_pixels({96, 64, 32, 255});
      if (call(MGR_GFX_QUERY, 7, {event, out, 4, 0}) != 0 || get(out) != 1)
        throw std::runtime_error("Presented EVENT version completion mismatch");
      std::cout << "EVENT Issue queues only; 2 useful draws before prior wait; "
                   "real gated fence S_FALSE, one poll/no resubmit, reissue, "
                   "immutable 512 pixels: PASS\n";
      capture = false;
      call(MGR_GFX_DEVICE, 38, {dev, 0, out});
      auto backbuffer = get(out);
      std::array<uint32_t, 4> ring{};
      for (auto &surface : ring) {
        call(MGR_GFX_DEVICE, 36, {dev, 32, 16, 21, 2, out, 0});
        surface = get(out);
      }
      const auto red = low.copy(std::array<float, 4>{1, 0, 0, 1});
      const auto green = low.copy(std::array<float, 4>{0, 1, 0, 1});
      const auto white_again = low.copy(white);
      auto lock_pixels = [&](uint32_t surface, std::array<uint8_t, 4> expected) {
        call(MGR_GFX_SURFACE, 13, {surface, out, 0, 0x10});
        auto data = reinterpret_cast<const uint8_t *>(uintptr_t(get(out + 4)));
        auto pitch = get(out);
        for (uint32_t y = 0; y < 16; ++y)
          for (uint32_t x = 0; x < 32; ++x)
            for (uint32_t c = 0; c < 4; ++c)
              if (abs(int(data[y * pitch + x * 4 + c]) - expected[c]) > 1)
                throw std::runtime_error("Deferred readback captured wrong source version");
        call(MGR_GFX_SURFACE, 14, {surface});
      };
      spy.trace_readbacks = true;
      spy.events.clear();
      call(MGR_GFX_DEVICE, 109, {dev, 0, red, 1});
      draw(new_query);
      call(MGR_GFX_DEVICE, 32, {dev, backbuffer, ring[0]});
      call(MGR_GFX_DEVICE, 109, {dev, 0, green, 1});
      draw(new_query);
      call(MGR_GFX_DEVICE, 32, {dev, backbuffer, ring[1]});
      if (!spy.events.empty())
        throw std::runtime_error("GetRenderTargetData eagerly submitted/waited");
      present();
      if (spy.events != "DCDCWS")
        throw std::runtime_error("Deferred readback did not record useful main draw: " + spy.events);
      lock_pixels(ring[0], {0, 0, 32, 255});
      lock_pixels(ring[1], {0, 64, 0, 255});
      // The actual game reads the previous entry of a four-entry ring. Its
      // lock must not flush this frame's newly queued readback/draw commands.
      for (uint32_t frame = 0; frame < 12; ++frame) {
        call(MGR_GFX_DEVICE, 109, {dev, 0, white_again, 1});
        draw(new_query);
        call(MGR_GFX_DEVICE, 32, {dev, backbuffer, ring[frame % 4]});
        if (frame) {
          spy.events.clear();
          lock_pixels(ring[(frame - 1) % 4], {96, 64, 32, 255});
          if (spy.events.find('D') != std::string::npos ||
              spy.events.find('S') != std::string::npos ||
              spy.events.find('C') != std::string::npos)
            throw std::runtime_error("Previous ring lock flushed new frame");
        }
        draw(new_query);
        spy.events.clear();
        present();
        if (!spy.events.starts_with("DCD"))
          throw std::runtime_error("Four-entry readback ring lost producer/main ordering");
      }
      // A CPU observation immediately after the copy must flush and return
      // exact new bytes as well, without requiring Present.
      call(MGR_GFX_DEVICE, 109, {dev, 0, red, 1});
      draw(new_query);
      call(MGR_GFX_DEVICE, 32, {dev, backbuffer, ring[0]});
      lock_pixels(ring[0], {0, 0, 32, 255});
      // GPU upload is another observer of SYSTEMMEM texture bytes. Copying
      // red, then overwriting its source green, must sample the saved red.
      call(MGR_GFX_DEVICE, 23, {dev, 32, 16, 1, 0, 21, 2, out, 0});
      auto cpu_texture = get(out);
      call(MGR_GFX_TEXTURE, 18, {cpu_texture, 0, out});
      auto cpu_surface = get(out);
      call(MGR_GFX_DEVICE, 109, {dev, 0, red, 1});
      draw(new_query);
      call(MGR_GFX_DEVICE, 32, {dev, backbuffer, cpu_surface});
      call(MGR_GFX_DEVICE, 109, {dev, 0, green, 1});
      draw(new_query);
      call(MGR_GFX_DEVICE, 65, {dev, 0, cpu_texture});
      call(MGR_GFX_DEVICE, 109, {dev, 0, white_again, 1});
      call(MGR_GFX_DEVICE, 81, {dev, 4, 0, 1});
      capture = true;
      present();
      check_pixels({0, 0, 32, 255});
      capture = false;
      call(MGR_GFX_DEVICE, 65, {dev, 0, new_texture});
      // Five 4MiB copies exceed the 16MiB staging cap. Pressure must resolve
      // real data and release Vulkan staging before allocating the next copy.
      call(MGR_GFX_DEVICE, 28, {dev, 1024, 1024, 21, 0, 0, 0, out, 0});
      auto large_source = get(out);
      call(MGR_GFX_DEVICE, 37, {dev, 0, large_source});
      call(MGR_GFX_DEVICE, 43, {dev, 0, 0, 1, 0xff204060, 0, 0});
      std::array<uint32_t, 5> large_destinations{};
      for (auto &surface : large_destinations) {
        call(MGR_GFX_DEVICE, 36, {dev, 1024, 1024, 21, 2, out, 0});
        surface = get(out);
        call(MGR_GFX_DEVICE, 32, {dev, large_source, surface});
      }
      if (spy.peak_readback_bytes > 16 * 1024 * 1024)
        throw std::runtime_error("Deferred readback exceeded staging memory cap");
      for (auto surface : large_destinations) {
        call(MGR_GFX_SURFACE, 13, {surface, out, 0, 0x10});
        auto bytes = reinterpret_cast<const uint8_t *>(uintptr_t(get(out + 4)));
        if (bytes[0] != 96 || bytes[1] != 64 || bytes[2] != 32 || bytes[3] != 255)
          throw std::runtime_error("Staging pressure substituted readback bytes");
        call(MGR_GFX_SURFACE, 14, {surface});
        game.release(MGR_GFX_SURFACE,
            reinterpret_cast<MgrGraphicsObject *>(uintptr_t(surface))->id);
      }
      call(MGR_GFX_DEVICE, 37, {dev, 0, backbuffer});
      game.release(MGR_GFX_SURFACE,
          reinterpret_cast<MgrGraphicsObject *>(uintptr_t(large_source))->id);
      spy.trace_readbacks = false;
      std::cout << "Deferred GetRenderTargetData: Draw/Copy/Draw/Copy before prior wait, "
                   "exact overwritten source versions, previous four-entry ring lock "
                   "without new-frame flush, 12 frames, Lock/upload observation, "
                   "5x4MiB copies under16MiB staging cap: PASS\n";
    }
  }
  // Enforce the narrow low-level API, including destruction while recording
  // with no pending submission (the old fence has already been retired).
  Device d;
  Renderer renderer(d);
  auto rejected = [](auto &&f) {
    try { f(); } catch (const std::logic_error &) { return; }
    throw std::runtime_error("Overlap API accepted an unsafe operation");
  };
  rejected([&] { renderer.retire_previous_while_recording(); });
  auto buffer = renderer.create_buffer(16, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
  auto batch = renderer.begin_batch(1);
  rejected([&] { renderer.retire_previous_while_recording(); });
  rejected([&] { renderer.wait_all(); });
  renderer.set_async_resources(true);
  rejected([&] { renderer.write_buffer(buffer, 0, {}); });
  renderer.retire_previous_while_recording();
  renderer.destroy_buffer(buffer);
  if (renderer.deferred_destruction_count() != 1 || !renderer.buffer(buffer).handle)
    throw std::runtime_error("Recording destruction did not retain resource ID");
  const uint64_t first_sequence = batch->submit();
  renderer.wait_all();
  {
    SubmissionGate gate(d);
    auto next = renderer.begin_batch(1);
    const uint64_t next_sequence = next->submit();
    if (next_sequence <= first_sequence ||
        !renderer.submission_complete(first_sequence) ||
        renderer.submission_complete(next_sequence))
      throw std::runtime_error("EVENT sequence aliased a recycled incomplete fence");
    gate.release();
    renderer.wait_all();
    if (!renderer.submission_complete(next_sequence))
      throw std::runtime_error("EVENT retired sequence completion was lost");
  }
  if (renderer.deferred_destruction_count() != 0)
    throw std::runtime_error("Ordinary retirement failed to drain resource ID");
  try {
    (void)renderer.buffer(buffer);
    throw std::runtime_error("Retired resource ID still valid");
  } catch (const std::invalid_argument &) {}
  std::cout << "Record overlap API guards and deferred ID retirement: PASS\n";
}
} // namespace
void point_sprite_fixture(const std::string &directory) {
  Device d;
  if (!d.caps.large_points)
    throw std::runtime_error("Point fixture requires enabled largePoints");
  QuerySpy spy(d);
  Low low;
  std::vector<std::byte> pixels;
  bool extra_stream = false;
  GameCallbacks cb;
  cb.allocate_low = [&](size_t size) { return low.allocate(size); };
  cb.free_low = [&](uint32_t address) { low.free(address); };
  cb.make_object = [&](uint32_t kind, uint32_t id) {
    return low.copy(MgrGraphicsObject{0, 1, kind, id});
  };
  cb.shader = [&](std::span<const std::byte> raw, bool alpha) {
    uint32_t version;
    std::memcpy(&version, raw.data(), 4);
    bool vertex = version == 0xfffe0300;
    GameShader shader;
    shader.debug_label = vertex ? "synthetic:point-vertex" : "synthetic:point-pixel";
    auto load = [&](const std::string &name, std::vector<uint32_t> &words) {
      auto bytes = read_file(directory + "/" + name);
      words.resize(bytes.size() / 4);
      std::memcpy(words.data(), bytes.data(), bytes.size());
    };
    load(vertex ? (extra_stream ? "point.stream.vert.spv" : "point.vert.spv")
                : "point.frag.spv", shader.spirv);
    if (vertex) {
      shader.inputs = {{0, 0, 0}, {5, 2, 1}};
      if (extra_stream)
        shader.inputs.push_back({5, 0, 2});
    } else {
      load("point.sprite.frag.spv", shader.point_sprite_spirv);
      shader.sampler_mask = 1;
      shader.sampler_dimensions[0] = 1;
      shader.alpha_variant = alpha;
    }
    return shader;
  };
  cb.resize = [](uint32_t, uint32_t) {};
  cb.present = [&](const Image &image) {
    auto buffer = d.create_buffer(32 * 16 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    auto command = d.begin_commands();
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {32, 16, 1};
    d.vk.CmdCopyImageToBuffer(command, image.handle,
        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer.handle, 1, &copy);
    d.buffer_barrier(command, buffer.handle, VK_PIPELINE_STAGE_2_COPY_BIT,
        VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
        VK_ACCESS_2_HOST_READ_BIT);
    d.submit_and_wait(command);
    pixels.resize(32 * 16 * 4);
    buffer.read(0, pixels);
  };
  NativeGameRenderer game(d, cb);
  auto call = [&](uint32_t kind, uint32_t method,
                  std::initializer_list<uint32_t> words) {
    MgrGraphicsCall packet{};
    packet.version = MGR_GRAPHICS_ABI;
    packet.kind = kind;
    packet.method = method;
    packet.argc = words.size();
    std::copy(words.begin(), words.end(), packet.args);
    auto result = game.dispatch(packet);
    if (result < 0)
      throw std::runtime_error("Point fixture packet failed " +
                               std::to_string(kind) + ":" + std::to_string(method));
    return uint32_t(result);
  };
  auto out = low.allocate(8), root = cb.make_object(MGR_GFX_D3D9, 0);
  auto pp = low.copy(std::array<uint32_t, 14>{32,16,21,1,0,0,1,0,1,0,0,0,0,0});
  call(MGR_GFX_D3D9, 16, {root,0,1,0,0x44,pp,out});
  auto device = get(out);
  call(MGR_GFX_DEVICE, 57, {device,7,0});
  call(MGR_GFX_DEVICE, 57, {device,22,1});
  auto code = [&](const char *name) {
    auto bytes = read_file(directory + "/" + name);
    auto address = low.allocate(bytes.size());
    std::memcpy(reinterpret_cast<void *>(uintptr_t(address)), bytes.data(), bytes.size());
    return address;
  };
  call(MGR_GFX_DEVICE, 91, {device,code("point.vso"),out});
  call(MGR_GFX_DEVICE, 92, {device,get(out)});
  call(MGR_GFX_DEVICE, 106, {device,code("point.pso"),out});
  call(MGR_GFX_DEVICE, 107, {device,get(out)});
  auto declaration = low.copy(std::array<legacy::VertexElement,2>{{
      {0,0,3,0,0,0},{255,0,17,0,0,0}}});
  call(MGR_GFX_DEVICE, 86, {device,declaration,out});
  call(MGR_GFX_DEVICE, 87, {device,get(out)});
  call(MGR_GFX_DEVICE, 23, {device,2,2,1,0,21,1,out,0});
  auto texture = get(out), lock = low.allocate(8);
  call(MGR_GFX_TEXTURE, 19, {texture,0,lock,0,0});
  const std::array<uint32_t,4> texels{0xffff0000,0xff00ff00,0xff0000ff,0xffffffff};
  std::memcpy(reinterpret_cast<void *>(uintptr_t(get(lock+4))), texels.data(), 16);
  call(MGR_GFX_TEXTURE, 20, {texture,0});
  call(MGR_GFX_DEVICE, 65, {device,0,texture});
  for (auto state : {1u,2u,3u})
    call(MGR_GFX_DEVICE, 69, {device,0,state,3});
  for (auto state : {5u,6u})
    call(MGR_GFX_DEVICE, 69, {device,0,state,1});
  call(MGR_GFX_DEVICE, 118, {device,9,out});
  auto query = get(out);
  const auto center = low.copy(std::array<float,4>{0,0,.5f,1});
  const auto triangle = low.copy(std::array<float,12>{-2,-2,.5f,1,6,-2,.5f,1,-2,6,.5f,1});
  auto render = [&](bool sprite, bool triangles, bool alpha_kill) {
    call(MGR_GFX_DEVICE, 57, {device,156,sprite ? 1u : 0u});
    call(MGR_GFX_DEVICE, 57, {device,15,alpha_kill ? 1u : 0u});
    call(MGR_GFX_DEVICE, 57, {device,25,8});
    if (alpha_kill) {
      call(MGR_GFX_DEVICE, 57, {device,25,5});
      call(MGR_GFX_DEVICE, 57, {device,24,128});
    }
    call(MGR_GFX_DEVICE, 43, {device,0,0,1,0xff000000,0,0});
    call(MGR_GFX_QUERY, 6, {query,2});
    call(MGR_GFX_DEVICE, 83, {device,triangles ? 4u : 1u,1,
                             triangles ? triangle : center,16});
    call(MGR_GFX_QUERY, 6, {query,1});
    call(MGR_GFX_DEVICE, 17, {device,0,0,0,0});
    if (call(MGR_GFX_QUERY, 7, {query,out,4,1}) != 0)
      throw std::runtime_error("Point query result unavailable");
    if (get(out) != (alpha_kill ? 0u : triangles ? 512u : 64u))
      throw std::runtime_error("Missing vertex input or point size changed sample count");
    for (uint32_t y = 0; y < 16; ++y)
      for (uint32_t x = 0; x < 32; ++x) {
        uint32_t actual;
        std::memcpy(&actual, pixels.data() + (y*32+x)*4, 4);
        uint32_t expected = 0xff000000;
        if (!alpha_kill && (triangles || (x>=12 && x<20 && y>=4 && y<12))) {
          expected = 0x80800000;
          if (sprite && !triangles) {
            constexpr std::array<uint32_t,4> colors{
                0x80800000,0x8000bf00,0x800000ff,0x8080bfff};
            expected = colors[(y>=8 ? 2u : 0u)+(x>=16 ? 1u : 0u)];
          }
        }
        if (actual != expected)
          throw std::runtime_error("Point sprite UV/orientation/color/default input differs at " +
                                   std::to_string(x) + "," + std::to_string(y));
      }
  };
  render(true,false,false);
  render(false,false,false);
  render(true,true,false);
  render(true,false,true);
  render(true,false,false);
  // Reproduce the real particle declaration: a live second stream supplies
  // TEXCOORD0 while a different TEXCOORD2 semantic is absent. Its zero binding
  // must preserve the actual second-stream values rather than replace them.
  extra_stream = true;
  call(MGR_GFX_DEVICE, 91, {device,code("point.stream.vso"),out});
  call(MGR_GFX_DEVICE, 92, {device,get(out)});
  declaration = low.copy(std::array<legacy::VertexElement,3>{{
      {0,0,3,0,0,0},{1,0,3,0,5,0},{255,0,17,0,0,0}}});
  call(MGR_GFX_DEVICE, 86, {device,declaration,out});
  call(MGR_GFX_DEVICE, 87, {device,get(out)});
  call(MGR_GFX_DEVICE, 26, {device,16,0,0,1,out,0});
  auto live_stream = get(out);
  call(MGR_GFX_VERTEXBUFFER, 11, {live_stream,0,0,out,0});
  const std::array<float,4> ones{1,1,1,1};
  std::memcpy(reinterpret_cast<void *>(uintptr_t(get(out))), ones.data(), 16);
  call(MGR_GFX_VERTEXBUFFER, 12, {live_stream});
  call(MGR_GFX_DEVICE, 100, {device,1,live_stream,0,16});
  render(true,false,false);
  std::cerr << "Point sprites: absent live TEXCOORD2 is zero, 8x8 coverage/64 samples, "
               "upper-left PointCoord under negative viewport, COLOR retained, "
               "ordinary point/triangle guards, alpha kill and live second stream: PASS\n";
}

void offscreen_scissor_fixture(const std::string &directory) {
  Device d;
  Low low;
  auto get = [](uint32_t p) {
    return *reinterpret_cast<const uint32_t *>(uintptr_t(p));
  };
  GameCallbacks cb;
  cb.allocate_low = [&](size_t n) { return low.allocate(n); };
  cb.free_low = [&](uint32_t p) { low.free(p); };
  cb.make_object = [&](uint32_t kind, uint32_t id) {
    return low.copy(MgrGraphicsObject{0, 1, kind, id});
  };
  cb.shader = [&](std::span<const std::byte> raw, bool alpha) {
    uint32_t version;
    std::memcpy(&version, raw.data(), 4);
    bool vertex = version == 0xfffe0300;
    if (alpha) throw std::runtime_error("Unexpected scissor fixture alpha test");
    GameShader shader;
    auto bytes = read_file(directory + (vertex ? "/smoke.vert.spv" : "/smoke.frag.spv"));
    shader.spirv.resize(bytes.size()/4);
    std::memcpy(shader.spirv.data(), bytes.data(), bytes.size());
    if (vertex) shader.inputs = {{0, 0, 0}, {5, 0, 1}};
    else {
      shader.sampler_mask = 1;
      shader.sampler_dimensions[0] = 1;
      shader.color0_output = true;
    }
    return shader;
  };
  cb.present = [](const Image &) {};
  NativeGameRenderer game(d, cb);
  auto call = [&](uint32_t kind, uint32_t slot, std::initializer_list<uint32_t> args) {
    MgrGraphicsCall p{};
    p.version = 1; p.kind = kind; p.method = slot; p.argc = args.size();
    std::copy(args.begin(), args.end(), p.args);
    if (game.dispatch(p) < 0) throw std::runtime_error("Offscreen scissor packet failed");
  };
  auto out = low.allocate(8), shell = cb.make_object(MGR_GFX_D3D9, 0);
  std::array<uint32_t, 14> pp{32, 16, 21, 1, 0, 0, 1, 0, 1, 0, 0, 0, 0, 0};
  call(MGR_GFX_D3D9, 16, {shell, 0, 1, 0, 0x44, low.copy(pp), out});
  auto dev = get(out);
  auto code = [&](const char *name) {
    auto bytes = read_file(directory + name); auto p = low.allocate(bytes.size());
    std::memcpy(reinterpret_cast<void *>(uintptr_t(p)), bytes.data(), bytes.size()); return p;
  };
  call(MGR_GFX_DEVICE, 91, {dev, code("/smoke.vso"), out});
  call(MGR_GFX_DEVICE, 92, {dev, get(out)});
  call(MGR_GFX_DEVICE, 106, {dev, code("/smoke.pso"), out});
  call(MGR_GFX_DEVICE, 107, {dev, get(out)});
  std::array<legacy::VertexElement, 3> declaration{
      {{0, 0, 3, 0, 0, 0}, {0, 16, 3, 0, 5, 0}, {255, 0, 17, 0, 0, 0}}};
  call(MGR_GFX_DEVICE, 86, {dev, low.copy(declaration), out});
  call(MGR_GFX_DEVICE, 87, {dev, get(out)});
  std::array<float, 24> vertices{-2, -2, .5, 1, 0, 0, 0, 0,
      6, -2, .5, 1, 2, 0, 0, 0, -2, 6, .5, 1, 0, 2, 0, 0};
  call(MGR_GFX_DEVICE, 26, {dev, sizeof(vertices), 0, 0, 1, out, 0});
  auto vb = get(out);
  call(MGR_GFX_VERTEXBUFFER, 11, {vb, 0, 0, out, 0});
  std::memcpy(reinterpret_cast<void *>(uintptr_t(get(out))), vertices.data(), sizeof(vertices));
  call(MGR_GFX_VERTEXBUFFER, 12, {vb});
  call(MGR_GFX_DEVICE, 100, {dev, 0, vb, 0, 32});
  call(MGR_GFX_DEVICE, 57, {dev, 22, 1});
  call(MGR_GFX_DEVICE, 57, {dev, 7, 0});
  call(MGR_GFX_DEVICE, 23, {dev, 1, 1, 1, 0, 21, 1, out, 0});
  auto tex = get(out);
  call(MGR_GFX_TEXTURE, 19, {tex, 0, out, 0, 0});
  *reinterpret_cast<uint32_t *>(uintptr_t(get(out+4))) = 0xffffffff;
  call(MGR_GFX_TEXTURE, 20, {tex, 0});
  call(MGR_GFX_DEVICE, 65, {dev, 0, tex});
  call(MGR_GFX_DEVICE, 109, {dev, 0, low.copy(std::array<float, 4>{1,1,1,1}), 1});
  for (auto size : {std::array<uint32_t,2>{32,32}, {64,16}}) {
    auto [width, height] = size;
    call(MGR_GFX_DEVICE, 28, {dev, width, height, 21, 0, 0, 0, out, 0});
    auto target = get(out);
    call(MGR_GFX_DEVICE, 36, {dev, width, height, 21, 2, out, 0});
    auto readback = get(out);
    call(MGR_GFX_DEVICE, 37, {dev, 0, target});
    struct Viewport { uint32_t x,y,w,h; float low,high; };
    call(MGR_GFX_DEVICE, 47, {dev, low.copy(Viewport{0,0,width,height,0,1})});
    std::array<int32_t,4> rectangle{1,1,int32_t(width/2),int32_t(height/2)};
    call(MGR_GFX_DEVICE, 75, {dev, low.copy(rectangle)});
    for (bool enabled : {false, true, false}) {
      call(MGR_GFX_DEVICE, 57, {dev, 174, enabled ? 1u : 0u});
      call(MGR_GFX_DEVICE, 43, {dev, 0, 0, 1, 0xff000000, 0, 0});
      call(MGR_GFX_DEVICE, 81, {dev, 4, 0, 1});
      call(MGR_GFX_DEVICE, 32, {dev, target, readback});
      call(MGR_GFX_SURFACE, 13, {readback, out, 0, 0x10});
      auto pitch = get(out);
      auto bytes = reinterpret_cast<const uint8_t *>(uintptr_t(get(out+4)));
      for (uint32_t y=0; y<height; ++y) for (uint32_t x=0; x<width; ++x) {
        bool white = !enabled || (x>=1 && x<width/2 && y>=1 && y<height/2);
        for (uint32_t c=0; c<4; ++c)
          if (bytes[y*pitch+x*4+c] != (white || c==3 ? 255 : 0))
            throw std::runtime_error("Offscreen scissor clipped target or lost enabled rectangle");
      }
      call(MGR_GFX_SURFACE, 14, {readback});
    }
  }
  std::cerr << "Offscreen32x32/64x16 at32x16 backbuffer: disabled/enabled/disabled scissor, exact pixels: PASS\n";
}

int main(int argc, char **argv) {
  try {
    if (argc > 2 && std::string(argv[2]) == "--offscreen-scissor") {
      offscreen_scissor_fixture(argv[1]);
      return 0;
    }
    if (argc > 2 && std::string(argv[2]) == "--record-overlap") {
      record_overlap_fixture(argv[1]);
      return 0;
    }
    if (argc > 2 && std::string(argv[2]) == "--point-sprite") {
      point_sprite_fixture(argc > 3 ? argv[3] : "analysis/graphics-point-sprite-smoke");
      return 0;
    }
    if (argc > 2 && std::string(argv[2]) == "--clear-modes") {
      clear_mode_fixture(argv[1]);
      return 0;
    }
    if (argc < 2)
      throw std::runtime_error(
          "Usage: game_renderer_test synthetic-SM3-directory");
    std::string directory = argv[1];
    Device d;
    QuerySpy query_spy(d);
    Low low;
    uint32_t presents = 0;
    bool pacing_callback_delay = false;
    std::vector<bool> presenter_instrumented;
    std::vector<std::byte> last;
    bool shadow_requested = argc > 2 && std::string(argv[2]) == "--shadow-zero";
    std::string shadow_directory =
        argc > 3 ? argv[3] : "analysis/graphics-shadow-zero-smoke";
    bool use_shadow_fixture = false, offer_shadow_variant = false,
         offer_shadow_bounds = true;
    bool offer_uniform_variant = false, offer_counter_variant = false,
         offer_chain_fixture = false;
    bool use_ubo_fixture = false, offer_ubo_variant = false;
    std::string ubo_directory =
        argc > 2 ? argv[2] : "analysis/graphics-ubo-def-smoke";
    GameCallbacks cb;
    // Constrain guest-visible resource bytes independently of test arguments
    // and COM shells. All pointers still use the actual low mmap allocator.
    std::map<uint32_t, size_t> resource_allocations;
    size_t resource_live = 0, resource_peak = 0;
    size_t resource_limit = SIZE_MAX, resource_frees = 0;
    cb.allocate_low = [&](size_t n) {
      const size_t aligned = (n + 15) & ~size_t(15);
      if (aligned > resource_limit - resource_live)
        throw std::runtime_error("Synthetic bounded guest resource budget exhausted");
      uint32_t p = low.allocate(n);
      resource_allocations[p] = aligned;
      resource_live += aligned;
      resource_peak = std::max(resource_peak, resource_live);
      return p;
    };
    cb.free_low = [&](uint32_t p) {
      if (auto it = resource_allocations.find(p);
          it != resource_allocations.end()) {
        resource_live -= it->second;
        resource_allocations.erase(it);
        ++resource_frees;
      }
      low.free(p);
    };
    cb.make_object = [&](uint32_t kind, uint32_t id) {
      return low.copy(MgrGraphicsObject{0, 1, kind, id});
    };
    cb.resize = [](uint32_t, uint32_t) {};
    cb.shader = [&](std::span<const std::byte> raw, bool alpha) {
      if (alpha)
        throw std::runtime_error("Unexpected alpha variant");
      uint32_t version = 0;
      std::memcpy(&version, raw.data(), 4);
      bool vertex = version == 0xfffe0300;
      if(offer_chain_fixture && !vertex) {
        GameShader shader;shader.debug_label="synthetic:chain-policy";
        auto bytes=read_file(directory+"/smoke.chain.frag.spv");
        shader.spirv.resize(bytes.size()/4);
        std::memcpy(shader.spirv.data(),bytes.data(),bytes.size());
        shader.sampler_mask=1;shader.sampler_dimensions[0]=1;shader.color0_output=true;
        return shader;
      }
      if (use_shadow_fixture && !vertex) {
        GameShader shader;
        // Explicit invented-fixture label only: production hash pin is neither
        // edited nor bypassed by any shipping loader or compiler invocation.
        shader.debug_label = offer_shadow_variant
                                 ? "synthetic:"
                                   "04eb778e43e91e254c37fc13fa796056f08cb57be96"
                                   "b2fd5ba7621585fc28bcb"
                                 : "synthetic:shadow-zero-ordinary";
        auto bytes = read_file(shadow_directory + "/ordinary.frag.spv");
        shader.spirv.resize(bytes.size() / 4);
        std::memcpy(shader.spirv.data(), bytes.data(), bytes.size());
        shader.sampler_mask = 1;
        shader.sampler_dimensions[0] = 1;
        shader.discard = true;
        if (offer_shadow_variant) {
          bytes = read_file(shadow_directory +
                            (offer_shadow_bounds
                                 ? "/candidate.frag.spv"
                                 : "/candidate.bounds-off.frag.spv"));
          shader.uniform_texture_spirv.resize(bytes.size() / 4);
          std::memcpy(shader.uniform_texture_spirv.data(), bytes.data(),
                      bytes.size());
          shader.uniform_texture_sampler_mask = 1;
        }
        return shader;
      }
      if (use_ubo_fixture) {
        GameShader s;
        s.debug_label =
            vertex ? "synthetic:DEF-vertex" : "synthetic:DEF-fragment";
        auto bytes = read_file(
            ubo_directory + (vertex ? "/ordinary.vert.spv" : "/fragment.spv"));
        s.spirv.resize(bytes.size() / 4);
        std::memcpy(s.spirv.data(), bytes.data(), bytes.size());
        if (vertex) {
          s.inputs = {{0, 0, 0}, {5, 0, 1}};
          if (offer_ubo_variant) {
            bytes = read_file(ubo_directory + "/overlay.vert.spv");
            s.ubo_override_spirv.resize(bytes.size() / 4);
            std::memcpy(s.ubo_override_spirv.data(), bytes.data(),
                        bytes.size());
            s.float_defs.push_back(
                {8, {0x3e800000, 0x3f000000, 0x3f400000, 0x3f800000}});
          }
        }
        return s;
      }
      bool cube = false;
      for (size_t word = 0; word + 4 <= raw.size(); word += 4) {
        uint32_t token;
        std::memcpy(&token, raw.data() + word, 4);
        cube |= token == 0x98000000;
      }
      GameShader s;
      s.debug_label = vertex ? "synthetic:vertex" : "synthetic:fragment";
      auto b = read_file(directory + (vertex ? "/smoke.vert.spv"
                                      : cube ? "/smoke.cube.frag.spv"
                                             : "/smoke.frag.spv"));
      s.spirv.resize(b.size() / 4);
      std::memcpy(s.spirv.data(), b.data(), b.size());
      if (vertex)
        s.inputs = {{0, 0, 0}, {5, 0, 1}};
      else {
        s.sampler_mask = 1;
        s.sampler_dimensions[0] = cube ? 2 : 1;
        s.color0_output = true; // The invented smoke PS actually exports oC0.
        if (offer_counter_variant && !cube) {
          auto variant=read_file(directory+"/smoke.query-counter.frag.spv");
          s.query_counter_spirv.resize(variant.size()/4);
          std::memcpy(s.query_counter_spirv.data(),variant.data(),variant.size());
        }
        if (offer_uniform_variant && !cube) {
          auto variant = read_file(directory + "/smoke.uniform.frag.spv");
          s.uniform_texture_spirv.resize(variant.size() / 4);
          std::memcpy(s.uniform_texture_spirv.data(), variant.data(),
                      variant.size());
          s.uniform_texture_sampler_mask = 1;
        }
      }
      return s;
    };
    cb.present = [&](const Image &image) {
      auto b = d.create_buffer(image.spec.width * image.spec.height * 4,
                               VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                               VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
      auto command = d.begin_commands();
      VkBufferImageCopy copy{};
      copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      copy.imageExtent = {image.spec.width, image.spec.height, 1};
      d.vk.CmdCopyImageToBuffer(command, image.handle,
                                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b.handle,
                                1, &copy);
      d.buffer_barrier(command, b.handle, VK_PIPELINE_STAGE_2_COPY_BIT,
                       VK_ACCESS_2_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
      d.submit_and_wait(command);
      last.resize(b.size);
      b.read(0, last);
      ++presents;
    };
    cb.present_mode = [&](const Image &image, bool instrumented) {
      presenter_instrumented.push_back(instrumented);
      if (pacing_callback_delay)
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
      cb.present(image); // Preserve the actual Vulkan readback and pixel check.
    };
    struct ProfileRequests {
      std::string path;
      std::map<std::string, std::optional<std::string>> previous;
      ProfileRequests() {
        std::array<char, 40> name{};
        std::strcpy(name.data(), "/tmp/mgr-profile-request-XXXXXX");
        int fd = mkstemp(name.data());
        if (fd < 0)
          throw std::runtime_error("Profile request tempfile failed");
        close(fd);
        path = name.data();
        std::remove(path.c_str());
        for (auto [key, value] :
             {std::pair{"MGR_NATIVE_PROFILE", std::string("0")},
              std::pair{"MGR_NATIVE_CPU_PHASES", std::string("1")},
              std::pair{"MGR_NATIVE_PROFILE_OPS", std::string("0")},
              std::pair{"MGR_NATIVE_PROFILE_REQUEST", path}}) {
          const char *old = std::getenv(key);
          previous[key] = old ? std::optional<std::string>(old) : std::nullopt;
          setenv(key, value.c_str(), 1);
        }
      }
      ~ProfileRequests() {
        std::remove(path.c_str());
        for (const auto &[key, value] : previous)
          if (value)
            setenv(key.c_str(), value->c_str(), 1);
          else
            unsetenv(key.c_str());
      }
    } profile_requests;
    NativeGameRenderer game(d, cb);
    // A flush requests submission, not synchronous completion. Fast host
    // software drivers often finish before GetData returns; actual hardware
    // can legally return S_FALSE. Only the main completion-checking fixture
    // opts into bounded polling. Other fixtures deliberately test pending
    // EVENT queries even with FLUSH and retain their own unmodified helpers.
    const bool await_query_completion = [] {
      const char *value = std::getenv("MGR_TEST_AWAIT_QUERY_COMPLETION");
      return value && std::strcmp(value, "1") == 0;
    }();
    auto call = [&](uint32_t kind, uint32_t slot,
                    std::initializer_list<uint32_t> args) {
      MgrGraphicsCall p{};
      p.version = 1;
      p.kind = kind;
      p.method = slot;
      p.argc = args.size();
      std::copy(args.begin(), args.end(), p.args);
      auto result = game.dispatch(p);
      if (await_query_completion && kind == MGR_GFX_QUERY && slot == 7 &&
          p.argc == 4 && (p.args[3] & 1u) && result == 1) {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(2);
        while (result == 1) {
          if (std::chrono::steady_clock::now() >= deadline)
            throw std::runtime_error("Actual GPU query completion timed out for query=" +
                                     std::to_string(p.args[0]));
          std::this_thread::sleep_for(std::chrono::microseconds(100));
          result = game.dispatch(p);
        }
      }
      if (result < 0)
        throw std::runtime_error("Native packet failed " +
                                 std::to_string(kind) + ":" +
                                 std::to_string(slot));
      return uint32_t(result);
    };
    auto shell = cb.make_object(MGR_GFX_D3D9, 0), out = low.allocate(4);
    std::array<uint32_t, 14> pp = {32, 16, 21, 1, 0, 0, 1, 0, 1, 0, 0, 0, 0, 0};
    auto ppp = low.copy(pp);
    call(MGR_GFX_D3D9, 16, {shell, 0, 1, 0, 0x44, ppp, out});
    auto device = get(out);
    call(MGR_GFX_DEVICE, 57, {device, 7, 1});
    call(MGR_GFX_DEVICE, 57, {device, 22, 1});
    call(MGR_GFX_DEVICE, 57, {device, 174, 1});
    // D3D defaults and fixed-function-only values must preserve real pixels
    // for the bound programmable shaders, full sample mask, triangle path.
    call(MGR_GFX_DEVICE, 57, {device, 136, 1});
    call(MGR_GFX_DEVICE, 57, {device, 162, 1});
    call(MGR_GFX_DEVICE, 57, {device, 163, UINT32_MAX});
    call(MGR_GFX_DEVICE, 57, {device, 16, 1});
    call(MGR_GFX_DEVICE, 57, {device, 60, 0x67452301});
    for (uint32_t wrap = 128; wrap <= 135; ++wrap)
      call(MGR_GFX_DEVICE, 57, {device, wrap, 0});
    auto code = [&](const char *name) {
      auto b = read_file(directory + name);
      auto p = low.allocate(b.size());
      std::memcpy(reinterpret_cast<void *>(uintptr_t(p)), b.data(), b.size());
      return p;
    };
    call(MGR_GFX_DEVICE, 91, {device, code("/smoke.vso"), out});
    auto vs = get(out);
    call(MGR_GFX_DEVICE, 92, {device, vs});
    call(MGR_GFX_DEVICE, 106, {device, code("/smoke.pso"), out});
    auto ps = get(out);
    call(MGR_GFX_DEVICE, 107, {device, ps});
    std::array<legacy::VertexElement, 3> elements = {
        {{0, 0, 3, 0, 0, 0}, {0, 16, 3, 0, 5, 0}, {255, 0, 17, 0, 0, 0}}};
    auto decl = low.copy(elements);
    call(MGR_GFX_DEVICE, 86, {device, decl, out});
    call(MGR_GFX_DEVICE, 87, {device, get(out)});
    struct Vertex {
      float x, y, z, w, u, v, pad0, pad1;
    };
    std::array<Vertex, 3> vertices = {{{-2, -2, .5, 1, 0, 0, 0, 0},
                                       {6, -2, .5, 1, 2, 0, 0, 0},
                                       {-2, 6, .5, 1, 0, 2, 0, 0}}};
    call(MGR_GFX_DEVICE, 26, {device, sizeof(vertices), 0, 0, 1, out, 0});
    auto vb = get(out);
    call(MGR_GFX_VERTEXBUFFER, 11, {vb, 0, 0, out, 0});
    std::memcpy(reinterpret_cast<void *>(uintptr_t(get(out))), vertices.data(),
                sizeof(vertices));
    call(MGR_GFX_VERTEXBUFFER, 12, {vb});
    call(MGR_GFX_DEVICE, 100, {device, 0, vb, 0, sizeof(Vertex)});
    call(MGR_GFX_DEVICE, 23, {device, 1, 1, 1, 0, 21, 1, out, 0});
    auto tex = get(out);
    auto lock = low.allocate(8);
    call(MGR_GFX_TEXTURE, 19, {tex, 0, lock, 0, 0});
    auto pixels = get(lock + 4);
    *reinterpret_cast<uint32_t *>(uintptr_t(pixels)) = 0xff804020;
    call(MGR_GFX_TEXTURE, 20, {tex, 0});
    call(MGR_GFX_DEVICE, 65, {device, 0, tex});
    std::array<float, 4> red{1, 0, 0, 1}, green{0, 1, 0, 1};
    auto cr = low.copy(red), cg = low.copy(green);
    std::array<int32_t, 4> left{0, 0, 16, 16}, right{16, 0, 32, 16};
    call(MGR_GFX_DEVICE, 118,
         {device, 9, 0}); // Capability-only probe, no allocation.
    call(MGR_GFX_DEVICE, 118, {device, 9, out});
    uint32_t query = get(out);
    if (call(MGR_GFX_QUERY, 7, {query, out, 4, 0}) != 1)
      throw std::runtime_error("Unissued occlusion query must be unavailable");
    call(MGR_GFX_DEVICE, 38, {device, 0, out});
    uint32_t backbuffer = get(out);
    auto mask = d.caps.properties.limits.framebufferColorSampleCounts &
                d.caps.properties.limits.framebufferDepthSampleCounts;
    uint32_t samples = (mask & VK_SAMPLE_COUNT_2_BIT) ? 2u : 4u;
    call(MGR_GFX_DEVICE, 28, {device, 32, 16, 21, samples, 0, 0, out, 0});
    uint32_t multisampled = get(out);
    call(MGR_GFX_DEVICE, 37, {device, 0, multisampled});
    // Legal D3D9 reuse: depth storage is larger than the color render area.
    call(MGR_GFX_DEVICE, 29, {device, 64, 32, 75, samples, 0, 0, out, 0});
    call(MGR_GFX_DEVICE, 39, {device, get(out)});
    call(MGR_GFX_DEVICE, 28, {device, 32, 16, 21, samples, 0, 0, out, 0});
    uint32_t alternate = get(out);
    call(MGR_GFX_QUERY, 6, {query, 2});
    call(MGR_GFX_DEVICE, 43,
         {device, 0, 0, 3, 0xff000000, std::bit_cast<uint32_t>(1.0f), 0});
    call(MGR_GFX_DEVICE, 75, {device, low.copy(left)});
    call(MGR_GFX_DEVICE, 109, {device, 0, cr, 1});
    call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
    // Force a genuine render-pass boundary inside the same logical query.
    // Clear contributes no samples, and the two draw segments must sum to 512.
    call(MGR_GFX_DEVICE, 37, {device, 0, alternate});
    call(MGR_GFX_DEVICE, 43,
         {device, 0, 0, 1, 0xff000000, std::bit_cast<uint32_t>(1.0f), 0});
    call(MGR_GFX_DEVICE, 37, {device, 0, multisampled});
    call(MGR_GFX_DEVICE, 75, {device, low.copy(right)});
    call(MGR_GFX_DEVICE, 109, {device, 0, cg, 1});
    call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
    call(MGR_GFX_QUERY, 6, {query, 1});
    if (call(MGR_GFX_QUERY, 7, {query, out, 4, 0}) != 1)
      throw std::runtime_error(
          "Unsubmitted GPU query must not fabricate availability");
    auto query_status = call(MGR_GFX_QUERY, 7, {query, out, 4, 1});
    std::cerr << "Occlusion actual=" << get(out)
              << " expected=" << 512 * samples << " status=" << query_status
              << "\n";
    if (query_status != 0 || get(out) != 512 * samples || presents != 0)
      throw std::runtime_error(
          "GPU occlusion samples/flush/presentation mismatch");
    call(MGR_GFX_QUERY, 6, {query, 2});
    call(MGR_GFX_QUERY, 6, {query, 1});
    if (call(MGR_GFX_QUERY, 7, {query, out, 4, 1}) != 0 || get(out) != 0 ||
        presents != 0)
      throw std::runtime_error(
          "Empty GPU query must count zero; no synthetic present");
    call(MGR_GFX_DEVICE, 34, {device, multisampled, 0, backbuffer, 0, 0});
    call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
    if (presents != 1 || last.size() != 32 * 16 * 4)
      throw std::runtime_error("Missing actual presentation");
    for (uint32_t y = 0; y < 16; ++y)
      for (uint32_t x = 0; x < 32; ++x) {
        std::array<uint8_t, 4> expected =
            x < 16 ? std::array<uint8_t, 4>{0, 0, 128, 255}
                   : std::array<uint8_t, 4>{0, 64, 0, 255};
        for (uint32_t c = 0; c < 4; ++c)
          if (abs(int(std::to_integer<uint8_t>(last[(y * 32 + x) * 4 + c])) -
                  expected[c]) > 1)
            throw std::runtime_error(
                "Native COM pixel mismatch " + std::to_string(x) + "," +
                std::to_string(y) + " channel " + std::to_string(c));
      }
    // GetRenderTargetData must expose the actual two-color GPU output in a
    // CPU-lockable SYSTEMMEM surface, including its returned row pitch.
    call(MGR_GFX_DEVICE, 36, {device, 32, 16, 21, 2, out, 0});
    uint32_t system_surface = get(out);
    const auto system_low_baseline = resource_live;
    call(MGR_GFX_DEVICE, 32, {device, backbuffer, system_surface});
    if (resource_live != system_low_baseline)
      throw std::runtime_error("GetRenderTargetData retained guest shadow allocation");
    call(MGR_GFX_SURFACE, 13, {system_surface, lock, 0, 0x10});
    uint32_t read_pitch = get(lock), read_address = get(lock + 4);
    for (uint32_t row = 0; row < 16; ++row)
      if (std::memcmp(reinterpret_cast<const void *>(
                          uintptr_t(read_address + row * read_pitch)),
                      last.data() + row * 32 * 4, 32 * 4))
        throw std::runtime_error(
            "GetRenderTargetData differs from real GPU image");
    call(MGR_GFX_SURFACE, 14, {system_surface});
    if (resource_live != system_low_baseline || low.allocations.contains(read_address))
      throw std::runtime_error("SYSTEMMEM Unlock retained guest lock storage");
    const auto read_rect = low.copy(std::array<int32_t, 4>{7, 3, 21, 14});
    for (uint32_t relock = 0; relock < 4; ++relock) {
      const bool partial = relock % 2;
      call(MGR_GFX_SURFACE, 13,
           {system_surface, lock, partial ? read_rect : 0, 0x10});
      const auto address = get(lock + 4), pitch = get(lock);
      if (pitch != 32 * 4)
        throw std::runtime_error("SYSTEMMEM relock pitch changed");
      const uint32_t x = partial ? 7 : 0, y = partial ? 3 : 0;
      const uint32_t width = partial ? 14 : 32, height = partial ? 11 : 16;
      for (uint32_t row = 0; row < height; ++row)
        if (std::memcmp(reinterpret_cast<const void *>(uintptr_t(address + row * pitch)),
                        last.data() + ((y + row) * 32 + x) * 4, width * 4))
          throw std::runtime_error("SYSTEMMEM full/partial READONLY relock lost GPU bytes");
      call(MGR_GFX_SURFACE, 14, {system_surface});
      if (resource_live != system_low_baseline)
        throw std::runtime_error("SYSTEMMEM relock retained guest bytes");
    }
    std::cerr
        << "GetRenderTargetData real GPU two-color SYSTEMMEM readback, full/partial "
           "READONLY relocks and zero retained guest bytes: PASS\n";
    // A bound MSAA depth surface is irrelevant to a single-sample draw when
    // Z is disabled, even if ZWRITE remains set. Combined clears still execute
    // both real color and depth clears in independent compatible passes.
    call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
    call(MGR_GFX_DEVICE, 57, {device, 7, 0});
    call(MGR_GFX_DEVICE, 57, {device, 14, 1});
    call(MGR_GFX_DEVICE, 57, {device, 174, 0});
    call(MGR_GFX_DEVICE, 43,
         {device, 0, 0, 3, 0xff000000, std::bit_cast<uint32_t>(1.0f), 0});
    call(MGR_GFX_QUERY, 6, {query, 2});
    call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
    call(MGR_GFX_QUERY, 6, {query, 1});
    if (call(MGR_GFX_QUERY, 7, {query, out, 4, 1}) != 0 || get(out) != 512)
      throw std::runtime_error("Inactive MSAA depth must not affect coverage");
    call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
    for (size_t pixel = 0; pixel < 512; ++pixel) {
      std::array<uint8_t, 4> expected{0, 64, 0, 255};
      for (size_t channel = 0; channel < 4; ++channel)
        if (abs(int(std::to_integer<uint8_t>(last[pixel * 4 + channel])) -
                expected[channel]) > 1)
          throw std::runtime_error(
              "Inactive depth single-sample pixels differ");
    }
    uint32_t valid_presents = 2;
    if (d.caps.multisampled_to_single) {
      // Actual depth remains MSAA; the single-sample color attachment uses
      // the driver's explicit multisampled-render-to-single-sampled path.
      call(MGR_GFX_DEVICE, 57, {device, 7, 1});
      auto msrtss_passes = query_spy.passes;
      call(MGR_GFX_DEVICE, 43,
           {device, 0, 0, 3, 0xff000000, std::bit_cast<uint32_t>(1.0f), 0});
      call(MGR_GFX_QUERY, 6, {query, 2});
      call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
      call(MGR_GFX_QUERY, 6, {query, 1});
      if (call(MGR_GFX_QUERY, 7, {query, out, 4, 1}) != 0 ||
          get(out) != 512 * samples)
        throw std::runtime_error(
            "MSRTSS must preserve actual multisample coverage");
      if (query_spy.passes != msrtss_passes + 1)
        throw std::runtime_error(
            "Combined MSRTSS clear + depth draw must share one native pass");
      // Separate adjacent full color and depth/stencil clears can initialize
      // the same MSRTSS pass; use an exact-size depth image for this case.
      call(MGR_GFX_DEVICE, 29, {device, 32, 16, 75, samples, 0, 0, out, 0});
      auto exact_depth = get(out);
      call(MGR_GFX_DEVICE, 39, {device, exact_depth});
      // A mixed clear-only segment must not force a zero-draw MSRTSS pass.
      // An empty query still wraps both real clears and returns actual zero.
      msrtss_passes = query_spy.passes;
      call(MGR_GFX_QUERY, 6, {query, 2});
      call(MGR_GFX_DEVICE, 43,
           {device, 0, 0, 7, 0xff004000, std::bit_cast<uint32_t>(0.25f), 3});
      call(MGR_GFX_QUERY, 6, {query, 1});
      if (call(MGR_GFX_QUERY, 7, {query, out, 4, 1}) != 0 || get(out) != 0 ||
          query_spy.passes != msrtss_passes + 2)
        throw std::runtime_error(
            "MSRTSS clear-only segment must use two real independent passes");
      call(MGR_GFX_DEVICE, 32, {device, backbuffer, system_surface});
      call(MGR_GFX_SURFACE, 13, {system_surface, lock, 0, 0x10});
      for (uint32_t y = 0; y < 16; ++y)
        for (uint32_t x = 0; x < 32; ++x) {
          auto pixel = reinterpret_cast<const uint8_t *>(
              uintptr_t(get(lock + 4) + y * get(lock) + x * 4));
          if (pixel[0] || pixel[1] != 64 || pixel[2] || pixel[3] != 255)
            throw std::runtime_error("Split clear-only color was not retained");
        }
      call(MGR_GFX_SURFACE, 14, {system_surface});
      call(MGR_GFX_DEVICE, 57, {device, 23, 2});
      call(MGR_GFX_QUERY, 6, {query, 2});
      call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
      call(MGR_GFX_QUERY, 6, {query, 1});
      if (call(MGR_GFX_QUERY, 7, {query, out, 4, 1}) != 0 || get(out) != 0)
        throw std::runtime_error("Split clear-only depth was not retained");
      call(MGR_GFX_DEVICE, 57, {device, 7, 0});
      call(MGR_GFX_DEVICE, 57, {device, 52, 1});
      call(MGR_GFX_DEVICE, 57, {device, 56, 3});
      call(MGR_GFX_DEVICE, 57, {device, 57, 3});
      call(MGR_GFX_DEVICE, 57, {device, 168, 0});
      call(MGR_GFX_QUERY, 6, {query, 2});
      call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
      call(MGR_GFX_QUERY, 6, {query, 1});
      if (call(MGR_GFX_QUERY, 7, {query, out, 4, 1}) != 0 ||
          get(out) != 512 * samples)
        throw std::runtime_error("Split clear-only stencil was not retained");
      call(MGR_GFX_DEVICE, 57, {device, 52, 0});
      call(MGR_GFX_DEVICE, 57, {device, 168, 15});
      call(MGR_GFX_DEVICE, 57, {device, 7, 1});
      call(MGR_GFX_DEVICE, 57, {device, 23, 4});
      msrtss_passes = query_spy.passes;
      call(MGR_GFX_DEVICE, 43,
           {device, 0, 0, 1, 0xff000000, std::bit_cast<uint32_t>(1.0f), 0});
      call(MGR_GFX_DEVICE, 43,
           {device, 0, 0, 6, 0, std::bit_cast<uint32_t>(1.0f), 7});
      call(MGR_GFX_QUERY, 6, {query, 2});
      call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
      call(MGR_GFX_QUERY, 6, {query, 1});
      if (call(MGR_GFX_QUERY, 7, {query, out, 4, 1}) != 0 ||
          get(out) != 512 * samples || query_spy.passes != msrtss_passes + 1)
        throw std::runtime_error(
            "Adjacent MSRTSS color + depth/stencil clear must share one pass");
      // Partial clears must not become full load clears: only the left half
      // gets fresh depth, so equal-depth LESS fragments fail on the right.
      std::array<int32_t, 4> partial_clear{0, 0, 16, 16};
      auto partial_address = low.copy(partial_clear);
      call(MGR_GFX_DEVICE, 57, {device, 23, 2});
      call(MGR_GFX_DEVICE, 43,
           {device, 1, partial_address, 1, 0xff000000, 0, 0});
      call(
          MGR_GFX_DEVICE, 43,
          {device, 1, partial_address, 6, 0, std::bit_cast<uint32_t>(1.0f), 7});
      call(MGR_GFX_QUERY, 6, {query, 2});
      call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
      call(MGR_GFX_QUERY, 6, {query, 1});
      if (call(MGR_GFX_QUERY, 7, {query, out, 4, 1}) != 0 ||
          get(out) != 256 * samples)
        throw std::runtime_error(
            "Partial MSRTSS clears changed depth outside their rectangle");
      // Equal-depth fragments must really fail LESS against the depth just
      // written above; disabling/faking depth would turn the image red.
      call(MGR_GFX_DEVICE, 57, {device, 23, 2});
      call(MGR_GFX_DEVICE, 109, {device, 0, cr, 1});
      call(MGR_GFX_QUERY, 6, {query, 2});
      call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
      call(MGR_GFX_QUERY, 6, {query, 1});
      if (call(MGR_GFX_QUERY, 7, {query, out, 4, 1}) != 0 || get(out) != 0)
        throw std::runtime_error(
            "MSRTSS must retain real depth and reject occluded draw");
      // Initialize all physical depth to zero, then clear only a smaller
      // color render area to one. Padding must still reject LESS fragments
      // when the larger color target is rebound for observation.
      call(MGR_GFX_DEVICE, 28, {device, 64, 32, 21, 0, 0, 0, out, 0});
      auto padding_color = get(out);
      call(MGR_GFX_DEVICE, 29, {device, 64, 32, 75, samples, 0, 0, out, 0});
      call(MGR_GFX_DEVICE, 39, {device, get(out)});
      call(MGR_GFX_DEVICE, 37, {device, 0, padding_color});
      call(MGR_GFX_DEVICE, 43, {device, 0, 0, 3, 0xff000000, 0, 0});
      call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
      call(MGR_GFX_DEVICE, 43,
           {device, 0, 0, 3, 0xff004000, std::bit_cast<uint32_t>(1.0f), 0});
      call(MGR_GFX_DEVICE, 37, {device, 0, padding_color});
      call(MGR_GFX_QUERY, 6, {query, 2});
      call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
      call(MGR_GFX_QUERY, 6, {query, 1});
      if (call(MGR_GFX_QUERY, 7, {query, out, 4, 1}) != 0 ||
          get(out) != 512 * samples)
        throw std::runtime_error(
            "Combined MSRTSS clear modified larger physical depth padding");
      call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
      call(MGR_GFX_DEVICE, 39, {device, exact_depth});
      call(MGR_GFX_DEVICE, 57, {device, 23, 4});
      call(MGR_GFX_DEVICE, 109, {device, 0, cg, 1});
      call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
      ++valid_presents;
      for (size_t pixel = 0; pixel < 512; ++pixel) {
        std::array<uint8_t, 4> expected{0, 64, 0, 255};
        for (size_t channel = 0; channel < 4; ++channel)
          if (abs(int(std::to_integer<uint8_t>(last[pixel * 4 + channel])) -
                  expected[channel]) > 1)
            throw std::runtime_error("MSRTSS actual resolved pixels differ");
      }
      call(MGR_GFX_DEVICE, 57, {device, 7, 0});
      std::cerr << "MSRTSS actual active depth + single color512pixels "
                << 512 * samples << " query samples: PASS\n";
    } else {
      std::cerr << "MSRTSS unsupported by host; active mixed-sample case not "
                   "exercised\n";
    }
    if (d.caps.format_a4r4g4b4) {
      call(MGR_GFX_DEVICE, 23, {device, 32, 32, 6, 0, 26, 1, out, 0});
      auto packed_texture = get(out);
      for (uint32_t level = 0; level < 6; ++level) {
        call(MGR_GFX_TEXTURE, 19, {packed_texture, level, lock, 0, 0});
        uint32_t edge = 32u >> level;
        auto pitch = get(lock), address = get(lock + 4);
        for (uint32_t y = 0; y < edge; ++y)
          for (uint32_t x = 0; x < edge; ++x)
            *reinterpret_cast<uint16_t *>(
                uintptr_t(address + y * pitch + x * 2)) = 0xf123;
        call(MGR_GFX_TEXTURE, 20, {packed_texture, level});
      }
      call(MGR_GFX_DEVICE, 65, {device, 0, packed_texture});
      std::array<float, 4> white{1, 1, 1, 1};
      call(MGR_GFX_DEVICE, 109, {device, 0, low.copy(white), 1});
      call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
      call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
      ++valid_presents;
      for (size_t pixel = 0; pixel < 512; ++pixel) {
        // Readback backbuffer stores BGRA; sampled logical RGBA is17,34,51,255.
        std::array<uint8_t, 4> expected{51, 34, 17, 255};
        for (size_t channel = 0; channel < 4; ++channel)
          if (abs(int(std::to_integer<uint8_t>(last[pixel * 4 + channel])) -
                  expected[channel]) > 1)
            throw std::runtime_error("ARGB4444 real sampled pixels differ");
      }
      std::cerr << "ARGB4444 packed0xf123 real sample RGBA17,34,51,255: PASS\n";
    }
    // NULL textures use the real D3D9 black/alpha-one API value. Exercise
    // out-of-range coordinates and white sampler borders to ensure neither
    // guest sampler state nor a previous non-NULL asset leaks into the result.
    for (auto &vertex : vertices) {
      vertex.u = 4;
      vertex.v = 4;
    }
    call(MGR_GFX_VERTEXBUFFER, 11, {vb, 0, 0, out, 0});
    std::memcpy(reinterpret_cast<void *>(uintptr_t(get(out))), vertices.data(),
                sizeof(vertices));
    call(MGR_GFX_VERTEXBUFFER, 12, {vb});
    call(MGR_GFX_DEVICE, 65, {device, 0, 0});
    call(MGR_GFX_DEVICE, 69, {device, 0, 1, 4});
    call(MGR_GFX_DEVICE, 69, {device, 0, 2, 4});
    call(MGR_GFX_DEVICE, 69, {device, 0, 4, 0xffffffff});
    auto null_pixels = [&] {
      call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
      call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
      ++valid_presents;
      for (size_t pixel = 0; pixel < 512; ++pixel) {
        std::array<uint8_t, 4> expected{0, 0, 0, 255};
        for (size_t channel = 0; channel < 4; ++channel)
          if (std::to_integer<uint8_t>(last[pixel * 4 + channel]) !=
              expected[channel])
            throw std::runtime_error("NULL texture real GPU value differs");
      }
    };
    null_pixels();
    std::cerr << "NULL2D actual shader sampled512pixels RGBA0,0,0,255: PASS\n";
    if (std::ifstream(directory + "/smoke.cube.pso")) {
      call(MGR_GFX_DEVICE, 106, {device, code("/smoke.cube.pso"), out});
      call(MGR_GFX_DEVICE, 107, {device, get(out)});
      null_pixels();
      std::cerr
          << "NULLcube actual shader sampled512pixels RGBA0,0,0,255: PASS\n";
    } else {
      std::cerr << "Cube shader fixture absent; NULLcube not exercised\n";
    }
    // Coalescing consecutive full depth clears must keep the earlier color
    // clear, update only the final depth value, and retain the real depth test.
    call(MGR_GFX_DEVICE, 29, {device, 32, 16, 75, 0, 0, 0, out, 0});
    call(MGR_GFX_DEVICE, 39, {device, get(out)});
    call(MGR_GFX_DEVICE, 57, {device, 7, 1});
    call(MGR_GFX_DEVICE, 57, {device, 174, 1});
    std::array<int32_t, 4> half{0, 0, 16, 16};
    call(MGR_GFX_DEVICE, 75, {device, low.copy(half)});
    call(MGR_GFX_DEVICE, 107, {device, ps});
    call(MGR_GFX_DEVICE, 65, {device, 0, tex});
    call(MGR_GFX_DEVICE, 69, {device, 0, 1, 1});
    call(MGR_GFX_DEVICE, 69, {device, 0, 2, 1});
    call(MGR_GFX_DEVICE, 109, {device, 0, cg, 1});
    call(MGR_GFX_DEVICE, 43, {device, 0, 0, 7, 0xffff0000, 0, 1});
    // Break the pass with another color resource, then overwrite only depth.
    // Its earlier depth store is dead; stencil1 and original red color live.
    call(MGR_GFX_DEVICE, 37, {device, 0, alternate});
    call(MGR_GFX_DEVICE, 43, {device, 0, 0, 1, 0, 0, 0});
    call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
    call(MGR_GFX_DEVICE, 57, {device, 52, 1});
    call(MGR_GFX_DEVICE, 57, {device, 56, 3});
    call(MGR_GFX_DEVICE, 57, {device, 57, 1});
    call(MGR_GFX_DEVICE, 43,
         {device, 0, 0, 2, 0, std::bit_cast<uint32_t>(1.0f), 0});
    call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
    call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
    ++valid_presents;
    for (uint32_t y = 0; y < 16; ++y)
      for (uint32_t x = 0; x < 32; ++x) {
        std::array<uint8_t, 4> expected =
            x < 16 ? std::array<uint8_t, 4>{0, 64, 0, 255}
                   : std::array<uint8_t, 4>{0, 0, 255, 255};
        for (size_t channel = 0; channel < 4; ++channel)
          if (abs(int(std::to_integer<uint8_t>(
                      last[(y * 32 + x) * 4 + channel])) -
                  expected[channel]) > 1)
            throw std::runtime_error(
                "Coalesced clear must retain color and final depth");
      }
    std::cerr << "Deaddepth store + retainedstencil/color + "
                 "finaldepth512pixels: PASS\n";
    call(MGR_GFX_DEVICE, 57, {device, 52, 0});
    call(MGR_GFX_DEVICE, 57, {device, 7, 0});
    call(MGR_GFX_DEVICE, 57, {device, 174, 0});
    // First full clear may use loadOpCLEAR; following partial and viewport
    // clears must preserve every pixel outside their exact requested regions.
    call(MGR_GFX_DEVICE, 43, {device, 0, 0, 1, 0xffff0000, 0, 0});
    for (int32_t stripe = 0; stripe < 20; ++stripe) {
      std::array<int32_t, 4> rectangle{stripe, 0, stripe + 1, 16};
      call(MGR_GFX_DEVICE, 43,
           {device, 1, low.copy(rectangle), 1, 0xff00ff00, 0, 0});
    }
    struct TestViewport {
      uint32_t x, y, width, height;
      float low, high;
    };
    call(MGR_GFX_DEVICE, 47,
         {device, low.copy(TestViewport{4, 4, 8, 4, 0, 1})});
    call(MGR_GFX_DEVICE, 43, {device, 0, 0, 1, 0xff0000ff, 0, 0});
    call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
    ++valid_presents;
    for (uint32_t y = 0; y < 16; ++y)
      for (uint32_t x = 0; x < 32; ++x) {
        std::array<uint8_t, 4> expected =
            (x >= 4 && x < 12 && y >= 4 && y < 8)
                ? std::array<uint8_t, 4>{255, 0, 0, 255}
            : x < 20 ? std::array<uint8_t, 4>{0, 255, 0, 255}
                     : std::array<uint8_t, 4>{0, 0, 255, 255};
        for (size_t channel = 0; channel < 4; ++channel)
          if (std::to_integer<uint8_t>(last[(y * 32 + x) * 4 + channel]) !=
              expected[channel])
            throw std::runtime_error(
                "Full/partial/viewport clear preservation failed");
      }
    call(MGR_GFX_DEVICE, 47,
         {device, low.copy(TestViewport{0, 0, 32, 16, 0, 1})});
    std::cerr
        << "First full loadCLEAR +20partial +viewport clears512pixels: PASS\n";
    if (std::ifstream(directory + "/smoke.uniform.frag.spv")) {
      offer_uniform_variant = true;
      call(MGR_GFX_DEVICE, 106, {device, code("/smoke.pso"), out});
      auto uniform_ps = get(out);
      auto render_texture = [&] {
        call(MGR_GFX_DEVICE, 23, {device, 32, 16, 1, 1, 114, 0, out, 0});
        uint32_t texture = get(out);
        call(MGR_GFX_TEXTURE, 18, {texture, 0, out});
        return std::pair{texture, get(out)};
      };
      auto [r32_texture, r32_surface] = render_texture();
      auto [copy_texture, copy_surface] = render_texture();
      std::array<float, 4> white{1, 1, 1, 1};
      call(MGR_GFX_DEVICE, 109, {device, 0, low.copy(white), 1});
      vertices[0].u = vertices[0].v = -1;
      vertices[1].u = 3;
      vertices[1].v = -1;
      vertices[2].u = -1;
      vertices[2].v = 3;
      call(MGR_GFX_VERTEXBUFFER, 11, {vb, 0, 0, out, 0});
      std::memcpy(reinterpret_cast<void *>(uintptr_t(get(out))),
                  vertices.data(), sizeof(vertices));
      call(MGR_GFX_VERTEXBUFFER, 12, {vb});
      call(MGR_GFX_DEVICE, 69, {device, 0, 1, 4});
      call(MGR_GFX_DEVICE, 69, {device, 0, 2, 4});
      auto compare = [&](const char *label) {
        std::vector<std::byte> reference;
        for (uint32_t shader : {ps, uniform_ps}) {
          call(MGR_GFX_DEVICE, 107, {device, shader});
          call(MGR_GFX_DEVICE, 43, {device, 0, 0, 1, 0xff555555, 0, 0});
          call(MGR_GFX_QUERY, 6, {query, 2});
          call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
          call(MGR_GFX_QUERY, 6, {query, 1});
          if (call(MGR_GFX_QUERY, 7, {query, out, 4, 1}) != 0 ||
              get(out) != 512)
            throw std::runtime_error(
                "Uniform specialization changed query coverage");
          call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
          ++valid_presents;
          if (shader == ps)
            reference = last;
          else if (reference != last) {
            for (size_t byte = 0; byte < last.size(); ++byte)
              if (reference[byte] != last[byte]) {
                std::cerr << "Uniform mismatch pixel=" << byte / 4
                          << " channel=" << byte % 4 << " ref="
                          << int(std::to_integer<uint8_t>(reference[byte]))
                          << " actual="
                          << int(std::to_integer<uint8_t>(last[byte])) << "\n";
                break;
              }
            throw std::runtime_error(
                std::string("Ordinary/uniform GPU pixels differ: ") + label);
          }
        }
        std::cerr << "R32 ordinary/uniform GPU512pixels+queries " << label
                  << ": PASS\n";
      };
      for (uint32_t color : {0xffff0000u, 0xff000000u}) {
        call(MGR_GFX_DEVICE, 37, {device, 0, r32_surface});
        call(MGR_GFX_DEVICE, 43, {device, 0, 0, 1, color, 0, 0});
        call(MGR_GFX_DEVICE, 34, {device, r32_surface, 0, copy_surface, 0, 0});
        call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
        call(MGR_GFX_DEVICE, 65, {device, 0, copy_texture});
        call(MGR_GFX_DEVICE, 69, {device, 0, 4, 0});
        compare("fullclear/copy transparent border");
        call(MGR_GFX_DEVICE, 69, {device, 0, 4, 0xffffffff});
        compare("fullclear/copy white border");
      }
      call(MGR_GFX_DEVICE, 28, {device, 32, 16, 114, samples, 0, 0, out, 0});
      auto ms_r32_surface = get(out);
      call(MGR_GFX_DEVICE, 37, {device, 0, ms_r32_surface});
      call(MGR_GFX_DEVICE, 43, {device, 0, 0, 1, 0xffff0000, 0, 0});
      call(MGR_GFX_DEVICE, 34, {device, ms_r32_surface, 0, copy_surface, 0, 0});
      call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
      call(MGR_GFX_DEVICE, 65, {device, 0, copy_texture});
      compare("actual-MSAA-resolve provenance");
      call(MGR_GFX_DEVICE, 37, {device, 0, r32_surface});
      std::array<int32_t, 4> rectangle{0, 0, 16, 16};
      call(MGR_GFX_DEVICE, 43,
           {device, 1, low.copy(rectangle), 1, 0xffff0000, 0, 0});
      call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
      call(MGR_GFX_DEVICE, 65, {device, 0, r32_texture});
      compare("partial-clear invalidation");
      for (uint32_t write_mask : {0u, 15u}) {
        call(MGR_GFX_DEVICE, 37, {device, 0, r32_surface});
        call(MGR_GFX_DEVICE, 43, {device, 0, 0, 1, 0xffff0000, 0, 0});
        call(MGR_GFX_DEVICE, 65, {device, 0, tex});
        call(MGR_GFX_DEVICE, 107, {device, ps});
        call(MGR_GFX_DEVICE, 57, {device, 168, write_mask});
        call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
        call(MGR_GFX_DEVICE, 57, {device, 168, 15});
        call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
        call(MGR_GFX_DEVICE, 65, {device, 0, r32_texture});
        compare(write_mask ? "draw-write invalidation"
                           : "write-mask0 preserves uniform");
      }
    } else {
      std::cerr << "Uniform shader fixture absent; specialization GPU compare "
                   "not exercised\n";
    }
    if (std::ifstream(ubo_directory + "/smoke.vso")) {
      use_ubo_fixture = true;
      auto ubo_code = [&](const char *name) {
        auto bytes = read_file(ubo_directory + name);
        auto address = low.allocate(bytes.size());
        std::memcpy(reinterpret_cast<void *>(uintptr_t(address)), bytes.data(),
                    bytes.size());
        return address;
      };
      call(MGR_GFX_DEVICE, 91, {device, ubo_code("/smoke.vso"), out});
      uint32_t ordinary_def_vs = get(out);
      offer_ubo_variant = true;
      call(MGR_GFX_DEVICE, 91, {device, ubo_code("/smoke.vso"), out});
      uint32_t overlay_def_vs = get(out);
      call(MGR_GFX_DEVICE, 106, {device, ubo_code("/smoke.pso"), out});
      uint32_t def_ps = get(out);
      call(MGR_GFX_DEVICE, 107, {device, def_ps});
      call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
      call(MGR_GFX_DEVICE, 57, {device, 7, 0});
      call(MGR_GFX_DEVICE, 57, {device, 27, 0});
      call(MGR_GFX_DEVICE, 57, {device, 168, 15});
      std::array<uint32_t, 4> api_bits{0x80000000, 0x00000001, 0x7fc12345,
                                       0x7f800000};
      uint32_t api_address = low.copy(api_bits), readback = low.allocate(16);
      call(MGR_GFX_DEVICE, 94, {device, 8, api_address, 1});
      auto assert_api_unchanged = [&] {
        call(MGR_GFX_DEVICE, 95, {device, 8, readback, 1});
        if (std::memcmp(reinterpret_cast<void *>(uintptr_t(readback)),
                        api_bits.data(), 16))
          throw std::runtime_error(
              "DEF overlay modified API constants/raw special bits");
      };
      std::array<float, 4> green_constant{0, 1, 0, 1},
          blue_constant{0, 0, 1, 1};
      call(MGR_GFX_DEVICE, 94, {device, 40, low.copy(green_constant), 1});
      call(MGR_GFX_DEVICE, 94, {device, 42, low.copy(blue_constant), 1});
      for (float offset : {-32.f, 0.f, 2.f, -32.f}) {
        for (auto &vertex : vertices)
          vertex.u = offset;
        call(MGR_GFX_VERTEXBUFFER, 11, {vb, 0, 0, out, 0});
        std::memcpy(reinterpret_cast<void *>(uintptr_t(get(out))),
                    vertices.data(), sizeof(vertices));
        call(MGR_GFX_VERTEXBUFFER, 12, {vb});
        std::vector<std::byte> reference;
        for (uint32_t shader :
             {ordinary_def_vs, overlay_def_vs, ordinary_def_vs}) {
          call(MGR_GFX_DEVICE, 92, {device, shader});
          assert_api_unchanged();
          call(MGR_GFX_DEVICE, 43, {device, 0, 0, 1, 0xff555555, 0, 0});
          call(MGR_GFX_QUERY, 6, {query, 2});
          call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
          call(MGR_GFX_QUERY, 6, {query, 1});
          if (call(MGR_GFX_QUERY, 7, {query, out, 4, 1}) != 0 ||
              get(out) != 512)
            throw std::runtime_error("DEF overlay changed draw coverage");
          call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
          ++valid_presents;
          assert_api_unchanged();
          if (reference.empty())
            reference = last;
          else if (reference != last)
            throw std::runtime_error(
                "DEF hit/miss ordinary/overlay pixels differ");
          std::array<uint8_t, 4> expected =
              offset < 0    ? std::array<uint8_t, 4>{191, 128, 64, 255}
              : offset == 0 ? std::array<uint8_t, 4>{0, 255, 0, 255}
                            : std::array<uint8_t, 4>{255, 0, 0, 255};
          for (size_t byte = 0; byte < last.size(); ++byte)
            if (std::abs(int(std::to_integer<uint8_t>(last[byte])) -
                         expected[byte % 4]) > 1)
              throw std::runtime_error("DEF GPU fixture unexpected color");
        }
      }
      call(MGR_GFX_DEVICE, 92, {device, vs});
      call(MGR_GFX_DEVICE, 107, {device, ps});
      use_ubo_fixture = false;
      std::cerr << "DEF signed-hit/miss GPU512pixels+coverage, shader "
                   "switches, API special bits: PASS\n";
    } else
      std::cerr << "DEF UBO fixture absent; GPU equivalence not exercised\n";
    if (shadow_requested) {
      auto bytes = read_file(shadow_directory + "/shadow.pso");
      auto bytecode = low.allocate(bytes.size());
      std::memcpy(reinterpret_cast<void *>(uintptr_t(bytecode)), bytes.data(),
                  bytes.size());
      use_shadow_fixture = true;
      offer_shadow_variant = false;
      call(MGR_GFX_DEVICE, 106, {device, bytecode, out});
      auto shadow_ordinary = get(out);
      offer_shadow_variant = true;
      offer_shadow_bounds = false;
      call(MGR_GFX_DEVICE, 106, {device, bytecode, out});
      auto shadow_candidate_no_bounds = get(out);
      offer_shadow_bounds = true;
      call(MGR_GFX_DEVICE, 106, {device, bytecode, out});
      auto shadow_candidate = get(out);
      call(MGR_GFX_DEVICE, 23, {device, 32, 16, 1, 1, 114, 0, out, 0});
      auto r32_texture = get(out);
      call(MGR_GFX_TEXTURE, 18, {r32_texture, 0, out});
      auto r32_surface = get(out);
      call(MGR_GFX_DEVICE, 37, {device, 0, r32_surface});
      call(MGR_GFX_DEVICE, 43, {device, 0, 0, 1, 0xffff0000, 0, 0});
      call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
      call(MGR_GFX_DEVICE, 65, {device, 0, r32_texture});
      call(MGR_GFX_DEVICE, 29, {device, 32, 16, 75, 0, 0, 0, out, 0});
      call(MGR_GFX_DEVICE, 39, {device, get(out)});
      call(MGR_GFX_DEVICE, 57, {device, 7, 0});
      call(MGR_GFX_DEVICE, 57, {device, 14, 0});
      call(MGR_GFX_DEVICE, 57, {device, 52, 1});
      call(MGR_GFX_DEVICE, 57, {device, 53, 1});
      call(MGR_GFX_DEVICE, 57, {device, 54, 1});
      call(MGR_GFX_DEVICE, 57, {device, 58, 255});
      call(MGR_GFX_DEVICE, 57, {device, 59, 255});
      call(MGR_GFX_DEVICE, 57, {device, 174, 0});
      call(MGR_GFX_DEVICE, 57, {device, 185, 0});
      call(MGR_GFX_DEVICE, 69, {device, 0, 1, 3});
      call(MGR_GFX_DEVICE, 69, {device, 0, 2, 3});
      call(MGR_GFX_DEVICE, 69, {device, 0, 5, 1});
      call(MGR_GFX_DEVICE, 69, {device, 0, 6, 1});
      std::array<float, 4> ones{1, 1, 1, 1}, base{.25f, .5f, .75f, 1}, zero{},
          nan_branch{.125f, 0, 0, 0};
      call(MGR_GFX_DEVICE, 109, {device, 60, low.copy(ones), 1});
      call(MGR_GFX_DEVICE, 109, {device, 70, low.copy(base), 1});
      call(MGR_GFX_DEVICE, 109, {device, 71, low.copy(zero), 1});
      call(MGR_GFX_DEVICE, 109, {device, 72, low.copy(nan_branch), 1});
      for (auto &vertex : vertices) {
        vertex.u = .25f;
        vertex.v = .25f;
      }
      call(MGR_GFX_VERTEXBUFFER, 11, {vb, 0, 0, out, 0});
      std::memcpy(reinterpret_cast<void *>(uintptr_t(get(out))),
                  vertices.data(), sizeof(vertices));
      call(MGR_GFX_VERTEXBUFFER, 12, {vb});
      using Bank = std::array<std::array<uint32_t, 4>, 6>;
      constexpr std::array<uint32_t, 6> registers{10, 11, 28, 29, 31, 34};
      auto set_bank = [&](const Bank &bank) {
        for (size_t index = 0; index < registers.size(); ++index)
          call(MGR_GFX_DEVICE, 109,
               {device, registers[index], low.copy(bank[index]), 1});
      };
      auto check_bank = [&](const Bank &bank) {
        auto pointer = low.allocate(16);
        for (size_t index = 0; index < registers.size(); ++index) {
          call(MGR_GFX_DEVICE, 110, {device, registers[index], pointer, 1});
          if (std::memcmp(reinterpret_cast<void *>(uintptr_t(pointer)),
                          bank[index].data(), 16))
            throw std::runtime_error(
                "Shadow zero specialization mutated Get/Set/API bits");
        }
      };
      struct Case {
        const char *name;
        Bank bank;
        bool hit;
        std::array<uint32_t, 4> bounds{0x7f800000, 0, 0x3f800000, 0x3d000000};
        bool bounds_hit = true, bounds_case = false;
      };
      std::vector<Case> cases{{"hit", {}, true},
                              {"minus-zero", {}, false},
                              {"hit-again", {}, true},
                              {"changed", {}, false},
                              {"hit-after-change", {}, true},
                              {"NaN", {}, false},
                              {"hit-after-NaN", {}, true},
                              {"defined-discard", {}, false},
                              {"bounds-y-minus-zero", {}, true},
                              {"bounds-y-positive", {}, true},
                              {"bounds-z-zero", {}, true},
                              {"bounds-z-negative", {}, true},
                              {"bounds-y-NaN", {}, true},
                              {"bounds-z-NaN", {}, true},
                              {"bounds-hit-again", {}, true},
                              {"bounds-preserve-XW", {}, true}};
      cases[1].bank[1][0] = 0x80000000;
      cases[3].bank[2][1] = 0x3e800000;
      cases[5].bank[4][2] = 0x7fc01234;
      cases[7].bank[0][0] = 0x3f000000;
      cases[7].bank[5][0] = 0xbf000000;
      cases[8].bounds[1] = 0x80000000;
      cases[9].bounds[1] = 0x3e800000;
      cases[10].bounds[2] = 0;
      cases[11].bounds[2] = 0xbf000000;
      cases[12].bounds[1] = 0x7fc01234;
      cases[13].bounds[2] = 0x7fc05678;
      cases[15].bounds[0] = 0x7fc0abcd;
      cases[15].bounds[3] = 0x3d800000;
      for (size_t i = 8; i < cases.size(); ++i) {
        cases[i].bounds_case = true;
        cases[i].bounds_hit = i >= 14;
      }
      auto set_bounds = [&](const std::array<uint32_t, 4> &bounds) {
        call(MGR_GFX_DEVICE, 109, {device, 184, low.copy(bounds), 1});
      };
      auto check_bounds = [&](const std::array<uint32_t, 4> &bounds) {
        auto pointer = low.allocate(16);
        call(MGR_GFX_DEVICE, 110, {device, 184, pointer, 1});
        if (std::memcmp(reinterpret_cast<void *>(uintptr_t(pointer)),
                        bounds.data(), 16))
          throw std::runtime_error(
              "Shadow bounds specialization mutated c184 API bits");
      };
      ShadowZeroSpy specializations(d);
      for (const auto &test : cases) {
        std::vector<std::byte> reference;
        uint32_t reference_coverage = 0, reference_stencil = 0;
        for (uint32_t shader :
             {shadow_ordinary, shadow_candidate_no_bounds, shadow_candidate}) {
          set_bank(test.bank);
          check_bank(test.bank);
          set_bounds(test.bounds);
          check_bounds(test.bounds);
          call(MGR_GFX_DEVICE, 107, {device, shader});
          call(MGR_GFX_DEVICE, 57, {device, 168, 15});
          call(MGR_GFX_DEVICE, 57, {device, 56, 8});
          call(MGR_GFX_DEVICE, 57, {device, 55, 7});
          call(MGR_GFX_DEVICE, 57, {device, 57, 0});
          call(MGR_GFX_DEVICE, 43,
               {device, 0, 0, 7, 0xff181818, std::bit_cast<uint32_t>(1.f), 0});
          call(MGR_GFX_QUERY, 6, {query, 2});
          call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
          call(MGR_GFX_QUERY, 6, {query, 1});
          // Invert the gate in live API state after enqueue. Only the immutable
          // original draw snapshot may decide SpecId300 and its UBO contents.
          Bank live{};
          if (test.bounds_case)
            live = test.bank;
          else if (test.hit)
            live[0] = {0x3f000000, 0x80000000, 0x7fc04321, 0x7f800000};
          auto live_bounds = test.bounds;
          live_bounds[1] = (test.hit && test.bounds_hit) ? 0x3e800000 : 0;
          live_bounds[2] = (test.hit && test.bounds_hit) ? 0 : 0x3f800000;
          set_bank(live);
          check_bank(live);
          set_bounds(live_bounds);
          check_bounds(live_bounds);
          auto binds = specializations.bound.size();
          if (call(MGR_GFX_QUERY, 7, {query, out, 4, 1}) != 0)
            throw std::runtime_error("Shadow zero GPU result missing");
          uint32_t coverage = get(out);
          if (specializations.bound.size() != binds + 1 ||
              specializations.bound.back().cascade !=
                  (shader != shadow_ordinary && test.hit) ||
              specializations.bound.back().bounds !=
                  (shader == shadow_candidate && test.hit && test.bounds_hit))
            throw std::runtime_error(
                "Actual shadow zero pipeline gate/snapshot/cache mismatch");
          check_bank(live);
          check_bounds(live_bounds);
          call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
          ++valid_presents;
          auto actual_pixels = last;
          // Test surviving-fragment stencil increments without changing color.
          call(MGR_GFX_DEVICE, 107, {device, ps});
          call(MGR_GFX_DEVICE, 109, {device, 0, low.copy(ones), 1});
          call(MGR_GFX_DEVICE, 57, {device, 168, 0});
          call(MGR_GFX_DEVICE, 57, {device, 56, 3});
          call(MGR_GFX_DEVICE, 57, {device, 55, 1});
          call(MGR_GFX_DEVICE, 57, {device, 57, 1});
          call(MGR_GFX_QUERY, 6, {query, 2});
          call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
          call(MGR_GFX_QUERY, 6, {query, 1});
          if (call(MGR_GFX_QUERY, 7, {query, out, 4, 1}) != 0)
            throw std::runtime_error("Shadow zero stencil result missing");
          uint32_t stencil = get(out);
          check_bank(live);
          check_bounds(live_bounds);
          if (stencil != coverage)
            throw std::runtime_error(
                "Shadow zero discard/stencil side effects differ");
          if (shader == shadow_ordinary) {
            reference = actual_pixels;
            reference_coverage = coverage;
            reference_stencil = stencil;
          } else if (reference != actual_pixels ||
                     reference_coverage != coverage ||
                     reference_stencil != stencil) {
            std::cerr << "Shadow mismatch " << test.name << " bounds_control="
                      << (shader == shadow_candidate ? "enabled" : "forced_off")
                      << " coverage=" << reference_coverage << '/' << coverage
                      << " stencil=" << reference_stencil << '/' << stencil
                      << "\n";
            for (size_t byte = 0; byte < reference.size(); ++byte)
              if (reference[byte] != actual_pixels[byte]) {
                std::cerr << "pixel=" << byte / 4 << " channel=" << byte % 4
                          << " original="
                          << int(std::to_integer<uint8_t>(reference[byte]))
                          << " candidate="
                          << int(std::to_integer<uint8_t>(actual_pixels[byte]))
                          << "\n";
                break;
              }
            throw std::runtime_error(
                std::string("Shadow zero ordinary/candidate GPU mismatch: ") +
                test.name);
          }
        }
        std::cerr << "Shadow zero " << test.name
                  << " actualGPU512pixels/query/stencil/API snapshot + "
                     "SpecId300/301 gates: PASS\n";
      }
      use_shadow_fixture = false;
      call(MGR_GFX_DEVICE, 107, {device, ps});
      call(MGR_GFX_DEVICE, 57, {device, 168, 15});
      call(MGR_GFX_DEVICE, 57, {device, 52, 0});
    }
    // Proven identical offscreen clears must not split an unrelated active
    // drawing pass. Initialize real R32/depth content before the measured
    // group.
    call(MGR_GFX_DEVICE, 23, {device, 32, 16, 1, 1, 114, 0, out, 0});
    auto repeated_texture = get(out);
    call(MGR_GFX_TEXTURE, 18, {repeated_texture, 0, out});
    auto repeated_surface = get(out);
    call(MGR_GFX_DEVICE, 29, {device, 32, 16, 75, 0, 0, 0, out, 0});
    auto auxiliary_depth = get(out);
    call(MGR_GFX_DEVICE, 29, {device, 32, 16, 75, 0, 0, 0, out, 0});
    auto drawing_depth = get(out);
    call(MGR_GFX_DEVICE, 37, {device, 0, repeated_surface});
    call(MGR_GFX_DEVICE, 43, {device, 0, 0, 1, 0xffff0000, 0, 0});
    call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
    call(MGR_GFX_DEVICE, 39, {device, auxiliary_depth});
    call(MGR_GFX_DEVICE, 43,
         {device, 0, 0, 6, 0, std::bit_cast<uint32_t>(1.f), 7});
    call(MGR_GFX_DEVICE, 39, {device, drawing_depth});
    call(MGR_GFX_DEVICE, 43,
         {device, 0, 0, 7, 0xff000000, std::bit_cast<uint32_t>(1.f), 0});
    call(MGR_GFX_QUERY, 6, {query, 2});
    call(MGR_GFX_QUERY, 6, {query, 1});
    if (call(MGR_GFX_QUERY, 7, {query, out, 4, 1}) != 0 || get(out))
      throw std::runtime_error("Clear proof initialization failed");
    call(MGR_GFX_DEVICE, 107, {device, ps});
    call(MGR_GFX_DEVICE, 65, {device, 0, repeated_texture});
    call(MGR_GFX_DEVICE, 69, {device, 0, 1, 3});
    call(MGR_GFX_DEVICE, 69, {device, 0, 2, 3});
    call(MGR_GFX_DEVICE, 57, {device, 7, 0});
    call(MGR_GFX_DEVICE, 57, {device, 14, 0});
    call(MGR_GFX_DEVICE, 57, {device, 174, 0});
    call(MGR_GFX_DEVICE, 57, {device, 52, 1});
    call(MGR_GFX_DEVICE, 57, {device, 53, 1});
    call(MGR_GFX_DEVICE, 57, {device, 54, 1});
    call(MGR_GFX_DEVICE, 57, {device, 55, 7});
    call(MGR_GFX_DEVICE, 57, {device, 56, 8});
    call(MGR_GFX_DEVICE, 57, {device, 57, 0});
    call(MGR_GFX_DEVICE, 57, {device, 58, 255});
    call(MGR_GFX_DEVICE, 57, {device, 59, 255});
    call(MGR_GFX_DEVICE, 57, {device, 185, 0});
    call(MGR_GFX_DEVICE, 57, {device, 168, 15});
    call(MGR_GFX_DEVICE, 109, {device, 0, cr, 1});
    auto exact_query = [&](uint32_t expected) {
      if (call(MGR_GFX_QUERY, 7, {query, out, 4, 1}) != 0 ||
          get(out) != expected)
        throw std::runtime_error(
            "Idempotent clear depth/stencil/query mismatch");
    };
    auto skip_passes = query_spy.passes;
    call(MGR_GFX_QUERY, 6, {query, 2});
    for (uint32_t draw = 0; draw < 4; ++draw) {
      call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
      if (draw != 3) {
        call(MGR_GFX_DEVICE, 37, {device, 0, repeated_surface});
        call(MGR_GFX_DEVICE, 43, {device, 0, 0, 1, 0xffff0000, 0, 0});
        call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
        call(MGR_GFX_DEVICE, 39, {device, auxiliary_depth});
        call(MGR_GFX_DEVICE, 43,
             {device, 0, 0, 2, 0, std::bit_cast<uint32_t>(1.f), 0});
        call(MGR_GFX_DEVICE, 39, {device, drawing_depth});
      }
    }
    call(MGR_GFX_QUERY, 6, {query, 1});
    exact_query(4 * 512);
    if (query_spy.passes != skip_passes + 1)
      throw std::runtime_error(
          "Idempotent offscreen clears split drawing pass");
    call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
    ++valid_presents;
    for (size_t byte = 0; byte < last.size(); ++byte) {
      std::array<uint8_t, 4> expected{0, 0, 255, 255};
      if (std::to_integer<uint8_t>(last[byte]) != expected[byte % 4])
        throw std::runtime_error("Idempotent clear pixels differ");
    }
    call(MGR_GFX_DEVICE, 57, {device, 168, 0});
    call(MGR_GFX_DEVICE, 57, {device, 55, 1});
    call(MGR_GFX_DEVICE, 57, {device, 56, 3});
    call(MGR_GFX_DEVICE, 57, {device, 57, 4});
    call(MGR_GFX_QUERY, 6, {query, 2});
    call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
    call(MGR_GFX_QUERY, 6, {query, 1});
    exact_query(512);
    call(MGR_GFX_DEVICE, 39, {device, auxiliary_depth});
    call(MGR_GFX_DEVICE, 57, {device, 7, 1});
    call(MGR_GFX_DEVICE, 57, {device, 23, 2});
    call(MGR_GFX_DEVICE, 57, {device, 57, 7});
    call(MGR_GFX_QUERY, 6, {query, 2});
    call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
    call(MGR_GFX_QUERY, 6, {query, 1});
    exact_query(512);
    // A partial clear is deliberately not elided and invalidates full-image
    // proof, even when its value happens to equal prior content.
    call(MGR_GFX_DEVICE, 39, {device, drawing_depth});
    call(MGR_GFX_DEVICE, 57, {device, 7, 0});
    call(MGR_GFX_DEVICE, 57, {device, 52, 0});
    std::array<int32_t, 4> partial_clear{0, 0, 16, 16};
    skip_passes = query_spy.passes;
    call(MGR_GFX_QUERY, 6, {query, 2});
    call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
    call(MGR_GFX_DEVICE, 37, {device, 0, repeated_surface});
    call(MGR_GFX_DEVICE, 43,
         {device, 1, low.copy(partial_clear), 1, 0xffff0000, 0, 0});
    call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
    call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
    call(MGR_GFX_QUERY, 6, {query, 1});
    exact_query(1024);
    if (query_spy.passes != skip_passes + 3)
      throw std::runtime_error("Partial color clear was elided");
    // Actual depth writes must invalidate clear metadata before another same
    // value clear. The following LESS test distinguishes1fromwritten0.5.
    call(MGR_GFX_DEVICE, 39, {device, auxiliary_depth});
    call(MGR_GFX_DEVICE, 57, {device, 7, 1});
    call(MGR_GFX_DEVICE, 57, {device, 14, 1});
    call(MGR_GFX_DEVICE, 57, {device, 23, 4});
    skip_passes = query_spy.passes;
    call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
    call(MGR_GFX_DEVICE, 43,
         {device, 0, 0, 2, 0, std::bit_cast<uint32_t>(1.f), 0});
    call(MGR_GFX_DEVICE, 57, {device, 14, 0});
    call(MGR_GFX_DEVICE, 57, {device, 23, 2});
    call(MGR_GFX_QUERY, 6, {query, 2});
    call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
    call(MGR_GFX_QUERY, 6, {query, 1});
    exact_query(512);
    if (query_spy.passes != skip_passes + 3)
      throw std::runtime_error("Depth-writing draw retained false clear proof");
    // Stencil-only clear is never skipped by a depth proof. Repeating depth1
    // afterwards must retain the new stencil2 and actual depth contents.
    call(MGR_GFX_DEVICE, 43, {device, 0, 0, 4, 0, 0, 2});
    call(MGR_GFX_DEVICE, 43,
         {device, 0, 0, 2, 0, std::bit_cast<uint32_t>(1.f), 0});
    call(MGR_GFX_DEVICE, 57, {device, 52, 1});
    call(MGR_GFX_DEVICE, 57, {device, 56, 3});
    call(MGR_GFX_DEVICE, 57, {device, 57, 2});
    call(MGR_GFX_QUERY, 6, {query, 2});
    call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
    call(MGR_GFX_QUERY, 6, {query, 1});
    exact_query(512);
    call(MGR_GFX_DEVICE, 57, {device, 52, 0});
    call(MGR_GFX_DEVICE, 57, {device, 7, 0});
    call(MGR_GFX_DEVICE, 57, {device, 168, 15});
    call(MGR_GFX_DEVICE, 65, {device, 0, tex});
    std::cerr << "Idempotent R32/depth clears "
                 "preserve512pixels/stencil/depth/queries,4drawsoneRP; "
                 "partial/depthwrite guards: PASS\n";
    // Compare the actual-copy baseline (query boundaries make every saved
    // image observable to the conservative planner) with one immutable query
    // around four draws. Both execute every draw and retain the final copy.
    call(MGR_GFX_DEVICE, 23, {device, 32, 16, 1, 1, 21, 0, out, 0});
    auto saved_texture = get(out);
    call(MGR_GFX_TEXTURE, 18, {saved_texture, 0, out});
    auto saved_surface = get(out);
    std::vector<std::byte> copy_reference;
    for (bool grouped : {false, true}) {
      call(MGR_GFX_DEVICE, 37, {device, 0, repeated_surface});
      call(MGR_GFX_DEVICE, 43, {device, 0, 0, 1, 0xffff0000, 0, 0});
      call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
      call(MGR_GFX_DEVICE, 39, {device, auxiliary_depth});
      call(MGR_GFX_DEVICE, 43,
           {device, 0, 0, 6, 0, std::bit_cast<uint32_t>(1.f), 7});
      call(MGR_GFX_DEVICE, 39, {device, drawing_depth});
      call(MGR_GFX_DEVICE, 43,
           {device, 0, 0, 7, 0xff000000, std::bit_cast<uint32_t>(1.f), 0});
      call(MGR_GFX_QUERY, 6, {query, 2});
      call(MGR_GFX_QUERY, 6, {query, 1});
      exact_query(0);
      call(MGR_GFX_DEVICE, 65, {device, 0, repeated_texture});
      call(MGR_GFX_DEVICE, 57, {device, 7, 0});
      call(MGR_GFX_DEVICE, 57, {device, 14, 0});
      call(MGR_GFX_DEVICE, 57, {device, 52, 1});
      call(MGR_GFX_DEVICE, 57, {device, 55, 7});
      call(MGR_GFX_DEVICE, 57, {device, 56, 8});
      call(MGR_GFX_DEVICE, 57, {device, 168, 15});
      call(MGR_GFX_DEVICE, 109, {device, 0, cr, 1});
      auto passes_before = query_spy.passes;
      auto blits_before = query_spy.blits;
      auto resolves_before = query_spy.resolves;
      uint32_t total_samples = 0;
      if (grouped)
        call(MGR_GFX_QUERY, 6, {query, 2});
      for (uint32_t draw = 0; draw < 4; ++draw) {
        if (!grouped)
          call(MGR_GFX_QUERY, 6, {query, 2});
        call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
        if (!grouped)
          call(MGR_GFX_QUERY, 6, {query, 1});
        call(MGR_GFX_DEVICE, 34,
             {device, backbuffer, 0, saved_surface, 0, 0});
        if (draw != 3) {
          call(MGR_GFX_DEVICE, 37, {device, 0, repeated_surface});
          call(MGR_GFX_DEVICE, 43, {device, 0, 0, 1, 0xffff0000, 0, 0});
          call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
          call(MGR_GFX_DEVICE, 39, {device, auxiliary_depth});
          call(MGR_GFX_DEVICE, 43,
               {device, 0, 0, 2, 0, std::bit_cast<uint32_t>(1.f), 0});
          call(MGR_GFX_DEVICE, 39, {device, drawing_depth});
        }
        if (!grouped) {
          exact_query(512);
          total_samples += get(out);
        }
      }
      if (grouped) {
        call(MGR_GFX_QUERY, 6, {query, 1});
        exact_query(2048);
        total_samples = get(out);
      }
      if (total_samples != 2048 ||
          query_spy.passes - passes_before != (grouped ? 1u : 4u) ||
          query_spy.blits - blits_before != (grouped ? 1u : 4u) ||
          query_spy.resolves != resolves_before) {
        std::cerr << "Dead-copy grouped=" << grouped
                  << " passes=" << query_spy.passes - passes_before
                  << " blits=" << query_spy.blits - blits_before
                  << " resolves=" << query_spy.resolves - resolves_before
                  << " samples=" << total_samples << '\n';
        throw std::runtime_error("Dead-copy actual pass/blit/query mismatch");
      }
      call(MGR_GFX_DEVICE, 34,
           {device, saved_surface, 0, backbuffer, 0, 0});
      call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
      ++valid_presents;
      if (!grouped)
        copy_reference = last;
      else if (copy_reference != last)
        throw std::runtime_error("Dead-copy final saved pixels differ");
      for (size_t byte = 0; byte < last.size(); ++byte) {
        std::array<uint8_t, 4> expected{0, 0, 255, 255};
        if (std::to_integer<uint8_t>(last[byte]) != expected[byte % 4])
          throw std::runtime_error("Dead-copy final pixels not red");
      }
      call(MGR_GFX_DEVICE, 57, {device, 168, 0});
      call(MGR_GFX_DEVICE, 57, {device, 55, 1});
      call(MGR_GFX_DEVICE, 57, {device, 56, 3});
      call(MGR_GFX_DEVICE, 57, {device, 57, 4});
      call(MGR_GFX_QUERY, 6, {query, 2});
      call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
      call(MGR_GFX_QUERY, 6, {query, 1});
      exact_query(512);
      call(MGR_GFX_DEVICE, 39, {device, auxiliary_depth});
      call(MGR_GFX_DEVICE, 57, {device, 7, 1});
      call(MGR_GFX_DEVICE, 57, {device, 23, 2});
      call(MGR_GFX_DEVICE, 57, {device, 57, 7});
      call(MGR_GFX_QUERY, 6, {query, 2});
      call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
      call(MGR_GFX_QUERY, 6, {query, 1});
      exact_query(512);
      call(MGR_GFX_DEVICE, 39, {device, drawing_depth});
    }
    // An intermediate actual sampler read retains the old destination, even
    // when this draw masks color writes; a partial overwrite cannot prove death.
    for (bool sampled_read : {true, false}) {
      call(MGR_GFX_DEVICE, 57, {device, 7, 0});
      call(MGR_GFX_DEVICE, 57, {device, 52, 0});
      call(MGR_GFX_DEVICE, 57, {device, 168, 0});
      call(MGR_GFX_DEVICE, 65, {device, 0, repeated_texture});
      auto blits_before = query_spy.blits;
      call(MGR_GFX_QUERY, 6, {query, 2});
      call(MGR_GFX_DEVICE, 34,
           {device, backbuffer, 0, saved_surface, 0, 0});
      if (sampled_read) {
        call(MGR_GFX_DEVICE, 65, {device, 0, saved_texture});
        call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
        call(MGR_GFX_DEVICE, 65, {device, 0, repeated_texture});
        call(MGR_GFX_DEVICE, 34,
             {device, backbuffer, 0, saved_surface, 0, 0});
      } else {
        auto partial = low.copy(partial_clear);
        call(MGR_GFX_DEVICE, 34,
             {device, backbuffer, partial, saved_surface, partial, 0});
      }
      call(MGR_GFX_QUERY, 6, {query, 1});
      exact_query(sampled_read ? 512 : 0);
      if (query_spy.blits != blits_before + 2)
        throw std::runtime_error("Dead-copy reader/partial guard removed copy");
      call(MGR_GFX_DEVICE, 34,
           {device, saved_surface, 0, backbuffer, 0, 0});
      call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
      ++valid_presents;
      if (last != copy_reference)
        throw std::runtime_error("Dead-copy guard saved pixels differ");
    }
    // The same allocation/extent proof permits dead complete MSAA resolves.
    call(MGR_GFX_DEVICE, 37, {device, 0, multisampled});
    call(MGR_GFX_DEVICE, 39, {device, 0});
    call(MGR_GFX_DEVICE, 43, {device, 0, 0, 1, 0xff00ff00, 0, 0});
    auto resolves_before = query_spy.resolves;
    auto blits_before = query_spy.blits;
    call(MGR_GFX_QUERY, 6, {query, 2});
    for (int copy = 0; copy < 3; ++copy)
      call(MGR_GFX_DEVICE, 34,
           {device, multisampled, 0, saved_surface, 0, 0});
    call(MGR_GFX_QUERY, 6, {query, 1});
    exact_query(0);
    if (query_spy.resolves != resolves_before + 1 ||
        query_spy.blits != blits_before)
      throw std::runtime_error("Dead full resolves not eliminated exactly");
    call(MGR_GFX_DEVICE, 34,
         {device, saved_surface, 0, backbuffer, 0, 0});
    call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
    ++valid_presents;
    for (size_t byte = 0; byte < last.size(); ++byte) {
      std::array<uint8_t, 4> expected{0, 255, 0, 255};
      if (std::to_integer<uint8_t>(last[byte]) != expected[byte % 4])
        throw std::runtime_error("Dead-resolve final pixels not green");
    }
    call(MGR_GFX_DEVICE, 39, {device, drawing_depth});
    std::cerr << "Dead-copy final512pixels/depth/stencil/query2048: "
                 "4draws1pass1blit versus4passes4blits; sampler/partial guards: PASS\n";
    // Queries beginning/ending between draws must count only their own
    // draws while the whole group stays in one actual native render pass.
    call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
    call(MGR_GFX_DEVICE, 57, {device, 7, 0});
    call(MGR_GFX_DEVICE, 57, {device, 52, 0});
    call(MGR_GFX_DEVICE, 57, {device, 174, 1});
    call(MGR_GFX_DEVICE, 57, {device, 168, 15});
    call(MGR_GFX_DEVICE, 107, {device, ps});
    call(MGR_GFX_DEVICE, 65, {device, 0, tex});
    call(MGR_GFX_DEVICE, 69, {device, 0, 1, 1});
    call(MGR_GFX_DEVICE, 69, {device, 0, 2, 1});
    auto make_query = [&] {
      call(MGR_GFX_DEVICE, 118, {device, 9, out});
      return get(out);
    };
    auto qa = make_query(), qb = make_query(), qe = make_query(),
         qr = make_query();
    auto draw_stripe = [&](int32_t first, int32_t last, uint32_t constants) {
      std::array<int32_t, 4> rectangle{first, 0, last, 16};
      call(MGR_GFX_DEVICE, 75, {device, low.copy(rectangle)});
      call(MGR_GFX_DEVICE, 109, {device, 0, constants, 1});
      call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
    };
    auto result = [&](uint32_t q, uint32_t expected, uint32_t flags) {
      auto status=call(MGR_GFX_QUERY, 7, {q, out, 4, flags});
      const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
      while(status==1 && std::chrono::steady_clock::now()<deadline) {
        std::this_thread::yield();
        status=call(MGR_GFX_QUERY,7,{q,out,4,0});
      }
      if (status != 0 || get(out) != expected) {
        std::cerr<<"Query result status="<<status<<" actual="<<get(out)
                 <<" expected="<<expected<<" query="<<q<<'\n';
        throw std::runtime_error(
            "Query boundary/sequential/reissue result mismatch");
      }
    };
    uint32_t pass_before = query_spy.passes, begin_before = query_spy.begins;
    uint32_t slots_before = query_spy.reset_slots;
    draw_stripe(0, 8, cr); // Unqueried preceding draw opens the shared pass.
    call(MGR_GFX_QUERY, 6, {qa, 2});
    draw_stripe(8, 16, cg);
    call(MGR_GFX_QUERY, 6, {qa, 1});
    call(MGR_GFX_QUERY, 6, {qb, 2});
    draw_stripe(16, 24, cr);
    call(MGR_GFX_QUERY, 6, {qb, 1});
    call(MGR_GFX_QUERY, 6, {qe, 2});
    call(MGR_GFX_QUERY, 6, {qe, 1}); // Empty but inside a live pass.
    draw_stripe(24, 32, cg);         // Must not contribute to the ended query.
    call(MGR_GFX_QUERY, 6, {qr, 2});
    draw_stripe(0, 2, cr); // Old version32 samples, new version64 below.
    call(MGR_GFX_QUERY, 6, {qr, 1});
    call(MGR_GFX_QUERY, 6, {qr, 2}); // Independent pool/version before flush.
    draw_stripe(4, 8, cg);
    call(MGR_GFX_QUERY, 6, {qr, 1});
    if (call(MGR_GFX_QUERY, 7, {qa, out, 4, 0}) != 1)
      throw std::runtime_error(
          "Unsubmitted shared-pass query must return S_FALSE");
    result(qa, 128, 1);
    result(qb, 128, 0);
    result(qe, 0, 0);
    result(qr, 64, 0);
    // Four one-draw versions reserve two slots each; the empty in-pass
    // query reserves one. Unrelated operations must not inflate every pool.
    if (query_spy.reset_slots - slots_before != 9)
      throw std::runtime_error("Per-query segment reservations overallocated");
    if (query_spy.passes != pass_before + 1 ||
        query_spy.begins != begin_before + 5 ||
        query_spy.begins != query_spy.ends)
      throw std::runtime_error(
          "Query boundaries split pass or unbalanced segments");
    // Empty query outside a pass allocates no hardware segment.
    call(MGR_GFX_QUERY, 6, {qe, 2});
    call(MGR_GFX_QUERY, 6, {qe, 1});
    result(qe, 0, 1);
    if (query_spy.passes != pass_before + 1 ||
        query_spy.begins != begin_before + 5)
      throw std::runtime_error("Outside-pass empty query invented a segment");
    call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
    ++valid_presents;
    for (uint32_t y = 0; y < 16; ++y)
      for (uint32_t x = 0; x < 32; ++x) {
        bool is_red = x < 4 || (x >= 16 && x < 24);
        std::array<uint8_t, 4> expected =
            is_red ? std::array<uint8_t, 4>{0, 0, 128, 255}
                   : std::array<uint8_t, 4>{0, 64, 0, 255};
        for (size_t channel = 0; channel < 4; ++channel)
          if (abs(int(std::to_integer<uint8_t>(
                      last[(y * 32 + x) * 4 + channel])) -
                  expected[channel]) > 1)
            throw std::runtime_error(
                "Shared-pass query boundary pixels differ");
      }
    // Copy ends a real pass; the logical query may then END outside a pass.
    call(MGR_GFX_DEVICE, 28, {device, 32, 16, 21, 0, 0, 0, out, 0});
    auto copy_target = get(out);
    pass_before = query_spy.passes;
    begin_before = query_spy.begins;
    call(MGR_GFX_QUERY, 6, {qa, 2});
    draw_stripe(0, 32, cg);
    call(MGR_GFX_DEVICE, 34, {device, backbuffer, 0, copy_target, 0, 0});
    call(MGR_GFX_QUERY, 6, {qa, 1});
    result(qa, 512, 1);
    if (query_spy.passes != pass_before + 1 ||
        query_spy.begins != begin_before + 1 ||
        query_spy.begins != query_spy.ends)
      throw std::runtime_error("Query end after copy produced invalid segment");
    std::cerr << "Shared pass query boundaries/sequential/empty/reissue/copy "
                 "+512pixels: PASS\n";
    // Real game frames contain hundreds of sequential visibility queries.
    // Keep all result versions alive across another flush and a reissue, so
    // pool sharing cannot overwrite a delayed result or destroy a sibling pool.
    {
      constexpr uint32_t query_count = 256;
      const char *setting = std::getenv("MGR_NATIVE_QUERY_POOL_BATCH");
      const bool batched = !(setting && std::strcmp(setting, "0") == 0);
      std::vector<uint32_t> delayed;
      for (uint32_t index = 0; index < query_count; ++index)
        delayed.push_back(make_query());
      const auto creates_before = query_spy.occlusion_pools;
      const auto resets_before = query_spy.occlusion_resets;
      const auto slots_before_many = query_spy.reset_slots;
      const auto begins_before_many = query_spy.begins;
      const auto passes_before_many = query_spy.passes;
      const auto history_before = query_spy.occlusion_history.size();
      call(MGR_GFX_DEVICE, 57, {device, 27, 0});
      call(MGR_GFX_DEVICE, 43, {device, 0, 0, 1, 0xff000000, 0, 0});
      for (uint32_t index = 0; index < query_count; ++index) {
        call(MGR_GFX_QUERY, 6, {delayed[index], 2});
        draw_stripe(0, int32_t(index % 32 + 1), cg);
        call(MGR_GFX_QUERY, 6, {delayed[index], 1});
      }
      if (call(MGR_GFX_QUERY, 7, {delayed[0], out, 4, 0}) != 1)
        throw std::runtime_error("Delayed unsubmitted query became available");
      result(delayed.back(), 512, 1);
      const uint32_t first_pools = batched ? 1 : query_count;
      if (query_spy.occlusion_pools - creates_before != first_pools ||
          query_spy.occlusion_resets - resets_before != first_pools ||
          query_spy.reset_slots - slots_before_many != 2 * query_count ||
          query_spy.begins - begins_before_many != query_count ||
          query_spy.passes - passes_before_many != 1)
        throw std::runtime_error("Many-query create/reset/slot/pass counts differ");
      const VkQueryPool kept_pool = query_spy.occlusion_history.back();

      // Reissuing the first query replaces only its version. All remaining
      // versions still own their original ranges in the previous flush's pool.
      call(MGR_GFX_QUERY, 6, {delayed[0], 2});
      draw_stripe(0, 3, cg);
      call(MGR_GFX_QUERY, 6, {delayed[0], 1});
      result(delayed[0], 48, 1);
      if (query_spy.occlusion_pools - creates_before != first_pools + 1 ||
          query_spy.occlusion_resets - resets_before != first_pools + 1 ||
          !query_spy.pool_types.contains(kept_pool))
        throw std::runtime_error("Query reissue lost prior pool ownership");
      for (uint32_t index = query_count; --index > 0;)
        result(delayed[index], (index % 32 + 1) * 16, 0);
      call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
      ++valid_presents;
      for (size_t pixel = 0; pixel < 512; ++pixel) {
        constexpr std::array<uint8_t, 4> expected{0, 64, 0, 255};
        for (uint32_t channel = 0; channel < 4; ++channel)
          if (std::to_integer<uint8_t>(last[pixel * 4 + channel]) != expected[channel])
            throw std::runtime_error("Many-query actual GPU pixels changed");
      }
      auto release_query = [&](uint32_t object) {
        const auto id = reinterpret_cast<const MgrGraphicsObject *>(uintptr_t(object))->id;
        game.release(MGR_GFX_QUERY, id);
        low.free(object);
      };
      for (uint32_t index = 1; index + 1 < query_count; ++index)
        release_query(delayed[index]);
      if (!query_spy.pool_types.contains(kept_pool))
        throw std::runtime_error("Last delayed query no longer owns its pool");
      release_query(delayed.back());
      if (query_spy.pool_types.contains(kept_pool))
        throw std::runtime_error("Final delayed query did not release shared pool");
      release_query(delayed.front());
      for (size_t index = history_before; index < query_spy.occlusion_history.size(); ++index)
        if (query_spy.pool_types.contains(query_spy.occlusion_history[index]))
          throw std::runtime_error("Query pool leaked after all versions retired");
      std::cerr << "Many-query pool batching:256sequential PRECISE queries, "
                << first_pools << "pools/resets in first flush,512reserved slots, "
                   "delayed reverse results/reissue/last-owner destruction,512GPU pixels: PASS\n";
    }
    // Multiple CPU updates of one texture before a flush must keep each draw's
    // immutable version. Mutating CPU backing again after the last queued draw
    // must not affect either GPU upload. Both versions share one submit.
    std::array<float, 4> white{1, 1, 1, 1};
    auto cw = low.copy(white);
    auto write_texel = [&](uint32_t color) {
      call(MGR_GFX_TEXTURE, 19, {tex, 0, lock, 0, 0});
      *reinterpret_cast<uint32_t *>(uintptr_t(get(lock + 4))) = color;
      call(MGR_GFX_TEXTURE, 20, {tex, 0});
    };
    call(MGR_GFX_DEVICE, 57, {device, 27, 0});
    call(MGR_GFX_QUERY, 6, {qa, 2});
    write_texel(0xffff0000);
    draw_stripe(0, 16, cw);
    write_texel(0xff00ff00);
    draw_stripe(16, 32, cw);
    write_texel(0xff0000ff); // Not referenced by any queued draw.
    call(MGR_GFX_QUERY, 6, {qa, 1});
    result(qa, 512, 1);
    call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
    ++valid_presents;
    for (uint32_t y = 0; y < 16; ++y)
      for (uint32_t x = 0; x < 32; ++x) {
        std::array<uint8_t, 4> expected =
            x < 16 ? std::array<uint8_t, 4>{0, 0, 255, 255}
                   : std::array<uint8_t, 4>{0, 255, 0, 255};
        for (size_t channel = 0; channel < 4; ++channel)
          if (std::to_integer<uint8_t>(last[(y * 32 + x) * 4 + channel]) !=
              expected[channel])
            throw std::runtime_error(
                "Deferred texture version snapshot changed");
      }
    std::cerr << "Deferred texture versions/CPU overwrite "
                 "+512pixels/512samples: PASS\n";
    // Depth-less draws sharing color targets and sample count must remain in an
    // active depth render pass rather than splitting/reloading, while mixed
    // MSRTSS sample counts or attachment sampling must keep separate passes.
    {
      auto frag_bytes = read_file(directory + "/smoke.frag.spv");
      std::vector<uint32_t> frag_words(frag_bytes.size() / 4);
      std::memcpy(frag_words.data(), frag_bytes.data(), frag_bytes.size());
      auto ps_usage = analyze_shader_constants(frag_words, 1);
      if (ps_usage.full || ps_usage.total_bytes != 16 ||
          ps_usage.spans.size() != 1 || ps_usage.spans[0].offset != 0 ||
          ps_usage.spans[0].size != 16)
        throw std::runtime_error(
            "Sparse SPIR-V constant span analysis mismatch on smoke.frag");
    }
    call(MGR_GFX_DEVICE, 23, {device, 1, 1, 1, 0, 21, 1, out, 0});
    auto tex_a = get(out);
    call(MGR_GFX_DEVICE, 23, {device, 1, 1, 1, 0, 21, 1, out, 0});
    auto tex_b = get(out);
    auto set_solid_tex = [&](uint32_t texture_id, uint32_t argb_color) {
      call(MGR_GFX_TEXTURE, 19, {texture_id, 0, lock, 0, 0});
      *reinterpret_cast<uint32_t *>(uintptr_t(get(lock + 4))) = argb_color;
      call(MGR_GFX_TEXTURE, 20, {texture_id, 0});
    };
    set_solid_tex(tex_a, 0xffffffff);
    set_solid_tex(tex_b, 0xff0000ff);
    call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
    call(MGR_GFX_DEVICE, 39, {device, drawing_depth});
    call(MGR_GFX_DEVICE, 43,
         {device, 0, 0, 7, 0xff000000, std::bit_cast<uint32_t>(1.0f), 0});
    call(MGR_GFX_DEVICE, 57, {device, 52, 0});
    call(MGR_GFX_DEVICE, 57, {device, 23, 8}); // D3DCMP_ALWAYS
    call(MGR_GFX_DEVICE, 57, {device, 14, 1});
    call(MGR_GFX_DEVICE, 57, {device, 7, 1});
    pass_before = query_spy.passes;
    call(MGR_GFX_DEVICE, 65, {device, 0, tex_a});
    draw_stripe(0, 16, cr); // With depth test=1, dynamic UBO + sampler tex_a.
    call(MGR_GFX_DEVICE, 57, {device, 7, 0});
    call(MGR_GFX_DEVICE, 57, {device, 14, 0});
    draw_stripe(8, 24, cg); // Depth test=0, same tex_a (descriptor cache hit).
    call(MGR_GFX_DEVICE, 65, {device, 0, tex_b});
    draw_stripe(16, 24, cw); // Depth test=0, switched tex_b (cache miss -> hit).
    call(MGR_GFX_DEVICE, 57, {device, 7, 1});
    call(MGR_GFX_DEVICE, 57, {device, 14, 1});
    draw_stripe(24, 32, cw); // Back to depth test=1, same tex_b.
    call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
    ++valid_presents;
    if (query_spy.passes != pass_before + 1)
      throw std::runtime_error(
          "Depth-less draws unexpectedly split matching depth render pass");
    for (uint32_t y = 0; y < 16; ++y)
      for (uint32_t x = 0; x < 32; ++x) {
        std::array<uint8_t, 4> expected =
            x < 8    ? std::array<uint8_t, 4>{0, 0, 255, 255}
            : x < 16 ? std::array<uint8_t, 4>{0, 255, 0, 255}
                     : std::array<uint8_t, 4>{255, 0, 0, 255};
        for (size_t channel = 0; channel < 4; ++channel)
          if (std::to_integer<uint8_t>(last[(y * 32 + x) * 4 + channel]) !=
              expected[channel])
            throw std::runtime_error(
                "Merged depth-less / cached descriptor draw pixels differ");
      }
    if (d.caps.multisampled_to_single) {
      call(MGR_GFX_DEVICE, 29, {device, 32, 16, 75, samples, 0, 0, out, 0});
      auto ms_guard_depth = get(out);
      call(MGR_GFX_DEVICE, 39, {device, ms_guard_depth});
      call(MGR_GFX_DEVICE, 43,
           {device, 0, 0, 7, 0xff000000, std::bit_cast<uint32_t>(1.0f), 0});
      call(MGR_GFX_DEVICE, 57, {device, 7, 1});
      pass_before = query_spy.passes;
      draw_stripe(0, 16, cr);  // MSRTSS samples pass
      call(MGR_GFX_DEVICE, 57, {device, 7, 0});
      call(MGR_GFX_DEVICE, 57, {device, 14, 0});
      draw_stripe(16, 24, cg); // 1x depth-less draw must NOT merge into MSRTSS!
      call(MGR_GFX_DEVICE, 57, {device, 7, 1});
      draw_stripe(24, 32, cr); // Back to MSRTSS samples pass
      call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
      ++valid_presents;
      if (query_spy.passes != pass_before + 3)
        throw std::runtime_error(
            "1x depth-less draw illegally merged with MSRTSS pass");
      call(MGR_GFX_DEVICE, 39, {device, drawing_depth});
    }
    call(MGR_GFX_DEVICE, 57, {device, 7, 0});
    call(MGR_GFX_DEVICE, 57, {device, 14, 0});
    call(MGR_GFX_DEVICE, 57, {device, 23, 4});
    std::cerr << "Depth-less same-target pass merge, MSRTSS guard, dynamic "
                 "UBO spans, sampler descriptor cache: PASS\n";
    // Snapshot pixels must survive subsequent writes to the source. The first
    // arbitrary sampled reader ends the fused renderpass before that read.
    for (bool full_copy : {true, false}) {
      call(MGR_GFX_DEVICE, 65, {device, 0, tex_a});
      call(MGR_GFX_DEVICE, 39, {device, drawing_depth});
      call(MGR_GFX_DEVICE, 57, {device, 7, 1});
      call(MGR_GFX_DEVICE, 57, {device, 14, 1});
      call(MGR_GFX_DEVICE, 43,
           {device, 0, 0, 7, 0xff000000, std::bit_cast<uint32_t>(1.f), 7});
      auto copies_before = query_spy.blits;
      auto subpasses_before = query_spy.subpass_changes;
      draw_stripe(0, 32, cr);
      std::array<int32_t, 4> partial{0, 0, 16, 16};
      auto region = full_copy ? 0u : low.copy(partial);
      call(MGR_GFX_DEVICE, 34,
           {device, backbuffer, region, saved_surface, region, 0});
      call(MGR_GFX_DEVICE, 57, {device, 14, 0});
      draw_stripe(0, 16, cg);
      call(MGR_GFX_DEVICE, 65, {device, 0, saved_texture});
      draw_stripe(16, 32, cw);
      call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
      ++valid_presents;
      const char *setting = std::getenv("MGR_NATIVE_SNAPSHOT_SUBPASS");
      bool fused = full_copy && !(setting && !std::strcmp(setting, "0"));
      if (query_spy.blits != copies_before + (fused ? 0u : 1u) ||
          query_spy.subpass_changes != subpasses_before + (fused ? 2u : 0u))
        throw std::runtime_error("Snapshot copy/subpass scheduling mismatch");
      for (uint32_t y = 0; y < 16; ++y)
        for (uint32_t x = 0; x < 32; ++x) {
          std::array<uint8_t, 4> expected = x < 16
              ? std::array<uint8_t, 4>{0, 255, 0, 255}
              : std::array<uint8_t, 4>{0, 0, 255, 255};
          for (size_t c = 0; c < 4; ++c)
            if (std::to_integer<uint8_t>(last[(y * 32 + x) * 4 + c]) != expected[c])
              throw std::runtime_error("Snapshot pixels or depth preservation differ");
        }
    }
    call(MGR_GFX_DEVICE, 65, {device, 0, tex_a});
    std::cerr << "Snapshot subpasses: exact saved color, changed source, "
                 "depth retention, sampled-reader boundary, partial guard: PASS\n";
    // Query markers terminate the planned continuation even though they do
    // not themselves draw. Close the fused renderpass before handling them.
    for (bool empty_query : {false, true}) {
      call(MGR_GFX_DEVICE, 65, {device, 0, tex_a});
      call(MGR_GFX_DEVICE, 39, {device, drawing_depth});
      call(MGR_GFX_DEVICE, 57, {device, 7, 1});
      call(MGR_GFX_DEVICE, 57, {device, 14, 1});
      call(MGR_GFX_DEVICE, 43,
           {device, 0, 0, 7, 0xff000000, std::bit_cast<uint32_t>(1.f), 7});
      auto subpasses_before = query_spy.subpass_changes;
      auto copies_before = query_spy.blits;
      draw_stripe(0, 32, cr);
      call(MGR_GFX_DEVICE, 34,
           {device, backbuffer, 0, saved_surface, 0, 0});
      call(MGR_GFX_DEVICE, 57, {device, 14, 0});
      draw_stripe(0, 16, cg);
      call(MGR_GFX_QUERY, 6, {qa, 2});
      if (empty_query)
        call(MGR_GFX_QUERY, 6, {qa, 1});
      call(MGR_GFX_DEVICE, 65, {device, 0, saved_texture});
      draw_stripe(16, 32, cw);
      if (!empty_query)
        call(MGR_GFX_QUERY, 6, {qa, 1});
      call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
      ++valid_presents;
      result(qa, empty_query ? 0 : 256, 1);
      const char *setting = std::getenv("MGR_NATIVE_SNAPSHOT_SUBPASS");
      bool fused = !(setting && !std::strcmp(setting, "0"));
      if (query_spy.subpass_changes != subpasses_before + (fused ? 2u : 0u) ||
          query_spy.blits != copies_before + (fused ? 0u : 1u))
        throw std::runtime_error("Snapshot query-boundary scheduling differs");
      for (uint32_t y = 0; y < 16; ++y)
        for (uint32_t x = 0; x < 32; ++x) {
          std::array<uint8_t, 4> expected = x < 16
              ? std::array<uint8_t, 4>{0, 255, 0, 255}
              : std::array<uint8_t, 4>{0, 0, 255, 255};
          for (size_t c = 0; c < 4; ++c)
            if (std::to_integer<uint8_t>(last[(y * 32 + x) * 4 + c]) != expected[c])
              throw std::runtime_error("Snapshot query-boundary pixels differ");
        }
    }
    std::cerr << "Snapshot query boundary: sampled consumer after active/empty "
                 "query markers, exact 256/0 samples and pixels: PASS\n";
    // The game samples the scene copy immediately, with no independent draw
    // that could form a third subpass. Exercise both policies/cache revisits,
    // a query marker at that boundary, and a copy ending the submitted frame.
    // Consumer depth EQUAL and stencil EQUAL test actual stored aspects too.
    auto before_tail_vertices = vertices;
    vertices[0].u = vertices[0].v = 0;
    vertices[1].u = 2; vertices[1].v = 0;
    vertices[2].u = 0; vertices[2].v = 2;
    call(MGR_GFX_VERTEXBUFFER, 11, {vb, 0, 0, out, 0});
    std::memcpy(reinterpret_cast<void *>(uintptr_t(get(out))),
                vertices.data(), sizeof(vertices));
    call(MGR_GFX_VERTEXBUFFER, 12, {vb});
    std::array<std::vector<std::byte>, 4> tail_control_pixels;
    const bool qcom_supported = std::find(d.caps.extensions.begin(),
        d.caps.extensions.end(), VK_QCOM_RENDER_PASS_SHADER_RESOLVE_EXTENSION_NAME) !=
        d.caps.extensions.end();
    auto tail_red = low.copy(std::array<float, 4>{1, .25f, .125f, .25f});
    auto tail_green = low.copy(std::array<float, 4>{.125f, 1, .75f, .75f});
    for (auto [tail, qcom] : {std::pair{false, false}, {true, false},
                              {true, true}, {true, false}, {false, false}, {true, true}}) {
      auto timestamp_pools = query_spy.timestamp_pools;
      {
        std::ofstream request(profile_requests.path);
        request << (tail ? "snap-tail-on\n" : "snap-tail-off\n");
      }
      while (presents % 60) {
        call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
        ++valid_presents;
      }
      call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
      ++valid_presents;
      if (access(profile_requests.path.c_str(), F_OK) == 0 ||
          query_spy.timestamp_pools != timestamp_pools)
        throw std::runtime_error("Snapshot tail policy polling/timestamps differ");
      {
        std::ofstream request(profile_requests.path);
        request << (qcom ? "snap-qcom-on\n" : "snap-qcom-off\n");
      }
      while (presents % 60) {
        call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
        ++valid_presents;
      }
      call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
      ++valid_presents;
      if (access(profile_requests.path.c_str(), F_OK) == 0 ||
          query_spy.timestamp_pools != timestamp_pools)
        throw std::runtime_error("Snapshot resolve policy polling/timestamps differ");
      for (uint32_t boundary : {0u, 1u, 2u, 3u}) {
        call(MGR_GFX_DEVICE, 65, {device, 0, tex_a});
        call(MGR_GFX_DEVICE, 39, {device, drawing_depth});
        call(MGR_GFX_DEVICE, 57, {device, 7, 1});
        call(MGR_GFX_DEVICE, 57, {device, 14, 1});
        call(MGR_GFX_DEVICE, 57, {device, 23, 8}); // depth ALWAYS
        call(MGR_GFX_DEVICE, 57, {device, 52, 1});
        call(MGR_GFX_DEVICE, 57, {device, 53, 1});
        call(MGR_GFX_DEVICE, 57, {device, 54, 1});
        call(MGR_GFX_DEVICE, 57, {device, 55, 3}); // stencil REPLACE
        call(MGR_GFX_DEVICE, 57, {device, 56, 8});
        call(MGR_GFX_DEVICE, 57, {device, 57, 7});
        call(MGR_GFX_DEVICE, 57, {device, 58, 255});
        call(MGR_GFX_DEVICE, 57, {device, 59, 255});
        call(MGR_GFX_DEVICE, 43,
             {device, 0, 0, 7, 0xff000000, std::bit_cast<uint32_t>(1.f), 0});
        auto subpasses_before = query_spy.subpass_changes;
        auto resolves_before = query_spy.shader_resolve_passes;
        auto copies_before = query_spy.blits;
        // Seven draws including the copy exceed Turnip's fewer-than-five
        // draw shortcut, so prefer_gmem can exercise the tiled resolve too.
        for (uint32_t repeat = 0; repeat < 3; ++repeat) {
          draw_stripe(0, 16, tail_red);
          draw_stripe(16, 32, tail_green);
        }
        if (boundary == 3) {
          // Keep the right half from the previous frame. A transient QCOM
          // producer must seed this LOAD content before its partial draw.
          call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
          ++valid_presents;
          draw_stripe(0, 16, tail_red);
        }
        call(MGR_GFX_DEVICE, 34,
             {device, backbuffer, 0, saved_surface, 0, 0});
        if (boundary == 2) {
          call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
          ++valid_presents;
        }
        if (boundary == 1) {
          call(MGR_GFX_QUERY, 6, {qe, 2});
          call(MGR_GFX_QUERY, 6, {qe, 1});
        }
        call(MGR_GFX_DEVICE, 65, {device, 0, saved_texture});
        call(MGR_GFX_DEVICE, 57, {device, 14, 0});
        call(MGR_GFX_DEVICE, 57, {device, 23, 3}); // depth EQUAL
        call(MGR_GFX_DEVICE, 57, {device, 55, 1}); // stencil KEEP
        call(MGR_GFX_DEVICE, 57, {device, 56, 3}); // stencil EQUAL7
        if (boundary == 0)
          draw_stripe(0, 32, cw); // Direct sampled reader, before any marker.
        call(MGR_GFX_QUERY, 6, {qa, 2});
        draw_stripe(0, 32, cw);
        call(MGR_GFX_QUERY, 6, {qa, 1});
        call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
        ++valid_presents;
        result(qa, 512, 1);
        if (boundary == 1)
          result(qe, 0, 1);
        const char *setting = std::getenv("MGR_NATIVE_SNAPSHOT_SUBPASS");
        bool fused = tail && !(setting && !std::strcmp(setting, "0"));
        const bool resolved = fused && qcom && qcom_supported;
        if (query_spy.subpass_changes != subpasses_before +
                (fused ? (resolved && boundary == 3 ? 2u : 1u) : 0u) ||
            query_spy.blits != copies_before + (fused ? 0u : 1u) ||
            query_spy.shader_resolve_passes != resolves_before + (resolved ? 1u : 0u))
          throw std::runtime_error("Two-subpass snapshot scheduling differs");
        // The invented VS samples a cropped/half-pixel shifted UV range.
        // Compare every resulting byte with real CmdCopyImage, including
        // its filtered red/green boundary, rather than assuming 1:1 UVs.
        if (tail_control_pixels[boundary].empty()) {
          if (tail || last.size() != 512 * 4)
            throw std::runtime_error("Snapshot tail baseline absent");
          bool red_seen = false, green_seen = false;
          for (size_t pixel = 0; pixel < 512; ++pixel) {
            red_seen |= last[pixel * 4 + 2] == std::byte{255};
            green_seen |= last[pixel * 4 + 1] == std::byte{255};
          }
          if (!red_seen || !green_seen)
            throw std::runtime_error("Snapshot tail baseline lacks both source colors");
          tail_control_pixels[boundary] = last;
        } else if (last != tail_control_pixels[boundary]) {
          throw std::runtime_error("Two-subpass snapshot color/depth/stencil differs");
        }
      }
    }
    call(MGR_GFX_DEVICE, 65, {device, 0, tex_a});
    call(MGR_GFX_DEVICE, 57, {device, 52, 0});
    call(MGR_GFX_DEVICE, 57, {device, 23, 4});
    vertices = before_tail_vertices;
    call(MGR_GFX_VERTEXBUFFER, 11, {vb, 0, 0, out, 0});
    std::memcpy(reinterpret_cast<void *>(uintptr_t(get(out))),
                vertices.data(), sizeof(vertices));
    call(MGR_GFX_VERTEXBUFFER, 12, {vb});
    std::cerr << "Snapshot tail copy/ordinary/QCOM policy revisits: immediate/query/frame boundary, "
                 "all512 color pixels + depth/stencil EQUAL + exact512/0 queries: PASS\n";
    call(MGR_GFX_DEVICE, 23, {device, 32, 16, 1, 0, 21, 0, out, 0});
    auto dynamic_texture = get(out);
    call(MGR_GFX_TEXTURE, 18, {dynamic_texture, 0, out});
    auto dynamic_surface = get(out);
    call(MGR_GFX_DEVICE, 57, {device, 7, 0});
    call(MGR_GFX_DEVICE, 57, {device, 14, 0});
    auto update_dynamic_texture = [&](uint32_t color) {
      call(MGR_GFX_TEXTURE, 19, {dynamic_texture, 0, lock, 0, 0});
      auto *data = reinterpret_cast<uint32_t *>(uintptr_t(get(lock + 4)));
      for (uint32_t i = 0; i < 512; ++i)
        data[i] = color;
      call(MGR_GFX_TEXTURE, 20, {dynamic_texture, 0});
    };
    for (uint32_t iteration = 0; iteration < 12; ++iteration) {
      auto allocations_before = query_spy.image_allocations;
      uint32_t first_color = iteration % 2 ? 0xff123456 : 0xff89abcd;
      uint32_t second_color = iteration % 2 ? 0xff765432 : 0xffcba987;
      update_dynamic_texture(first_color);
      call(MGR_GFX_DEVICE, 65, {device, 0, dynamic_texture});
      draw_stripe(0, 16, cw);
      call(MGR_GFX_DEVICE, 34,
           {device, dynamic_surface, 0, saved_surface, 0, 0});
      update_dynamic_texture(second_color);
      draw_stripe(16, 32, cw);
      call(MGR_GFX_DEVICE, 65, {device, 0, saved_texture});
      draw_stripe(0, 16, cw);
      call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
      ++valid_presents;
      const char *setting = std::getenv("MGR_NATIVE_VERSION_CACHE");
      bool cached = !(setting && !std::strcmp(setting, "0"));
      if (cached && iteration >= 3 &&
          query_spy.image_allocations != allocations_before)
        throw std::runtime_error("Retired texture versions still allocate images");
      for (uint32_t y = 0; y < 16; ++y)
        for (uint32_t x = 0; x < 32; ++x) {
          auto color = x < 16 ? first_color : second_color;
          for (uint32_t c = 0; c < 4; ++c)
            if (std::to_integer<uint8_t>(last[(y * 32 + x) * 4 + c]) !=
                ((color >> (c * 8)) & 255))
              throw std::runtime_error("Pinned copy/update texture versions differ");
        }
    }
    std::cerr << "Retired texture version reuse: 12frames, zero image creation "
                 "after warmup, immutable copy source and two CPU writes: PASS\n";
    // CRI's dynamic alpha plane uses D3DFMT_A8. Its one-byte payload must
    // sample as white RGB with the original alpha, including intermediate
    // values and retired allocation reuse across successive video frames.
    call(MGR_GFX_DEVICE, 23, {device, 7, 2, 1, 512, 28, 0, out, 0});
    auto alpha_texture = get(out);
    call(MGR_GFX_DEVICE, 57, {device, 7, 0});
    call(MGR_GFX_DEVICE, 57, {device, 14, 0});
    call(MGR_GFX_DEVICE, 57, {device, 15, 0});
    call(MGR_GFX_DEVICE, 57, {device, 27, 0});
    call(MGR_GFX_DEVICE, 57, {device, 52, 0});
    call(MGR_GFX_DEVICE, 57, {device, 168, 15});
    call(MGR_GFX_DEVICE, 57, {device, 194, 0});
    call(MGR_GFX_DEVICE, 69, {device, 0, 11, 0});
    std::array<uint8_t, 6> alpha_values{0, 1, 127, 128, 254, 255};
    for (uint32_t iteration = 0; iteration < 12; ++iteration) {
      auto value = alpha_values[iteration % alpha_values.size()];
      call(MGR_GFX_TEXTURE, 19, {alpha_texture, 0, lock, 0, 0});
      if (get(lock) != 7)
        throw std::runtime_error("A8 LockRect pitch is not one byte per texel");
      std::memset(reinterpret_cast<void *>(uintptr_t(get(lock + 4))), value, 14);
      call(MGR_GFX_TEXTURE, 20, {alpha_texture, 0});
      call(MGR_GFX_DEVICE, 65, {device, 0, alpha_texture});
      draw_stripe(0, 32, cw);
      call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
      ++valid_presents;
      for (uint32_t pixel = 0; pixel < 512; ++pixel) {
        std::array<uint8_t, 4> expected{255, 255, 255, value};
        for (uint32_t channel = 0; channel < 4; ++channel)
          if (std::to_integer<uint8_t>(last[pixel * 4 + channel]) != expected[channel])
            throw std::runtime_error("Dynamic A8 sampled RGBA swizzle or update differs");
      }
    }
    std::cerr << "Dynamic A8 texture: one-byte 7x2 LockRect/upload, exact white "
                 "RGB and alpha0/1/127/128/254/255 across12frames: PASS\n";
    // Resident static texture shadows must not consume scarce PE32 addresses.
    // The logical CPU payload is >10x this enforced guest resource budget.
    {
      const size_t baseline = resource_live, previous_limit = resource_limit;
      const size_t frees_before = resource_frees;
      constexpr uint32_t width = 256, height = 128, count = 16;
      constexpr size_t bytes_per_texture = width * height * 4;
      resource_limit = baseline + 192 * 1024;
      resource_peak = baseline;
      std::vector<uint32_t> residents;
      auto release_resource = [&](uint32_t kind, uint32_t object) {
        const auto id = reinterpret_cast<const MgrGraphicsObject *>(uintptr_t(object))->id;
        game.release(kind, id);
        low.free(object);
      };
      auto pattern = [](uint32_t texture, uint32_t x, uint32_t y) {
        return 0xff000000u | (((texture * 17 + x) & 255) << 16) |
               (((texture * 29 + y) & 255) << 8) | ((x * 3 + y * 5) & 255);
      };
      for (uint32_t index = 0; index < count; ++index) {
        call(MGR_GFX_DEVICE, 23,
             {device, width, height, 1, 0, 21, 1, out, 0});
        auto object = get(out);
        residents.push_back(object);
        call(MGR_GFX_TEXTURE, 19, {object, 0, lock, 0, 0});
        if (get(lock) != width * 4 || resource_live != baseline + bytes_per_texture)
          throw std::runtime_error("Static texture transient pitch/budget differs");
        const auto address = get(lock + 4);
        auto *pixels = reinterpret_cast<uint32_t *>(uintptr_t(address));
        for (uint32_t y = 0; y < height; ++y)
          for (uint32_t x = 0; x < width; ++x)
            pixels[y * width + x] = pattern(index, x, y);
        call(MGR_GFX_TEXTURE, 20, {object, 0});
        if (resource_live != baseline || low.allocations.contains(address))
          throw std::runtime_error("Resident static texture retained guest lock bytes");
      }
      const auto partial_rect = low.copy(std::array<int32_t, 4>{13, 7, 201, 100});
      for (uint32_t index = 0; index < count; ++index)
        for (const bool partial : {false, true}) {
          call(MGR_GFX_TEXTURE, 19,
               {residents[index], 0, lock, partial ? partial_rect : 0, 0x10});
          const uint32_t pitch = get(lock), address = get(lock + 4);
          if (pitch != width * 4)
            throw std::runtime_error("Static READONLY partial lock changed full row pitch");
          const uint32_t x0 = partial ? 13 : 0, y0 = partial ? 7 : 0;
          const uint32_t x1 = partial ? 201 : width, y1 = partial ? 100 : height;
          for (uint32_t y = y0; y < y1; ++y)
            for (uint32_t x = x0; x < x1; ++x)
              if (*reinterpret_cast<const uint32_t *>(
                      uintptr_t(address + (y - y0) * pitch + (x - x0) * 4)) !=
                  pattern(index, x, y))
                throw std::runtime_error("Static texture native shadow relock lost exact bytes");
          call(MGR_GFX_TEXTURE, 20, {residents[index], 0});
          if (resource_live != baseline)
            throw std::runtime_error("Static READONLY unlock retained guest bytes");
        }

      // Face/mip identities and partial offsets survive the same transient path.
      call(MGR_GFX_DEVICE, 25, {device, 64, 4, 0, 21, 1, out, 0});
      const auto cube = get(out);
      for (uint32_t face = 0; face < 6; ++face)
        for (uint32_t level = 0; level < 4; ++level) {
          const uint32_t edge = 64 >> level;
          call(MGR_GFX_CUBE, 19, {cube, face, level, lock, 0, 0});
          if (get(lock) != edge * 4)
            throw std::runtime_error("Cube mip LockRect pitch differs");
          auto *pixels = reinterpret_cast<uint32_t *>(uintptr_t(get(lock + 4)));
          for (uint32_t y = 0; y < edge; ++y)
            for (uint32_t x = 0; x < edge; ++x)
              pixels[y * edge + x] = pattern(face * 4 + level, x, y);
          call(MGR_GFX_CUBE, 20, {cube, face, level});
          if (resource_live != baseline)
            throw std::runtime_error("Cube mip retained guest bytes after unlock");
        }
      const auto cube_rect = low.copy(std::array<int32_t, 4>{1, 2, 7, 8});
      for (uint32_t face = 0; face < 6; ++face)
        for (uint32_t level = 0; level < 4; ++level) {
          const uint32_t edge = 64 >> level;
          for (const bool partial : {false, true}) {
            call(MGR_GFX_CUBE, 19,
                 {cube, face, level, lock, partial ? cube_rect : 0, 0x10});
            const uint32_t pitch = get(lock), address = get(lock + 4);
            if (pitch != edge * 4)
              throw std::runtime_error("Cube relock pitch differs");
            const uint32_t x0 = partial ? 1 : 0, y0 = partial ? 2 : 0;
            const uint32_t x1 = partial ? 7 : edge, y1 = partial ? 8 : edge;
            for (uint32_t y = y0; y < y1; ++y)
              for (uint32_t x = x0; x < x1; ++x)
                if (*reinterpret_cast<const uint32_t *>(
                        uintptr_t(address + (y - y0) * pitch + (x - x0) * 4)) !=
                    pattern(face * 4 + level, x, y))
                  throw std::runtime_error("Cube face/mip native shadow bytes differ");
            call(MGR_GFX_CUBE, 20, {cube, face, level});
          }
        }
      call(MGR_GFX_CUBE, 18, {cube, 2, 1, out});
      const auto cube_surface = get(out);
      call(MGR_GFX_SURFACE, 13, {cube_surface, lock, 0, 0x10});
      if (get(lock) != 32 * 4 ||
          get(get(lock + 4) + (11 * 32 + 9) * 4) != pattern(9, 9, 11))
        throw std::runtime_error("Cube surface alias READONLY lock differs");
      call(MGR_GFX_SURFACE, 14, {cube_surface});
      release_resource(MGR_GFX_SURFACE, cube_surface);
      release_resource(MGR_GFX_CUBE, cube);

      // Dynamic usage0x200 deliberately retains its guest backing across locks.
      call(MGR_GFX_DEVICE, 23,
           {device, width, height, 1, 0x200, 21, 0, out, 0});
      const auto dynamic = get(out);
      call(MGR_GFX_TEXTURE, 19, {dynamic, 0, lock, 0, 0});
      const auto stable_address = get(lock + 4);
      std::memset(reinterpret_cast<void *>(uintptr_t(stable_address)), 0x7b,
                  bytes_per_texture);
      call(MGR_GFX_TEXTURE, 20, {dynamic, 0});
      if (resource_live != baseline + bytes_per_texture ||
          !low.allocations.contains(stable_address))
        throw std::runtime_error("Dynamic texture lost persistent guest backing");
      call(MGR_GFX_TEXTURE, 19, {dynamic, 0, lock, 0, 0x10});
      if (get(lock + 4) != stable_address || get(stable_address) != 0x7b7b7b7b)
        throw std::runtime_error("Dynamic relock address/data contract changed");
      call(MGR_GFX_TEXTURE, 20, {dynamic, 0});
      release_resource(MGR_GFX_TEXTURE, dynamic);
      if (resource_live != baseline)
        throw std::runtime_error("Dynamic backing not freed on resource destruction");

      // Queue two versions, then overwrite again after both lock pointers have
      // been unmapped. Deferred GPU uploads must retain their own exact bytes.
      auto solid_resident = [&](uint32_t color) {
        call(MGR_GFX_TEXTURE, 19, {residents[0], 0, lock, 0, 0});
        auto *pixels = reinterpret_cast<uint32_t *>(uintptr_t(get(lock + 4)));
        std::fill_n(pixels, width * height, color);
        call(MGR_GFX_TEXTURE, 20, {residents[0], 0});
      };
      call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
      call(MGR_GFX_DEVICE, 65, {device, 0, residents[0]});
      solid_resident(0xffff0000);
      draw_stripe(0, 16, cw);
      solid_resident(0xff00ff00);
      draw_stripe(16, 32, cw);
      solid_resident(0xff0000ff);
      call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
      ++valid_presents;
      for (uint32_t y = 0; y < 16; ++y)
        for (uint32_t x = 0; x < 32; ++x) {
          const std::array<uint8_t, 4> expected = x < 16
              ? std::array<uint8_t, 4>{0, 0, 255, 255}
              : std::array<uint8_t, 4>{0, 255, 0, 255};
          for (uint32_t channel = 0; channel < 4; ++channel)
            if (std::to_integer<uint8_t>(last[(y * 32 + x) * 4 + channel]) !=
                expected[channel])
              throw std::runtime_error("Transient static shadow snapshot GPU pixels differ");
        }
      call(MGR_GFX_DEVICE, 65, {device, 0, alpha_texture});
      for (auto object : residents)
        release_resource(MGR_GFX_TEXTURE, object);
      if (resource_live != baseline || resource_peak > resource_limit ||
          resource_frees < frees_before + 125)
        throw std::runtime_error("Bounded static shadow resource accounting differs");
      resource_limit = previous_limit;
      std::cerr << "Static texture shadows:16live128KiB textures in192KiB guest budget, "
                   "exact full/partial READONLY bytes, all6cube faces/4mips, surface alias, "
                   "dynamic0x200 stable backing, immutable512GPU pixels: PASS\n";
    }
    // Compare restarted indexed strips with separate draws through the normal
    // COM entry point. An actual occlusion query supplies the unbatched GPU
    // reference, including overlapping alpha blends and both cull directions.
    call(MGR_GFX_DEVICE, 23, {device, 2, 1, 1, 0, 21, 1, out, 0});
    auto quad_texture = get(out);
    call(MGR_GFX_TEXTURE, 19, {quad_texture, 0, lock, 0, 0});
    auto *quad_texels = reinterpret_cast<uint32_t *>(uintptr_t(get(lock + 4)));
    quad_texels[0] = 0xffff0000;
    quad_texels[1] = 0xff0000ff;
    call(MGR_GFX_TEXTURE, 20, {quad_texture, 0});
    call(MGR_GFX_DEVICE, 69, {device, 0, 1, 3});
    call(MGR_GFX_DEVICE, 69, {device, 0, 2, 3});
    call(MGR_GFX_DEVICE, 69, {device, 0, 5, 1});
    call(MGR_GFX_DEVICE, 69, {device, 0, 6, 1});
    call(MGR_GFX_DEVICE, 69, {device, 0, 7, 0});
    call(MGR_GFX_DEVICE, 57, {device, 52, 0});
    call(MGR_GFX_DEVICE, 57, {device, 27, 1});
    call(MGR_GFX_DEVICE, 57, {device, 19, 5});
    call(MGR_GFX_DEVICE, 57, {device, 20, 6});
    call(MGR_GFX_DEVICE, 57, {device, 171, 1});
    call(MGR_GFX_DEVICE, 57, {device, 206, 0});
    std::array<float, 4> half_white{1, 1, 1, .5f};
    std::array<float, 4> half_red{1, 0, 0, .5f};
    auto half_white_ptr = low.copy(half_white);
    auto half_red_ptr = low.copy(half_red);
    enum class QuadGuard { None, Constants, Scissor, Texture, Query };
    const char *quad_setting = std::getenv("MGR_NATIVE_BATCH_QUADS");
    bool quads_enabled = !(quad_setting && !std::strcmp(quad_setting, "0"));
    auto render_quads = [&](bool queried, uint32_t cull, QuadGuard guard) {
      call(MGR_GFX_DEVICE, 57, {device, 22, cull});
      call(MGR_GFX_DEVICE, 65, {device, 0, quad_texture});
      call(MGR_GFX_DEVICE, 109, {device, 0, half_white_ptr, 1});
      std::array<int32_t, 4> full_scissor{0, 0, 32, 16};
      call(MGR_GFX_DEVICE, 75, {device, low.copy(full_scissor)});
      call(MGR_GFX_DEVICE, 43, {device, 0, 0, 1, 0, 0, 0});
      auto draws_before = query_spy.draws;
      auto indexed_before = query_spy.indexed_draws;
      if (queried)
        call(MGR_GFX_QUERY, 6, {qa, 2});
      uint32_t count = guard == QuadGuard::None ? 4 : 2;
      for (uint32_t q = 0; q < count; ++q) {
        if (guard == QuadGuard::Constants && q == 1)
          call(MGR_GFX_DEVICE, 109, {device, 0, half_red_ptr, 1});
        if (guard == QuadGuard::Scissor) {
          std::array<int32_t, 4> rectangle{
              int32_t(q * 16), 0, int32_t((q + 1) * 16), 16};
          call(MGR_GFX_DEVICE, 75, {device, low.copy(rectangle)});
        }
        if (guard == QuadGuard::Texture && q == 1)
          call(MGR_GFX_DEVICE, 65, {device, 0, tex_b});
        if (guard == QuadGuard::Query && !queried && q == 1)
          call(MGR_GFX_QUERY, 6, {qa, 2});
        float u = q % 2 ? .75f : .25f;
        std::array<Vertex, 4> quad{{
            {-2, -2, .5f, 1, u, .5f, 0, 0},
            {2, -2, .5f, 1, u, .5f, 0, 0},
            {-2, 2, .5f, 1, u, .5f, 0, 0},
            {2, 2, .5f, 1, u, .5f, 0, 0}}};
        call(MGR_GFX_DEVICE, 83,
             {device, 5, 2, low.copy(quad), sizeof(Vertex)});
      }
      if (queried || guard == QuadGuard::Query)
        call(MGR_GFX_QUERY, 6, {qa, 1});
      call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
      ++valid_presents;
      bool merged = quads_enabled && !queried && guard == QuadGuard::None;
      if (query_spy.draws != draws_before + (merged ? 0u : count) ||
          query_spy.indexed_draws != indexed_before + (merged ? 1u : 0u) ||
          (merged && query_spy.indexed_counts.back() != 19))
        throw std::runtime_error("Quad batching changed actual draw scheduling");
      uint32_t samples = 0;
      if (queried || guard == QuadGuard::Query) {
        if (call(MGR_GFX_QUERY, 7, {qa, out, 4, 1}) != 0)
          throw std::runtime_error("Quad reference query unavailable");
        samples = get(out);
      }
      return samples;
    };
    uint32_t visible_windings = 0;
    for (uint32_t cull : {1u, 2u, 3u}) {
      auto samples = render_quads(true, cull, QuadGuard::None);
      auto reference = last;
      if (samples == 2048)
        ++visible_windings;
      else if (samples != 0)
        throw std::runtime_error("Restarted quad reference coverage differs");
      if (cull == 1) {
        size_t center = (8 * 32 + 16) * 4;
        if (samples != 2048 || last[center + 1] != std::byte{0} ||
            !(last[center] > last[center + 2] && last[center + 2] > std::byte{0}))
          throw std::runtime_error("Quad alpha-blend order reference is invalid");
      }
      render_quads(false, cull, QuadGuard::None);
      if (last != reference)
        throw std::runtime_error("Restarted quad pixels, winding or blend order differ");
    }
    if (visible_windings != 2)
      throw std::runtime_error("Quad cull-direction reference did not distinguish winding");
    for (auto guard : {QuadGuard::Constants, QuadGuard::Scissor,
                       QuadGuard::Texture, QuadGuard::Query}) {
      render_quads(true, 1, guard);
      auto reference = last;
      render_quads(false, 1, guard);
      if (last != reference)
        throw std::runtime_error("Quad batching guard pixels differ");
    }
    call(MGR_GFX_DEVICE, 57, {device, 22, 1});
    call(MGR_GFX_DEVICE, 57, {device, 27, 0});
    call(MGR_GFX_DEVICE, 100, {device, 0, vb, 0, sizeof(Vertex)});
    std::cerr << "Contiguous quad batching: four strips -> one indexed draw, "
                 "exact blend order/culling pixels and samples, "
                 "constant/scissor/texture/query guards: PASS\n";
    {
      struct CapturedStderr {
        std::FILE *file = std::tmpfile();
        int original = -1;
        CapturedStderr() {
          if (!file)
            throw std::runtime_error("Profile log tempfile failed");
          std::fflush(stderr);
          original = dup(STDERR_FILENO);
          if (original < 0 || dup2(fileno(file), STDERR_FILENO) < 0) {
            if (original >= 0)
              close(original);
            std::fclose(file);
            throw std::runtime_error("Profile log capture failed");
          }
        }
        ~CapturedStderr() {
          std::fflush(stderr);
          dup2(original, STDERR_FILENO);
          close(original);
          std::fclose(file);
        }
        std::string text() {
          std::fflush(stderr);
          std::fseek(file, 0, SEEK_END);
          long size = std::ftell(file);
          if (size < 0)
            throw std::runtime_error("Profile log size failed");
          std::rewind(file);
          std::string result(size_t(size), '\0');
          if (std::fread(result.data(), 1, result.size(), file) != result.size())
            throw std::runtime_error("Profile log read failed");
          return result;
        }
      } capture;
      call(MGR_GFX_DEVICE, 65, {device, 0, tex_a});
      call(MGR_GFX_DEVICE, 109, {device, 0, cw, 1});
      auto clean_frame = [&](bool early_query_flush = false) {
        call(MGR_GFX_DEVICE, 43, {device, 0, 0, 1, 0xff000000, 0, 0});
        const auto pools_before_draw = query_spy.timestamp_pools;
        if (early_query_flush)
          call(MGR_GFX_QUERY, 6, {qa, 2});
        draw_stripe(0, 32, cw);
        if (early_query_flush) {
          call(MGR_GFX_QUERY, 6, {qa, 1});
          result(qa, 512, 1);
          if (query_spy.timestamp_pools != pools_before_draw + 1)
            throw std::runtime_error("One-shot profile missed query-driven flush before Present");
        }
        call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
        ++valid_presents;
        for (auto value : last)
          if (value != std::byte{255})
            throw std::runtime_error("One-shot profile changed real GPU pixels");
      };
      auto request = [&](const char *mode) {
        std::ofstream file(profile_requests.path);
        file << mode;
        if (!file)
          throw std::runtime_error("Profile request write failed");
      };
      auto exists = [&] { return access(profile_requests.path.c_str(), F_OK) == 0; };
      auto pools_before = query_spy.timestamp_pools;
      request("invalid\n");
      while (presents % 60)
        clean_frame();
      clean_frame();
      if (!exists() || query_spy.timestamp_pools != pools_before)
        throw std::runtime_error("Invalid request enabled or consumed profiling");
      uint32_t requested = 0;
      for (const char *mode : {"passes\n", "ops\n"}) {
        request(mode);
        while (presents % 60)
          clean_frame();
        if (!exists() || query_spy.timestamp_pools != pools_before + requested)
          throw std::runtime_error("Profile request ran before the frame boundary");
        clean_frame(std::strcmp(mode, "ops\n") == 0);
        ++requested;
        if (exists() || query_spy.timestamp_pools != pools_before + requested)
          throw std::runtime_error("Profile request missed its timestamp batch");
        clean_frame();
        if (query_spy.timestamp_pools != pools_before + requested)
          throw std::runtime_error("One-shot profile continued onto another frame");
      }
      auto log = capture.text();
      auto count = [&](std::string_view needle) {
        size_t occurrences = 0, offset = 0;
        while ((offset = log.find(needle, offset)) != std::string::npos) {
          ++occurrences;
          offset += needle.size();
        }
        return occurrences;
      };
      if (count("[MGR Vulkan PROFILE REQUEST]") != 2 ||
          count("mode=passes instrumented=1 exclude_from_acceptance=1") != 1 ||
          count("mode=ops instrumented=1 exclude_from_acceptance=1") != 1 ||
          log.find("timings=outside_renderpass_spans") == std::string::npos ||
          log.find("timings=top_to_bottom_pipeline_spans") == std::string::npos)
        throw std::runtime_error("One-shot profile log lacks exact mode/acceptance markers");
    }
    std::cerr << "One-shot profile: invalid request retained, passes/ops consumed "
                 "once at eligible frame including query-driven flush before Present, "
                 "two actual timestamp batches, exact "
                 "GPU pixels and exclusion markers: PASS\n";
    {
      // The optional query scheduler changes physical pass boundaries, never
      // logical queries, their PRECISE flags or the draws/results themselves.
      call(MGR_GFX_DEVICE, 92, {device, vs});
      call(MGR_GFX_DEVICE, 107, {device, ps});
      call(MGR_GFX_DEVICE, 86, {device, decl, out});
      call(MGR_GFX_DEVICE, 87, {device, get(out)});
      const std::array<Vertex, 3> full_triangle = {{{-2,-2,.5,1,0,0,0,0},
                                                  {6,-2,.5,1,2,0,0,0},
                                                  {-2,6,.5,1,0,2,0,0}}};
      call(MGR_GFX_VERTEXBUFFER, 11, {vb, 0, 0, out, 0});
      std::memcpy(reinterpret_cast<void *>(uintptr_t(get(out))),
                  full_triangle.data(), sizeof(full_triangle));
      call(MGR_GFX_VERTEXBUFFER, 12, {vb});
      call(MGR_GFX_DEVICE, 100, {device, 0, vb, 0, sizeof(Vertex)});
      set_solid_tex(tex_a, 0xffffffff);
      call(MGR_GFX_DEVICE, 65, {device, 0, tex_a});
      call(MGR_GFX_DEVICE, 47,
           {device, low.copy(TestViewport{0, 0, 32, 16, 0, 1})});
      for (auto [state, value] :
           {std::pair{22u,1u}, {27u,0u}, {174u,0u}, {15u,0u},
            {168u,15u}, {185u,0u}, {206u,0u}, {162u,1u},
            {163u,UINT32_MAX}, {171u,1u}})
        call(MGR_GFX_DEVICE, 57, {device,state,value});
      call(MGR_GFX_DEVICE, 23, {device,32,16,1,1,114,0,out,0});
      const auto policy_texture = get(out);
      call(MGR_GFX_TEXTURE, 18, {policy_texture,0,out});
      const auto policy_surface = get(out);
      call(MGR_GFX_DEVICE, 36, {device,32,16,114,2,out,0});
      const auto policy_readback = get(out);
      call(MGR_GFX_DEVICE, 29, {device,32,16,75,0,0,0,out,0});
      const auto policy_depth = get(out);
      const std::array<uint32_t,3> policy_queries{make_query(),make_query(),make_query()};
      const auto quarter = low.copy(std::array<float,4>{.25f,0,0,1});
      const auto half = low.copy(std::array<float,4>{.5f,0,0,1});
      const auto three_quarters = low.copy(std::array<float,4>{.75f,0,0,1});
      auto draw = [&](uint32_t constants) {
        call(MGR_GFX_DEVICE, 109, {device,0,constants,1});
        call(MGR_GFX_DEVICE, 81, {device,4,0,1});
      };
      auto ordinary_frame = [&] {
        call(MGR_GFX_DEVICE, 37, {device,0,backbuffer});
        call(MGR_GFX_DEVICE, 39, {device,0});
        call(MGR_GFX_DEVICE, 57, {device,7,0});
        call(MGR_GFX_DEVICE, 57, {device,52,0});
        call(MGR_GFX_DEVICE, 43, {device,0,0,1,0xff000000,0,0});
        draw(cg);
        call(MGR_GFX_DEVICE, 17, {device,0,0,0,0});
        ++valid_presents;
      };
      auto policy = [&](uint32_t group_draws) {
        while (presents % 60)
          ordinary_frame();
        const auto timestamps_before = query_spy.timestamp_pools;
        {
          std::ofstream request(profile_requests.path);
          if (group_draws > 1)
            request << "query-group-" << group_draws << '\n';
          else
            request << (group_draws ? "query-small-on\n" : "query-small-off\n");
          if (!request)
            throw std::runtime_error("Query-small request write failed");
        }
        call(MGR_GFX_DEVICE, 57, {device,27,0}); // Poll through real dispatch.
        if (access(profile_requests.path.c_str(), F_OK) == 0 ||
            query_spy.timestamp_pools != timestamps_before)
          throw std::runtime_error("Query policy request not consumed without profiling");
      };
      auto seed = [&] {
        call(MGR_GFX_DEVICE, 37, {device,0,policy_surface});
        call(MGR_GFX_DEVICE, 39, {device,policy_depth});
        for (auto [state,value] :
             {std::pair{7u,1u}, {14u,0u}, {23u,2u}, {52u,1u},
              {53u,1u}, {54u,1u}, {55u,1u}, {56u,3u},
              {57u,7u}, {58u,255u}, {59u,0u}})
          call(MGR_GFX_DEVICE, 57, {device,state,value});
        call(MGR_GFX_DEVICE, 43,
             {device,0,0,7,0xff000000,std::bit_cast<uint32_t>(1.f),7});
        call(MGR_GFX_QUERY, 6, {qa,2});
        call(MGR_GFX_QUERY, 6, {qa,1});
        result(qa,0,1);
      };
      auto raw_r32 = [&] {
        call(MGR_GFX_DEVICE, 32, {device,policy_surface,policy_readback});
        call(MGR_GFX_SURFACE, 13, {policy_readback,lock,0,0x10});
        std::vector<std::byte> bytes(32*16*sizeof(float));
        for (uint32_t y=0;y<16;++y)
          std::memcpy(bytes.data()+y*32*sizeof(float),
                      reinterpret_cast<const void *>(uintptr_t(get(lock+4)+y*get(lock))),
                      32*sizeof(float));
        call(MGR_GFX_SURFACE, 14, {policy_readback});
        return bytes;
      };
      std::map<uint32_t,std::vector<std::byte>> references;
      for (uint32_t group_draws : {0u,1u,2u,3u,4u}) {
        const bool enabled = group_draws != 0;
        policy(group_draws);
        const auto timestamps_before = query_spy.timestamp_pools;
        for (uint32_t independent : {2u,3u}) {
          seed();
          const auto passes_before = query_spy.begun_passes.size();
          const auto draws_before = query_spy.draws;
          for (uint32_t index=0;index<independent;++index) {
            call(MGR_GFX_QUERY, 6, {policy_queries[index],2});
            draw(index ? half : quarter);
            if (index==1) {
              // The late writer must be included in this physical pass's
              // store analysis, even with intervening logical query markers.
              call(MGR_GFX_DEVICE, 57, {device,14,1});
              call(MGR_GFX_DEVICE, 57, {device,56,8});
              call(MGR_GFX_DEVICE, 57, {device,55,3});
              call(MGR_GFX_DEVICE, 57, {device,57,3});
              call(MGR_GFX_DEVICE, 57, {device,59,255});
              draw(three_quarters);
              call(MGR_GFX_DEVICE, 57, {device,14,0});
              call(MGR_GFX_DEVICE, 57, {device,56,3});
              call(MGR_GFX_DEVICE, 57, {device,55,1});
              call(MGR_GFX_DEVICE, 57, {device,59,0});
            }
            call(MGR_GFX_QUERY, 6, {policy_queries[index],1});
          }
          result(policy_queries[0],512,1); // One flush contains all queries.
          result(policy_queries[1],1024,0);
          if (independent==3)
            result(policy_queries[2],0,0); // .5 LESS retained .5 fails.
          const auto expected_passes = group_draws == 1 ? independent :
              ((group_draws == 2 || group_draws == 3) && independent == 3 ? 2u : 1u);
          if (query_spy.begun_passes.size()!=passes_before+expected_passes ||
              query_spy.draws!=draws_before+independent+1)
            throw std::runtime_error("Query-small changed exact physical-pass/draw counts");
          const auto &writer = query_spy.begun_passes.at(passes_before+(group_draws==1?1:0));
          bool stored_depth_stencil = false;
          for (const auto &attachment : writer.attachments)
            if (attachment.format==VK_FORMAT_D24_UNORM_S8_UINT)
              stored_depth_stencil = attachment.storeOp==VK_ATTACHMENT_STORE_OP_STORE &&
                                     attachment.stencilStoreOp==VK_ATTACHMENT_STORE_OP_STORE;
          if (!stored_depth_stencil)
            throw std::runtime_error("Query-small late depth/stencil writer lost STORE");
          auto bytes = raw_r32();
          if (!enabled)
            references[independent]=bytes;
          else if (bytes!=references.at(independent))
            throw std::runtime_error("Query-small exact R32 readback differs from shared pass");
          for (size_t offset=0;offset<bytes.size();offset+=sizeof(float)) {
            uint32_t value=0;
            std::memcpy(&value,bytes.data()+offset,sizeof(value));
            if (value!=std::bit_cast<uint32_t>(.75f))
              throw std::runtime_error("Query-small R32 pixel bits differ");
          }
          // Observe both aspects in a later submission, independently: a
          // depth failure alone would otherwise hide missing stencil stores.
          call(MGR_GFX_DEVICE, 57, {device,52,0});
          call(MGR_GFX_QUERY, 6, {qa,2});draw(quarter);
          call(MGR_GFX_QUERY, 6, {qa,1});result(qa,0,1);
          call(MGR_GFX_DEVICE, 57, {device,7,0});
          call(MGR_GFX_DEVICE, 57, {device,52,1});
          call(MGR_GFX_QUERY, 6, {qa,2});draw(quarter);
          call(MGR_GFX_QUERY, 6, {qa,1});result(qa,512,1);
          ordinary_frame();
        }
        seed();
        const auto before = query_spy.passes;
        call(MGR_GFX_QUERY, 6, {qa,2});
        for (int index=0;index<3;++index)
          draw(quarter);
        call(MGR_GFX_QUERY, 6, {qa,1});
        result(qa,1536,1);
        if (query_spy.passes!=before+1)
          throw std::runtime_error("Query-small split inside one logical multi-draw query");
        if (query_spy.timestamp_pools!=timestamps_before)
          throw std::runtime_error("Query policy commands unexpectedly enabled GPU timestamps");
        ordinary_frame();
      }
      if (std::ifstream(directory+"/smoke.query-counter.frag.spv")) {
        policy(0);
        offer_counter_variant=true;
        call(MGR_GFX_DEVICE,106,{device,code("/smoke.pso"),out});
        const auto counter_ps=get(out);
        offer_counter_variant=false;
        ordinary_frame(); // The preceding policy already polled this frame.
        for (bool enabled : {false,true,false,true}) {
          while(presents%60)ordinary_frame();
          {
            std::ofstream request(profile_requests.path);
            request<<(enabled ? "query-count-on\n" : "query-count-off\n");
          }
          call(MGR_GFX_DEVICE,57,{device,27,0});
          if(access(profile_requests.path.c_str(),F_OK)==0)
            throw std::runtime_error("Counter policy request was not consumed");
          seed();
          const auto begins=query_spy.begins;
          call(MGR_GFX_QUERY,6,{policy_queries[0],2});
          call(MGR_GFX_DEVICE,107,{device,counter_ps});draw(quarter);
          // Same pass, same logical query, actual hardware fallback between
          // two storage-counter contributions, plus clipped/helper lanes.
          call(MGR_GFX_DEVICE,107,{device,ps});draw(half);
          call(MGR_GFX_DEVICE,107,{device,counter_ps});
          call(MGR_GFX_DEVICE,57,{device,174,1});
          call(MGR_GFX_DEVICE,75,{device,low.copy(right)});draw(three_quarters);
          call(MGR_GFX_DEVICE,57,{device,174,0});
          call(MGR_GFX_QUERY,6,{policy_queries[0],1});
          call(MGR_GFX_QUERY,6,{policy_queries[1],2});draw(quarter);
          call(MGR_GFX_QUERY,6,{policy_queries[1],1});
          if(call(MGR_GFX_QUERY,7,{policy_queries[0],out,4,0})!=1)
            throw std::runtime_error("Unsubmitted counter query fabricated availability");
          result(policy_queries[0],1280,1);result(policy_queries[1],512,0);
          if(query_spy.begins-begins!=(enabled ? 1u : 2u))
            throw std::runtime_error("Counter path failed to remove eligible hardware query segments");
          auto bytes=raw_r32();
          for(size_t at=0;at<bytes.size();at+=4) {
            uint32_t value=0;std::memcpy(&value,bytes.data()+at,4);
            if(value!=std::bit_cast<uint32_t>(.25f))
              throw std::runtime_error("Counter path changed original FP32 R32 pixels");
          }
          // Leave depth/stencil writes on for one atomic contribution. A
          // later read must retain both aspects after the pass is stored.
          call(MGR_GFX_DEVICE,57,{device,14,1});
          call(MGR_GFX_DEVICE,57,{device,56,8});
          call(MGR_GFX_DEVICE,57,{device,55,3});
          call(MGR_GFX_DEVICE,57,{device,57,3});
          call(MGR_GFX_DEVICE,57,{device,59,255});
          call(MGR_GFX_QUERY,6,{qa,2});draw(half);
          call(MGR_GFX_QUERY,6,{qa,1});result(qa,512,1);
          call(MGR_GFX_DEVICE,57,{device,14,0});
          call(MGR_GFX_DEVICE,57,{device,52,0});
          call(MGR_GFX_QUERY,6,{qa,2});draw(half);
          call(MGR_GFX_QUERY,6,{qa,1});result(qa,0,1);
          call(MGR_GFX_DEVICE,57,{device,7,0});
          call(MGR_GFX_DEVICE,57,{device,52,1});
          call(MGR_GFX_DEVICE,57,{device,56,3});
          call(MGR_GFX_DEVICE,57,{device,55,1});
          call(MGR_GFX_DEVICE,57,{device,57,7});
          call(MGR_GFX_QUERY,6,{qa,2});draw(half);
          call(MGR_GFX_QUERY,6,{qa,1});result(qa,0,1);
          call(MGR_GFX_DEVICE,107,{device,ps});ordinary_frame();
        }
        // Even with a valid counter module, color format, missing depth and
        // MSAA must retain real PRECISE samples rather than invocation counts.
        for(auto target : {backbuffer,multisampled}) {
          call(MGR_GFX_DEVICE,37,{device,0,target});
          call(MGR_GFX_DEVICE,39,{device,0});
          call(MGR_GFX_DEVICE,57,{device,7,0});
          call(MGR_GFX_DEVICE,57,{device,52,0});
          call(MGR_GFX_DEVICE,107,{device,counter_ps});
          call(MGR_GFX_DEVICE,43,{device,0,0,1,0xff000000,0,0});
          const auto begins=query_spy.begins;
          call(MGR_GFX_QUERY,6,{qa,2});draw(quarter);
          call(MGR_GFX_QUERY,6,{qa,1});
          result(qa,512*(target==multisampled ? samples : 1u),1);
          if(query_spy.begins!=begins+1)
            throw std::runtime_error("Counter shader bypassed format/MSAA/depth guards");
        }
        call(MGR_GFX_DEVICE,107,{device,ps});ordinary_frame();
        while(presents%60)ordinary_frame();
        {std::ofstream request(profile_requests.path);request<<"query-count-off\n";}
        call(MGR_GFX_DEVICE,57,{device,27,0});
        ordinary_frame();
        std::cerr<<"Shader query counter off/on/off/on: mixed exact1280/512, pending, "
                   "hardware begins2->1, clipped lanes, FP32 pixels, later depth/stencil, "
                   "format/depth/MSAA fallback: PASS\n";
      }
      if (std::ifstream(directory + "/smoke.color16-toggle")) {
        // One real dual-policy module, one renderer, repeated cache visits.
        // Coverage stays exact while R32 makes the intentional RGB rounding
        // observable instead of hiding it behind an UNORM export.
        const auto third=low.copy(std::array<float,4>{1.f/3.f,0,0,1});
        for (bool half : {false,true,false,true}) {
          while (presents % 60) ordinary_frame();
          const auto timestamps_before=query_spy.timestamp_pools;
          {
            std::ofstream request(profile_requests.path);
            request << (half ? "rgb-half-on\n" : "rgb-half-off\n");
          }
          call(MGR_GFX_DEVICE,57,{device,27,0});
          if (access(profile_requests.path.c_str(),F_OK)==0 ||
              query_spy.timestamp_pools!=timestamps_before)
            throw std::runtime_error("RGB policy command not consumed without profiling");
          seed();
          call(MGR_GFX_QUERY,6,{qa,2});draw(third);
          call(MGR_GFX_QUERY,6,{qa,1});result(qa,512,1);
          const auto bytes=raw_r32();
          const auto expected=std::bit_cast<uint32_t>(half ? .333251953125f : 1.f/3.f);
          for (size_t at=0;at<bytes.size();at+=4) {
            uint32_t value=0;std::memcpy(&value,bytes.data()+at,4);
            if (value!=expected)
              throw std::runtime_error("RGB specialization/cache changed protected coverage or selected wrong arithmetic");
          }
          ordinary_frame();
        }
        std::cerr << "RGB policy actual Vulkan: same module off/on/off/on exact512coverage, "
                     "all512 R32 bits select FP32 third or native half third, no timestamps: PASS\n";
      }
      if(std::ifstream(directory+"/smoke.chain-toggle")) {
        // A real color compare intentionally distinguishes policies: FP32
        // negative1e-8 selects .75, half negative-zero selects .25. Coverage,
        // FP32 API constant bits and UV sampling must survive cache revisits.
        policy(0);
        offer_chain_fixture=true;
        call(MGR_GFX_DEVICE,106,{device,code("/smoke.chain.pso"),out});
        const auto chain_ps=get(out);offer_chain_fixture=false;
        ordinary_frame();
        const auto saved=low.allocate(32);
        const auto observed=low.allocate(16);
        call(MGR_GFX_DEVICE,110,{device,1,saved,2});
        const auto negative=low.copy(std::array<float,4>{-1.e-8f,0,0,0});
        const auto timestamps=query_spy.timestamp_pools;
        for(bool chain : {false,true,false,true}) {
          while(presents%60)ordinary_frame();
          {std::ofstream request(profile_requests.path);request<<(chain ? "chain-half-on\n" : "chain-half-off\n");}
          call(MGR_GFX_DEVICE,57,{device,27,0});
          if(access(profile_requests.path.c_str(),F_OK)==0 || query_spy.timestamp_pools!=timestamps)
            throw std::runtime_error("Chain command missed its uninstrumented frame boundary");
          seed();call(MGR_GFX_DEVICE,107,{device,chain_ps});
          call(MGR_GFX_DEVICE,109,{device,1,negative,1});
          call(MGR_GFX_DEVICE,109,{device,2,three_quarters,1});
          call(MGR_GFX_QUERY,6,{qa,2});draw(quarter);
          call(MGR_GFX_QUERY,6,{qa,1});result(qa,512,1);
          const auto bytes=raw_r32();const auto expected=std::bit_cast<uint32_t>(chain ? .25f : .75f);
          for(size_t at=0;at<bytes.size();at+=4) {
            uint32_t bits=0;std::memcpy(&bits,bytes.data()+at,4);
            if(bits!=expected)throw std::runtime_error("Chain specialization/cache selected wrong color arithmetic");
          }
          call(MGR_GFX_DEVICE,110,{device,1,observed,1});
          if(get(observed)!=std::bit_cast<uint32_t>(-1.e-8f))
            throw std::runtime_error("Color chain changed FP32 API constants");
          call(MGR_GFX_DEVICE,107,{device,ps});ordinary_frame();
        }
        call(MGR_GFX_DEVICE,109,{device,1,saved,2});
        std::cerr<<"Color chain old/new/old/new: exact512coverage and R32 .75/.25 policy bits, "
                   "original negative1e-8 API bits, repeated pipeline cache and no timestamps: PASS\n";
      }
      policy(0);
      ordinary_frame();
      std::cerr << "Query-small policy actual Vulkan: 2/3 independent PRECISE "
                   "queries grouped at1/2/3/4draw budgets, exact512/1024/0 counts and "
                   "512R32 pixel bits, later depth/stencil consumers retained, "
                   "one logical3draw query stays1pass/1536samples, "
                   "commands consumed without timestamps and restored off: PASS\n";
    }
    {
      // Observe the real pass descriptions AND actual later depth/stencil
      // consumers: NONE must retain backing contents, unlike DONT_CARE.
      const size_t hygiene_begin = query_spy.begun_passes.size();
      call(MGR_GFX_DEVICE, 92, {device, vs});
      call(MGR_GFX_DEVICE, 107, {device, ps});
      call(MGR_GFX_DEVICE, 86, {device, decl, out});
      call(MGR_GFX_DEVICE, 87, {device, get(out)});
      std::array<Vertex, 3> full_triangle = {{{-2, -2, .5, 1, 0, 0, 0, 0},
                                             {6, -2, .5, 1, 2, 0, 0, 0},
                                             {-2, 6, .5, 1, 0, 2, 0, 0}}};
      call(MGR_GFX_VERTEXBUFFER, 11, {vb, 0, 0, out, 0});
      std::memcpy(reinterpret_cast<void *>(uintptr_t(get(out))),
                  full_triangle.data(), sizeof(full_triangle));
      call(MGR_GFX_VERTEXBUFFER, 12, {vb});
      call(MGR_GFX_DEVICE, 100, {device, 0, vb, 0, sizeof(Vertex)});
      call(MGR_GFX_DEVICE, 65, {device, 0, tex_a});
      for (auto [state, value] :
           {std::pair{22u, 1u}, {27u, 0u}, {174u, 0u}, {15u, 0u},
            {168u, 15u}, {185u, 0u}, {206u, 0u}, {7u, 1u}, {14u, 0u},
            {23u, 2u}, {52u, 1u}, {53u, 1u}, {54u, 1u}, {55u, 1u},
            {56u, 3u}, {57u, 7u}, {58u, 255u}, {59u, 0u}})
        call(MGR_GFX_DEVICE, 57, {device, state, value});
      call(MGR_GFX_DEVICE, 47,
           {device, low.copy(TestViewport{0, 0, 32, 16, 0, 1})});
      call(MGR_GFX_DEVICE, 29, {device, 32, 16, 75, 0, 0, 0, out, 0});
      auto hygiene_depth = get(out);
      call(MGR_GFX_DEVICE, 39, {device, hygiene_depth});
      call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
      auto empty_flush = [&] {
        call(MGR_GFX_QUERY, 6, {qa, 2});
        call(MGR_GFX_QUERY, 6, {qa, 1});
        result(qa, 0, 1);
      };
      auto queried_draw = [&](uint32_t expected, uint32_t constants = 0) {
        call(MGR_GFX_QUERY, 6, {qa, 2});
        call(MGR_GFX_DEVICE, 109, {device, 0, constants ? constants : cg, 1});
        call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
        call(MGR_GFX_QUERY, 6, {qa, 1});
        result(qa, expected, 1);
      };
      auto last_depth = [&]() -> const VkAttachmentDescription2 & {
        const auto &attachments = query_spy.begun_passes.back().attachments;
        for (const auto &a : attachments)
          if (a.format == VK_FORMAT_D24_UNORM_S8_UINT)
            return a;
        throw std::runtime_error("Hygiene fixture lost real depth attachment");
      };
      auto readonly_stores = [&] {
        const auto &a = last_depth();
        if (a.storeOp != VK_ATTACHMENT_STORE_OP_NONE ||
            a.stencilStoreOp != VK_ATTACHMENT_STORE_OP_NONE)
          throw std::runtime_error("Read-only depth/stencil must use STORE_OP_NONE");
      };
      call(MGR_GFX_DEVICE, 43,
           {device, 0, 0, 7, 0xff000000, std::bit_cast<uint32_t>(1.f), 7});
      empty_flush();
      queried_draw(512);
      readonly_stores();
      queried_draw(512); // A second pass really reads both retained aspects.
      readonly_stores();
      call(MGR_GFX_DEVICE, 57, {device, 52, 0});
      queried_draw(512);
      readonly_stores();
      if (d.caps.load_store_op_none &&
          last_depth().stencilLoadOp != VK_ATTACHMENT_LOAD_OP_NONE_EXT)
        throw std::runtime_error("Unused stencil did not use LOAD_OP_NONE");
      call(MGR_GFX_DEVICE, 57, {device, 52, 1});
      call(MGR_GFX_DEVICE, 57, {device, 7, 0});
      queried_draw(512); // Previously unused stencil still contains seven.
      readonly_stores();
      if (d.caps.load_store_op_none &&
          last_depth().loadOp != VK_ATTACHMENT_LOAD_OP_NONE_EXT)
        throw std::runtime_error("Unused depth did not use LOAD_OP_NONE");
      call(MGR_GFX_DEVICE, 57, {device, 7, 1});
      queried_draw(512); // Previously unused depth still contains one.
      readonly_stores();

      // The pass starts with read-only tests, but a writer follows query
      // markers. Store decisions must scan the entire physical pass.
      auto passes_before = query_spy.passes;
      call(MGR_GFX_DEVICE, 109, {device, 0, cr, 1});
      call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
      call(MGR_GFX_QUERY, 6, {qa, 2});
      call(MGR_GFX_DEVICE, 57, {device, 14, 1});
      call(MGR_GFX_DEVICE, 57, {device, 55, 3});
      call(MGR_GFX_DEVICE, 57, {device, 56, 8});
      call(MGR_GFX_DEVICE, 57, {device, 57, 3});
      call(MGR_GFX_DEVICE, 57, {device, 59, 255});
      call(MGR_GFX_DEVICE, 109, {device, 0, cg, 1});
      call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
      call(MGR_GFX_QUERY, 6, {qa, 1});
      result(qa, 512, 1);
      if (query_spy.passes != passes_before + 1 ||
          last_depth().storeOp != VK_ATTACHMENT_STORE_OP_STORE ||
          last_depth().stencilStoreOp != VK_ATTACHMENT_STORE_OP_STORE)
        throw std::runtime_error("Later query-scoped depth/stencil writer was missed");
      call(MGR_GFX_DEVICE, 57, {device, 14, 0});
      call(MGR_GFX_DEVICE, 57, {device, 55, 1});
      call(MGR_GFX_DEVICE, 57, {device, 56, 3});
      call(MGR_GFX_DEVICE, 57, {device, 59, 0});
      queried_draw(0, cr); // Equal .5 depth fails LESS after the later writer.
      call(MGR_GFX_DEVICE, 57, {device, 7, 0});
      queried_draw(512); // The later stencil writer really stored three.

      // A full framebuffer clear preceding independent shadow work may move
      // into its first consumer, retaining every draw and every actual pixel.
      call(MGR_GFX_DEVICE, 28, {device, 32, 16, 21, 0, 0, 0, out, 0});
      auto shadow_color = get(out);
      call(MGR_GFX_DEVICE, 29, {device, 32, 16, 75, 0, 0, 0, out, 0});
      auto shadow_depth = get(out);
      for (bool query_barrier : {false, true}) {
        call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
        call(MGR_GFX_DEVICE, 39, {device, hygiene_depth});
        call(MGR_GFX_DEVICE, 57, {device, 7, 1});
        call(MGR_GFX_DEVICE, 57, {device, 57, 7});
        call(MGR_GFX_DEVICE, 43,
             {device, 0, 0, 7, 0xff000000, std::bit_cast<uint32_t>(1.f), 7});
        if (query_barrier)
          call(MGR_GFX_QUERY, 6, {qa, 2});
        call(MGR_GFX_DEVICE, 37, {device, 0, shadow_color});
        call(MGR_GFX_DEVICE, 39, {device, shadow_depth});
        call(MGR_GFX_DEVICE, 43,
             {device, 0, 0, 7, 0xff000000, std::bit_cast<uint32_t>(1.f), 3});
        call(MGR_GFX_DEVICE, 57, {device, 57, 3});
        call(MGR_GFX_DEVICE, 109, {device, 0, cr, 1});
        call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
        call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
        call(MGR_GFX_DEVICE, 39, {device, hygiene_depth});
        call(MGR_GFX_DEVICE, 57, {device, 57, 7});
        call(MGR_GFX_DEVICE, 109, {device, 0, cg, 1});
        call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
        const auto before = query_spy.begun_passes.size();
        const auto draws_before = query_spy.draws;
        if (query_barrier) {
          call(MGR_GFX_QUERY, 6, {qa, 1});
          result(qa, 1024, 1);
        } else {
          empty_flush();
        }
        if (query_spy.begun_passes.size() != before + (query_barrier ? 3u : 2u) ||
            query_spy.draws != draws_before + 2)
          throw std::runtime_error("Delayed clear pass count/query guard changed real draws");
        const auto &consumer = query_spy.begun_passes.back().attachments;
        if (!query_barrier &&
            (consumer.size() != 2 || consumer[0].loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR ||
             consumer[1].loadOp != VK_ATTACHMENT_LOAD_OP_CLEAR ||
             consumer[1].stencilLoadOp != VK_ATTACHMENT_LOAD_OP_CLEAR))
          throw std::runtime_error("Delayed full clear did not fold into consumer load ops");
        call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
        ++valid_presents;
        for (size_t pixel = 0; pixel < 512; ++pixel) {
          const std::array<uint8_t, 4> expected{0, 255, 0, 255};
          for (size_t channel = 0; channel < 4; ++channel)
            if (std::to_integer<uint8_t>(last[pixel * 4 + channel]) != expected[channel])
              throw std::runtime_error("Delayed-clear consumer color/depth/stencil pixels differ");
        }
        call(MGR_GFX_DEVICE, 32, {device, shadow_color, system_surface});
        call(MGR_GFX_SURFACE, 13, {system_surface, lock, 0, 0x10});
        for (uint32_t y = 0; y < 16; ++y)
          for (uint32_t x = 0; x < 32; ++x) {
            const auto *pixel = reinterpret_cast<const uint8_t *>(
                uintptr_t(get(lock + 4) + y * get(lock) + x * 4));
            if (pixel[0] || pixel[1] || pixel[2] != 255 || pixel[3] != 255)
              throw std::runtime_error("Delayed clear changed unrelated shadow pixels");
          }
        call(MGR_GFX_SURFACE, 14, {system_surface});
      }
      // A uniform depth value from an earlier full clear is invalid after a
      // real writer. A future clear of that SAME value still kills this store.
      call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
      call(MGR_GFX_DEVICE, 39, {device, hygiene_depth});
      call(MGR_GFX_DEVICE, 43,
           {device, 0, 0, 2, 0, std::bit_cast<uint32_t>(1.f), 0});
      empty_flush();
      call(MGR_GFX_DEVICE, 57, {device, 52, 0});
      call(MGR_GFX_DEVICE, 57, {device, 7, 1});
      call(MGR_GFX_DEVICE, 57, {device, 14, 1});
      call(MGR_GFX_DEVICE, 109, {device, 0, cg, 1});
      const auto dead_store_before = query_spy.begun_passes.size();
      call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1}); // Writes actual .5 depth.
      call(MGR_GFX_DEVICE, 37, {device, 0, shadow_color});
      call(MGR_GFX_DEVICE, 39, {device, shadow_depth});
      call(MGR_GFX_DEVICE, 57, {device, 7, 0});
      call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
      call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
      call(MGR_GFX_DEVICE, 39, {device, hygiene_depth});
      call(MGR_GFX_DEVICE, 57, {device, 7, 1});
      call(MGR_GFX_DEVICE, 57, {device, 14, 0});
      call(MGR_GFX_DEVICE, 43,
           {device, 0, 0, 2, 0, std::bit_cast<uint32_t>(1.f), 0});
      queried_draw(512); // Restored one depth really admits .5 LESS fragments.
      bool dead_depth_store = false;
      for (const auto &a : query_spy.begun_passes.at(dead_store_before).attachments)
        if (a.format == VK_FORMAT_D24_UNORM_S8_UINT)
          dead_depth_store = a.storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE;
      if (!dead_depth_store)
        throw std::runtime_error("Later depth writer incorrectly retained uniform-repeat STORE");
      for (size_t at = hygiene_begin; at < query_spy.begun_passes.size(); ++at)
        for (const auto &dep : query_spy.begun_passes[at].dependencies)
          if ((dep.srcStageMask | dep.dstStageMask) & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)
            throw std::runtime_error("Game hygiene pass retained ALL_COMMANDS dependency");
      std::cerr << "Pass hygiene: real depth/stencil survive STORE_NONE/unused "
                   "LOAD_NONE, query-scoped later writers retained, full clear "
                   "folded across shadow work (2passes/2draws), query barrier "
                   "retains3passes/1024samples and both512pixel images: PASS\n";
    }
    {
      // The geometry proof is integrated at enqueue time, for both real VB
      // bytes and DrawPrimitiveUP's immediate byte span. Inspect the actual
      // render-pass load op and real GPU pixels after each first draw.
      call(MGR_GFX_DEVICE, 92, {device, vs});
      call(MGR_GFX_DEVICE, 107, {device, ps});
      call(MGR_GFX_DEVICE, 86, {device, decl, out});
      call(MGR_GFX_DEVICE, 87, {device, get(out)});
      call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
      call(MGR_GFX_DEVICE, 39, {device, 0});
      call(MGR_GFX_DEVICE, 47,
           {device, low.copy(TestViewport{0, 0, 32, 16, 0, 1})});
      set_solid_tex(tex_a, 0xffffffff);
      call(MGR_GFX_DEVICE, 65, {device, 0, tex_a});
      call(MGR_GFX_DEVICE, 26, {device, 4 * sizeof(Vertex), 0, 0, 1, out, 0});
      const auto overwrite_vb = get(out);
      const auto half_green = low.copy(std::array<float,4>{0,1,0,.5f});
      auto empty_flush = [&] {
        call(MGR_GFX_QUERY, 6, {qa, 2});
        call(MGR_GFX_QUERY, 6, {qa, 1});
        result(qa, 0, 1);
      };
      enum class OverwriteCase { VertexBuffer, UserPointer, Scissor, Inset,
                                 ColorMask, Blend, HalfPixel };
      for (auto which : {OverwriteCase::VertexBuffer, OverwriteCase::UserPointer,
                         OverwriteCase::Scissor, OverwriteCase::Inset,
                         OverwriteCase::ColorMask, OverwriteCase::Blend,
                         OverwriteCase::HalfPixel}) {
        for (auto [state, value] :
             {std::pair{7u, 0u}, {14u, 0u}, {52u, 0u}, {22u, 1u},
              {15u, 0u}, {27u, 0u}, {174u, 0u}, {168u, 15u},
              {152u, 0u}, {162u, 1u}, {171u, 1u}, {206u, 0u}})
          call(MGR_GFX_DEVICE, 57, {device, state, value});
        call(MGR_GFX_DEVICE, 43, {device, 0, 0, 1, 0xff0000ff, 0, 0});
        empty_flush(); // Seed actual old blue bytes in a preceding submission.
        const float extent = which == OverwriteCase::Inset ? .5f
                             : which == OverwriteCase::HalfPixel ? 1.f : 1.2f;
        const std::array<Vertex,4> strip = {{{-extent,-extent,.5,1,0,0,0,0},
                                            { extent,-extent,.5,1,1,0,0,0},
                                            {-extent, extent,.5,1,0,1,0,0},
                                            { extent, extent,.5,1,1,1,0,0}}};
        uint32_t constants = cg;
        if (which == OverwriteCase::Scissor) {
          call(MGR_GFX_DEVICE, 57, {device, 174, 1});
          call(MGR_GFX_DEVICE, 75, {device, low.copy(left)});
        } else if (which == OverwriteCase::ColorMask) {
          call(MGR_GFX_DEVICE, 57, {device, 168, 1});
          constants = cr;
        } else if (which == OverwriteCase::Blend) {
          call(MGR_GFX_DEVICE, 57, {device, 27, 1});
          call(MGR_GFX_DEVICE, 57, {device, 19, 5});
          call(MGR_GFX_DEVICE, 57, {device, 20, 6});
          constants = half_green;
        }
        call(MGR_GFX_DEVICE, 109, {device, 0, constants, 1});
        const auto before = query_spy.begun_passes.size();
        const auto draws_before = query_spy.draws;
        if (which == OverwriteCase::UserPointer) {
          call(MGR_GFX_DEVICE, 83,
               {device, 5, 2, low.copy(strip), sizeof(Vertex)});
        } else {
          call(MGR_GFX_VERTEXBUFFER, 11, {overwrite_vb, 0, 0, out, 0});
          std::memcpy(reinterpret_cast<void *>(uintptr_t(get(out))),
                      strip.data(), sizeof(strip));
          call(MGR_GFX_VERTEXBUFFER, 12, {overwrite_vb});
          call(MGR_GFX_DEVICE, 100, {device, 0, overwrite_vb, 0, sizeof(Vertex)});
          call(MGR_GFX_DEVICE, 81, {device, 5, 0, 2});
        }
        empty_flush();
        const bool discard = which == OverwriteCase::VertexBuffer ||
                             which == OverwriteCase::UserPointer;
        if (query_spy.begun_passes.size() != before + 1 ||
            query_spy.draws != draws_before + 1 ||
            query_spy.begun_passes.back().attachments.size() != 1 ||
            query_spy.begun_passes.back().attachments[0].loadOp !=
                (discard ? VK_ATTACHMENT_LOAD_OP_DONT_CARE
                         : VK_ATTACHMENT_LOAD_OP_LOAD))
          throw std::runtime_error("Fullscreen overwrite integration load/draw guard mismatch case=" +
                                   std::to_string(int(which)));
        call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
        ++valid_presents;
        for (uint32_t y=0;y<16;++y)
          for (uint32_t x=0;x<32;++x) {
            std::array<uint8_t,4> expected{0,255,0,255};
            if (which == OverwriteCase::Scissor && x>=16)
              expected={255,0,0,255};
            if (which == OverwriteCase::Inset) {
              if (x<7 || x>25 || y<3 || y>13) expected={255,0,0,255};
              else if (!(x>=10 && x<=21 && y>=6 && y<=9)) continue;
            }
            if (which == OverwriteCase::ColorMask) expected={255,0,255,255};
            if (which == OverwriteCase::Blend) expected={128,128,0,191};
            for (size_t channel=0;channel<4;++channel)
              if (abs(int(std::to_integer<uint8_t>(last[(y*32+x)*4+channel]))-
                      int(expected[channel])) > (which == OverwriteCase::Blend ? 1 : 0))
                throw std::runtime_error("Fullscreen overwrite retained/overwritten actual pixel mismatch case=" +
                                         std::to_string(int(which)));
          }
      }
      call(MGR_GFX_DEVICE, 57, {device, 27, 0});
      call(MGR_GFX_DEVICE, 57, {device, 174, 0});
      call(MGR_GFX_DEVICE, 57, {device, 168, 15});
      call(MGR_GFX_DEVICE, 100, {device, 0, vb, 0, sizeof(Vertex)});
      std::cerr << "Fullscreen overwrite actual Vulkan: VB and UP guarded strips "
                   "use DONT_CARE with512green pixels; scissor/inset/write-mask/"
                   "blend/uncertain-half-pixel retain LOAD and original bytes: PASS\n";
    }
    {
      struct PacingLog {
        std::FILE *file=std::tmpfile();
        int saved=-1;
        PacingLog() {
          if(!file)throw std::runtime_error("Pacing log tempfile failed");
          std::fflush(stderr);saved=dup(STDERR_FILENO);
          if(saved<0||dup2(fileno(file),STDERR_FILENO)<0)
            throw std::runtime_error("Pacing stderr capture failed");
        }
        ~PacingLog() {
          std::fflush(stderr);dup2(saved,STDERR_FILENO);close(saved);std::fclose(file);
        }
        std::string text() {
          std::fflush(stderr);std::fseek(file,0,SEEK_END);
          const long n=std::ftell(file);if(n<0)throw std::runtime_error("Pacing log size failed");
          std::rewind(file);std::string result(size_t(n),'\0');
          if(std::fread(result.data(),1,result.size(),file)!=result.size())
            throw std::runtime_error("Pacing log read failed");
          return result;
        }
      } capture;
      call(MGR_GFX_DEVICE, 37, {device, 0, backbuffer});
      call(MGR_GFX_DEVICE, 39, {device, 0});
      call(MGR_GFX_DEVICE, 57, {device, 7, 0});
      call(MGR_GFX_DEVICE, 57, {device, 52, 0});
      call(MGR_GFX_DEVICE, 57, {device, 22, 1});
      call(MGR_GFX_DEVICE, 57, {device, 27, 0});
      call(MGR_GFX_DEVICE, 57, {device, 174, 0});
      call(MGR_GFX_DEVICE, 57, {device, 168, 15});
      call(MGR_GFX_DEVICE, 65, {device, 0, tex_a});
      call(MGR_GFX_DEVICE, 109, {device, 0, cg, 1});
      auto finish = [&] {
        call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
        call(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
        ++valid_presents;
        for(size_t pixel=0;pixel<512;++pixel) {
          const std::array<uint8_t,4> expected{0,255,0,255};
          for(size_t channel=0;channel<4;++channel)
            if(std::to_integer<uint8_t>(last[pixel*4+channel])!=expected[channel])
              throw std::runtime_error("Frame pacing instrumentation changed actual pixels");
        }
      };
      auto fields=[](const std::string &line) {
        std::map<std::string,std::string> result;
        std::istringstream stream(line);std::string word;
        while(stream>>word) {
          auto equals=word.find('=');
          if(equals!=std::string::npos)result[word.substr(0,equals)]=word.substr(equals+1);
        }
        return result;
      };
      for(bool instrumented:{false,true}) {
        while(presents%120)finish();
        const uint32_t sample_frame=presents;
        const auto timestamp_before=query_spy.timestamp_pools;
        const auto callback_before=presenter_instrumented.size();
        if(instrumented) {
          std::ofstream request(profile_requests.path);request<<"passes\n";
          if(!request)throw std::runtime_error("Pacing profile request failed");
        }
        // This is actual time outside every graphics API call. The callback
        // separately blocks inside Present; neither delay simulates GPU time.
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        call(MGR_GFX_QUERY, 6, {qa, 2});
        call(MGR_GFX_QUERY, 6, {qa, 1});
        for(int poll=0;poll<2;++poll)
          if(call(MGR_GFX_QUERY, 7, {qa, out, 4, 0})!=1)
            throw std::runtime_error("Pacing GetData must really be unsubmitted/S_FALSE");
        pacing_callback_delay=true;
        finish();
        pacing_callback_delay=false;
        if(presenter_instrumented.size()!=callback_before+1 ||
           presenter_instrumented.back()!=instrumented ||
           query_spy.timestamp_pools!=timestamp_before+(instrumented?1u:0u))
          throw std::runtime_error("Present callback lost exact normal/one-shot instrumentation state");
        std::map<std::string,std::string> frame;
        std::map<std::string,std::map<std::string,std::string>> categories;
        std::istringstream log(capture.text());std::string line;
        while(std::getline(log,line)) {
          auto values=fields(line);
          if(!values.contains("frame")||values.at("frame")!=std::to_string(sample_frame))continue;
          if(line.starts_with("[MGR Vulkan FRAME CPU]"))frame=values;
          if(line.starts_with("[MGR Vulkan API CPU]"))categories[values.at("category")]=values;
          if(line.starts_with("[MGR Vulkan FRAME CPU]")||
             line.starts_with("[MGR Vulkan API CPU]"))std::cout<<line<<'\n';
        }
        if(frame.empty()||categories.size()!=7 ||
           frame.at("instrumented")!=(instrumented?"1":"0") ||
           std::stoi(frame.at("tid"))!=gettid()||frame.at("cross_tid_calls")!="0" ||
           std::stoi(frame.at("cpu_begin"))<0||std::stoi(frame.at("cpu_end"))<0)
          throw std::runtime_error("Frame CPU sample missing exact frame/thread/instrumentation tags");
        auto number=[&](const char *key){return std::stod(frame.at(key));};
        double category_wall=0,category_thread=0;
        for(const auto &[category,values]:categories) {
          (void)category;
          if(values.at("instrumented")!=(instrumented?"1":"0"))
            throw std::runtime_error("API CPU category instrumentation state changed");
          category_wall+=std::stod(values.at("wall_ms"));
          category_thread+=std::stod(values.at("thread_ms"));
        }
        // Only lower bounds are asserted: scheduler preemption can lengthen
        // either real sleep. Accounting compares sums with printed precision.
        if(number("outside_api_wall_ms")<4 || number("max_outside_gap_ms")<4 ||
           number("interval_ms")<7 || number("frame_thread_ms")<0 ||
           std::stod(categories.at("present").at("wall_ms"))<2.5 ||
           std::abs(number("interval_ms")-number("api_wall_ms")-
                    number("outside_api_wall_ms"))>.05 ||
           std::abs(number("api_wall_ms")-category_wall)>.05 ||
           std::abs(number("api_thread_ms")-category_thread)>.05 ||
           categories.at("getdata").at("calls")!="2" ||
           categories.at("getdata").at("pending")!="2" ||
           categories.at("draw").at("calls")!="1" ||
           categories.at("present").at("calls")!="1")
          throw std::runtime_error("Frame/API CPU timing partition or real pending GetData count mismatch");
      }
    }
    std::cerr << "Frame pacing counters: actual5ms outside API +3ms Present "
                 "wait partition, category sums and2real S_FALSE polls, exact "
                 "TID/CPU and clean/one-shot callback flags, unchanged512pixels: PASS\n";
    // A broken queued pass must become a terminal device loss. It must never
    // replay old commands, grow the frame, fabricate Present, or recover Reset.
    call(MGR_GFX_DEVICE, 29, {device, 16, 8, 75, samples, 0, 0, out, 0});
    call(MGR_GFX_DEVICE, 39, {device, get(out)});
    call(MGR_GFX_DEVICE, 57, {device, 7, 1});
    call(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
    auto lost = [&](uint32_t kind, uint32_t method,
                    std::initializer_list<uint32_t> args) {
      MgrGraphicsCall p{};
      p.version = 1;
      p.kind = kind;
      p.method = method;
      p.argc = args.size();
      std::copy(args.begin(), args.end(), p.args);
      if (uint32_t(game.dispatch(p)) != 0x88760868u ||
          uint32_t(p.result) != 0x88760868u)
        throw std::runtime_error("Failed renderer must return DEVICELOST");
    };
    lost(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
    lost(MGR_GFX_DEVICE, 17, {device, 0, 0, 0, 0});
    lost(MGR_GFX_DEVICE, 43, {device, 0, 0, 1, 0, 0, 0});
    lost(MGR_GFX_DEVICE, 81, {device, 4, 0, 1});
    lost(MGR_GFX_QUERY, 7, {query, out, 4, 1});
    lost(MGR_GFX_DEVICE, 16, {device, ppp});
    lost(MGR_GFX_DEVICE, 3, {device});
    if (presents != valid_presents)
      throw std::runtime_error("Broken frame must never reach presenter");
    std::cout
        << "Native COM packet -> Vulkan actual draw/readback: 512 pixels; "
        << samples << "x MSAA + resolve; real occlusion " << 512 * samples
        << "/0 samples, S_FALSE and no-present flush: PASS\n";
    return 0;
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
