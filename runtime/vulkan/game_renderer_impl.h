#pragma once
#include "game_renderer.h"
#include "particle_batch_shaders.h"
#include "dead_copy_plan.h"
#include "renderer.h"
#include "upload_validation.h"
#include "fullscreen_overwrite.h"
#include "thread_placement.h"
#include "query_counter_plan.h"
#include "shadow_projection.h"
#include "fused_shadow.h"
#include "upload_alpha.h"
#include "astc_cache.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <sched.h>
#include <unistd.h>
#include <set>
#include <sstream>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <variant>

namespace mgr::vulkan {
constexpr int32_t invalid_call = static_cast<int32_t>(0x8876086c),
                  not_available = static_cast<int32_t>(0x8876086a),
                  device_lost = static_cast<int32_t>(0x88760868);
template <class T> T *ptr(uint32_t p) {
  if (!p)
    throw std::invalid_argument("Null guest pointer");
  return reinterpret_cast<T *>(uintptr_t(p));
}
inline uint32_t object_id(uint32_t p) { return ptr<MgrGraphicsObject>(p)->id; }
inline void put(uint32_t p, uint32_t value) { *ptr<uint32_t>(p) = value; }
inline uint32_t bits(float f) { return std::bit_cast<uint32_t>(f); }
inline uint32_t checked_bytes(uint64_t n) {
  if (!n || n > 256 * 1024 * 1024)
    throw std::invalid_argument("UP buffer size");
  return uint32_t(n);
}
inline float real(uint32_t f) { return std::bit_cast<float>(f); }
struct Rect {
  int32_t left, top, right, bottom;
};
struct Viewport {
  uint32_t x, y, width, height;
  float min_z, max_z;
};
struct PresentParameters {
  uint32_t width, height, format, count, multisample, quality, swap_effect,
      hwnd, windowed, auto_depth, depth_format, flags, refresh, interval;
};
static_assert(sizeof(PresentParameters) == 56);
struct SurfaceDesc {
  uint32_t format, type, usage, pool, samples, quality, width, height;
};
struct BufferDesc {
  uint32_t format, type, usage, pool, size, fvf;
};
struct DisplayMode {
  uint32_t width, height, refresh, format;
};
struct LockedRect {
  int32_t pitch;
  uint32_t data;
};
inline std::array<float, 4> argb(uint32_t c) {
  return {float(c >> 16 & 255) / 255, float(c >> 8 & 255) / 255,
          float(c & 255) / 255, float(c >> 24) / 255};
}
inline std::set<uint32_t> specialization_ids(std::span<const uint32_t> words) {
  std::set<uint32_t> ids;
  if (words.empty())
    return ids;
  if (words.size() < 5 || words[0] != 0x07230203)
    throw std::invalid_argument("Uniform variant is not SPIR-V");
  for (size_t i = 5; i < words.size();) {
    uint32_t count = words[i] >> 16, opcode = words[i] & 65535;
    if (!count || count > words.size() - i)
      throw std::invalid_argument("Uniform variant malformed instruction");
    if (opcode == 71 && count == 4 && words[i + 2] == 1)
      ids.insert(words[i + 3]);
    i += count;
  }
  return ids;
}
inline size_t bytecode_size(const uint32_t *code) {
  if (code[0] != 0xfffe0300 && code[0] != 0xffff0300)
    throw std::invalid_argument("Not a SM3 shader");
  size_t i = 1;
  while (i < 262144) {
    uint32_t token = code[i++], op = token & 65535;
    if (op == 65535)
      return i * 4;
    size_t n = op == 65534 ? ((token >> 16) & 0x7fff) : ((token >> 24) & 15);
    if (n > 262144 - i)
      break;
    i += n;
  }
  throw std::invalid_argument("Unterminated shader");
}
struct TargetsKey {
  std::array<ResourceId, 4> targets{};
  ResourceId depth = 0;
  uint32_t samples = 0;
  bool srgb_write = false;
  bool operator==(const TargetsKey &) const = default;
};
struct VertexLayoutKey {
  uint32_t decl_id = 0, vs_id = 0;
  uint16_t stream_mask = 0;
  std::array<uint32_t, 16> strides{};
  bool operator==(const VertexLayoutKey &) const = default;
};
struct VertexLayoutKeyHash {
  size_t operator()(const VertexLayoutKey &k) const noexcept {
    uint64_t h = 14695981039346656037ull;
    auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    mix(k.decl_id);
    mix(k.vs_id);
    mix(k.stream_mask);
    uint16_t m = k.stream_mask;
    while (m) {
      uint32_t i = static_cast<uint32_t>(std::countr_zero(m));
      m &= uint16_t(m - 1);
      mix((uint64_t(i) << 32) | k.strides[i]);
    }
    return static_cast<size_t>(h ^ (h >> 33));
  }
};
struct ResolvedPipelineKey {
  uint32_t base_pipeline = 0;
  TargetsKey pass_key{};
  uint32_t pass_samples = 0;
  VkRenderPass render_pass = VK_NULL_HANDLE;
  uint32_t subpass = 0;
  uint32_t rgb_half_policy = 0;
  uint32_t chain_half_policy = 0;
  uint32_t shadow_clip_policy = 0;
  uint32_t shadow_gather_policy = 0;
  uint16_t sampler_alpha_one_mask = 0;
  uint8_t post_unit_mask = 0;
  bool shader_query_counter = false;
  bool shadow_r8 = false;
  bool operator==(const ResolvedPipelineKey &) const = default;
};
struct ResolvedPipelineKeyHash {
  size_t operator()(const ResolvedPipelineKey &k) const noexcept {
    uint64_t h = 14695981039346656037ull;
    auto mix = [&](uint64_t v) { h = (h ^ v) * 1099511628211ull; };
    mix(k.base_pipeline);
    for (ResourceId t : k.pass_key.targets)
      mix(t);
    mix(k.pass_key.depth);
    mix(k.pass_key.samples);
    mix(k.pass_key.srgb_write ? 1u : 0u);
    mix(k.pass_samples);
    mix(reinterpret_cast<uintptr_t>(k.render_pass));
    mix(k.subpass);
    mix(k.rgb_half_policy);
    mix(k.chain_half_policy);
    mix(k.shadow_clip_policy);
    mix(k.shadow_gather_policy);
    mix(k.sampler_alpha_one_mask);
    mix(k.post_unit_mask);
    mix(k.shader_query_counter);
    mix(k.shadow_r8 ? 1u : 0u);
    return static_cast<size_t>(h ^ (h >> 33));
  }
};
inline std::pair<VkPipelineStageFlags2, VkAccessFlags2>
source_sync(VkImageLayout before) {
  switch (before) {
  case VK_IMAGE_LAYOUT_UNDEFINED:
    return {VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE};
  case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
    return {VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
  case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
    return {VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
  case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
    return {VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
  case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
    return {VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_NONE};
  case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
    return {VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT};
  default:
    return {VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
  }
}
struct NativeGameRenderer::Impl {
  Device &d;
  GameCallbacks cb;
  Renderer renderer;
  std::recursive_mutex mutex;
  uint32_t width = 1600, height = 720, next_id = 1, device_shell = 0,
           d3d_shell = 0, back_surface = 0, default_depth = 0;
  PresentParameters pp{};
  struct GpuBuffer {
    Renderer *r;
    ResourceId id;
    ~GpuBuffer() {
      try {
        r->destroy_buffer(id);
      } catch (...) {
      }
    }
  };
  struct GpuImage {
    Renderer *r;
    ResourceId id = 0;
    std::optional<std::array<float, 4>> uniform;
    std::optional<uint32_t> depth_clear_bits;
    bool upload_alpha_one = false;
    bool astc = false;
    // Immutable CPU texture version captured when a draw first binds it.
    // Upload all referenced versions in the frame's command buffer before
    // rendering, instead of a separate queue submit/wait for each texture.
    std::vector<std::byte> upload_data;
    std::vector<VkBufferImageCopy> upload_regions;
    ~GpuImage() {
      try {
        r->destroy_image(id);
      } catch (...) {
      }
    }
  };
  template<class T> static T *resource_pointer(T *value) { return value; }
  template<class T> static T *resource_pointer(const std::shared_ptr<T> &value) {
    return value.get();
  }
  // Draw packets borrow GPU versions from one fence-owned frame arena. IDs
  // already carry ResourceTable generations; a slot cannot be recycled while
  // its owner is pinned. Avoid a shared_ptr atomic for every repeated binding.
  template<class T> struct FramePins {
    std::array<ResourceId, 0x4000> captured{};
    std::vector<std::shared_ptr<T>> owners;
    T *pin(const std::shared_ptr<T> &value, bool deduplicate) {
      if (!value) return nullptr;
      const auto id=value->id;
      const auto slot=id&0x3fffu;
      if (!deduplicate || captured[slot]!=id) {
        owners.push_back(value);
        captured[slot]=id;
      }
      return value.get();
    }
    void clear() {
      owners.clear();
      captured.fill(0);
    }
    void swap(FramePins &other) {
      owners.swap(other.owners);
      captured.swap(other.captured);
    }
  };
  struct FrameResources {
    FramePins<GpuImage> images;
    FramePins<GpuBuffer> buffers;
    void clear() { images.clear(); buffers.clear(); }
    void swap(FrameResources &other) {
      images.swap(other.images); buffers.swap(other.buffers);
    }
  } frame_resources, inflight_resources;
  bool packet_pins_enabled=[] {
    const char *value=std::getenv("MGR_NATIVE_PACKET_PINS");
    return !(value && !std::strcmp(value,"0"));
  }();
  GpuImage *pin_image(const std::shared_ptr<GpuImage> &value) {
    return frame_resources.images.pin(value,packet_pins_enabled);
  }
  GpuBuffer *pin_buffer(const std::shared_ptr<GpuBuffer> &value) {
    return frame_resources.buffers.pin(value,packet_pins_enabled);
  }
  struct CpuBuffer {
    std::function<void(uint32_t)> free_low;
    uint32_t shell = 0, kind = 0, size = 0, usage = 0, pool = 0, format = 0,
             fvf = 0, low = 0;
    bool dirty = true;
    std::shared_ptr<GpuBuffer> gpu;
    std::vector<std::shared_ptr<GpuBuffer>> spare_gpu;
    ~CpuBuffer() {
      if (low && free_low)
        free_low(low);
    }
  };
  struct PendingReadback {
    Buffer staging;
    uint64_t submission_sequence = 0;
    std::vector<std::byte> result;
  };
  struct CpuLevel {
    uint32_t low = 0, width = 0, height = 0, pitch = 0, size = 0;
    // Static texture contents need a guest address only while the API exposes
    // pBits. Keep their persistent CPU shadow in native address space.
    std::vector<std::byte> shadow;
    std::shared_ptr<PendingReadback> pending_readback;
    bool locked = false;
  };
  struct Texture {
    std::function<void(uint32_t)> free_low;
    uint32_t id = 0, shell = 0, kind = 0, width = 0, height = 0, levels = 1,
             faces = 1, format = 0, usage = 0, pool = 0;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    bool dirty = true, render_target = false, depth = false;
    bool astc_disabled = false;
    std::string astc_key;
    std::vector<CpuLevel> cpu;
    std::shared_ptr<GpuImage> gpu;
    std::vector<std::shared_ptr<GpuImage>> spare_gpu;
    ~Texture() {
      if (free_low)
        for (auto &level : cpu)
          if (level.low)
            free_low(level.low);
    }
  };
  struct Surface {
    uint32_t shell = 0, parent_shell = 0, level = 0, face = 0;
    std::shared_ptr<Texture> texture;
    std::function<void(uint32_t)> release_parent;
    ~Surface() {
      if (parent_shell && release_parent)
        release_parent(parent_shell);
    }
  };
  std::shared_ptr<Surface> present_resolve;
  struct Shader {
    uint32_t shell = 0;
    std::vector<std::byte> raw;
    GameShader normal, alpha;
    ConstantUsage normal_usage, alpha_usage;
    std::vector<ConstantOverride> vs_overrides;
    std::set<uint32_t> normal_uniform_specs, alpha_uniform_specs;
    bool alpha_loaded = false, is_shadow_receiver = false;
    bool normal_rgb_policy = false, alpha_rgb_policy = false;
    bool normal_chain_policy = false, alpha_chain_policy = false;
    bool normal_shadow_clip_policy = false;
    bool normal_shadow_projection_policy = false;
    bool normal_shadow_gather_policy = false;
    bool is_postprocess_chain = false, postprocess_had_rgb_half = false;
    uint16_t normal_alpha_one_slots = 0;
    uint8_t normal_post_unit_specs = 0;
  };
  struct Declaration {
    uint32_t shell = 0;
    std::vector<legacy::VertexElement> elements;
  };
  std::array<std::shared_ptr<GpuImage>, 2> null_images;
  std::shared_ptr<GpuBuffer> zero_vertex_buffer;
  ResourceId null_sampler = 0;
  uint32_t null_diagnostics = 0, uniform_diagnostics = 0;
  std::unordered_map<uint32_t, std::shared_ptr<CpuBuffer>> buffers;
  std::unordered_map<uint32_t, std::shared_ptr<Texture>> textures;
  std::unordered_map<uint32_t, std::shared_ptr<Surface>> surfaces;
  std::unordered_map<uint32_t, std::shared_ptr<Shader>> shaders;
  std::unordered_map<uint32_t, std::shared_ptr<Declaration>> declarations;
  struct Stream {
    uint32_t shell = 0, offset = 0, stride = 0, frequency = 1;
  };
  struct FlatRsMap {
    std::array<uint32_t, 256> values{};
    std::array<uint64_t, 4> present{};
    std::map<uint32_t, uint32_t> extra;
    bool contains(uint32_t k) const {
      return k < 256 ? ((present[k >> 6] >> (k & 63)) & 1u) != 0 : extra.contains(k);
    }
    uint32_t at(uint32_t k) const {
      return k < 256 ? values[k] : extra.at(k);
    }
    size_t size() const {
      size_t n = extra.size();
      for (uint64_t w : present)
        n += size_t(__builtin_popcountll(w));
      return n;
    }
    bool set(uint32_t k, uint32_t v) {
      if (k < 256) {
        const uint64_t bit = 1ull << (k & 63);
        if ((present[k >> 6] & bit) && values[k] == v)
          return false;
        present[k >> 6] |= bit;
        values[k] = v;
        return true;
      }
      auto [it, inserted] = extra.emplace(k, v);
      if (!inserted && it->second == v)
        return false;
      it->second = v;
      return true;
    }
    bool get(uint32_t k, uint32_t &out) const {
      if (k < 256) {
        if (!((present[k >> 6] >> (k & 63)) & 1u))
          return false;
        out = values[k];
        return true;
      }
      auto it = extra.find(k);
      if (it == extra.end())
        return false;
      out = it->second;
      return true;
    }
    template <class Fn> void for_each(Fn &&fn) const {
      for (uint32_t w = 0; w < 4; ++w) {
        uint64_t mask = present[w];
        while (mask) {
          uint32_t b = uint32_t(__builtin_ctzll(mask));
          uint32_t k = (w << 6) + b;
          fn(k, values[k]);
          mask &= mask - 1;
        }
      }
      for (const auto &[k, v] : extra)
        fn(k, v);
    }
  };
  struct FlatSamplerMap {
    std::array<uint32_t, 16> values{};
    uint16_t present = 0;
    std::map<uint32_t, uint32_t> extra;
    bool set(uint32_t k, uint32_t v) {
      if (k < 16) {
        const uint16_t bit = uint16_t(1u << k);
        if ((present & bit) && values[k] == v)
          return false;
        present |= bit;
        values[k] = v;
        return true;
      }
      auto [it, inserted] = extra.emplace(k, v);
      if (!inserted && it->second == v)
        return false;
      it->second = v;
      return true;
    }
    uint32_t get_or(uint32_t k, uint32_t fallback) const {
      if (k < 16)
        return (present & (1u << k)) ? values[k] : fallback;
      auto it = extra.find(k);
      return it == extra.end() ? fallback : it->second;
    }
    bool get(uint32_t k, uint32_t &out) const {
      if (k < 16) {
        if (!(present & (1u << k)))
          return false;
        out = values[k];
        return true;
      }
      auto it = extra.find(k);
      if (it == extra.end())
        return false;
      out = it->second;
      return true;
    }
    template <class Fn> void for_each(Fn &&fn) const {
      uint16_t mask = present;
      while (mask) {
        uint32_t k = uint32_t(__builtin_ctz(mask));
        fn(k, values[k]);
        mask &= uint16_t(mask - 1);
      }
      for (const auto &[k, v] : extra)
        fn(k, v);
    }
  };
  struct State {
    FlatRsMap rs;
    std::array<FlatSamplerMap, 20> sampler;
    std::array<std::map<uint32_t, uint32_t>, 8> stage;
    std::array<uint32_t, 20> textures{};
    std::array<uint32_t, 4> targets{};
    uint32_t depth = 0, vs = 0, ps = 0, decl = 0, index = 0, fvf = 0;
    uint32_t vertex_binding_method = 0;
    std::array<Stream, 16> streams{};
    ShaderConstants vc{}, pc{};
    Viewport viewport{0, 0, 1600, 720, 0, 1};
    Rect scissor{0, 0, 1600, 720};
  } state;
  std::unordered_map<uint32_t, State> state_blocks;
  struct OcclusionPool {
    Device *device = nullptr;
    VkQueryPool pool = VK_NULL_HANDLE;
    ~OcclusionPool() {
      if (pool)
        device->vk.DestroyQueryPool(device->handle, pool, nullptr);
    }
  };
  struct QueryVersion {
    Device *device = nullptr;
    VkQueryPool pool = VK_NULL_HANDLE;
    // Occlusion versions share a flush's pool, but retain independent ranges.
    // Timestamp versions and the control path still own their pool directly.
    std::shared_ptr<OcclusionPool> shared_pool;
    struct CounterPool { Buffer buffer; };
    std::shared_ptr<CounterPool> counter_pool;
    uint32_t counter_slot = 0, counter_draws = 0;
    uint64_t counter_coverage_bound = 0;
    uint32_t first_query = 0;
    uint32_t used = 0;
    uint32_t capacity = 0;
    bool submitted = false;
    uint64_t submission_sequence = 0;
    ~QueryVersion() {
      if (pool && !shared_pool)
        device->vk.DestroyQueryPool(device->handle, pool, nullptr);
    }
  };
  struct Query {
    uint32_t type = 0;
    bool ended = false, active = false;
    std::shared_ptr<QueryVersion> version;
  };
  std::unordered_map<uint32_t, Query> queries;
  bool batch_query_pools = [] {
    const char *value = std::getenv("MGR_NATIVE_QUERY_POOL_BATCH");
    return !(value && std::strcmp(value, "0") == 0);
  }();
  uint32_t active_occlusion = 0;
  bool fatal_flush = false;
  // Controlled pass-scheduling experiment. Exact occlusion counters stay
  // precise; splitting their actual depth passes changes no draw or result.
  bool query_small_passes = false;
  uint32_t query_group_draws = 1;
  bool rgb_half_enabled = true;
  bool chain_half_enabled = true;
  bool bilinear_mip_enabled = [] {
    const char *value = std::getenv("MGR_NATIVE_BILINEAR_MIP");
    return value && !std::strcmp(value, "1");
  }();
  bool post_chain_enabled = [] {
    const char *value=std::getenv("MGR_NATIVE_POST_CHAIN");
    return !(value && !std::strcmp(value,"0"));
  }();
  bool water_params_enabled = [] {
    const char *value=std::getenv("MGR_NATIVE_WATER_PARAMS");
    return value && !std::strcmp(value,"1");
  }();
  uint32_t shadow_clip_policy = [] {
    const char *value = std::getenv("MGR_NATIVE_SHADOW_CLIP_POLICY");
    return value && !std::strcmp(value, "1") ? 1u :
           value && !std::strcmp(value, "2") ? 2u : 0u;
  }();
  // Experimental texture policy is opt-in through the existing live request
  // channel. Each queued draw also proves the image/sampler/offset contract.
  uint32_t shadow_gather_policy = 0;
  bool shader_query_counts = true, shader_query_counts_supported = false;
  bool prefer_main_big_cores = [] {
    const char *v=std::getenv("MGR_NATIVE_MAIN_BIG_CORES");
    return v && !std::strcmp(v,"1");
  }();
  bool main_placement_done = false;
  std::atomic<pid_t> render_placement_tid{0};
  bool cpu_phases = [] {
    const char *value = std::getenv("MGR_NATIVE_CPU_PHASES");
    return value && std::strcmp(value, "0") != 0;
  }();
  struct ApiPhase {
    uint64_t calls = 0, pending = 0;
    double wall_ms = 0, thread_ms = 0;
  };
  std::array<ApiPhase, 7> api_phases{};
  uint64_t api_phase_frame = ~uint64_t(0);
  std::chrono::steady_clock::time_point last_api_present{}, previous_api_end{};
  uint64_t last_present_thread_ns = 0;
  pid_t last_present_tid = 0, sample_tid = 0;
  uint32_t sample_cross_tid = 0;
  double sample_max_gap_ms = 0;
  uint32_t sample_gap_kind = 0, sample_gap_method = 0;
  static uint64_t thread_time_ns() {
    timespec t{};
    return clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) == 0
               ? uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec : 0;
  }
  static size_t api_category(const MgrGraphicsCall &c) {
    if ((c.kind == MGR_GFX_DEVICE && c.method == 17) ||
        (c.kind == MGR_GFX_SWAPCHAIN && c.method == 3)) return 0;
    if (c.kind == MGR_GFX_QUERY && c.method == 7) return 1;
    if ((c.kind == MGR_GFX_SURFACE && c.method == 13) ||
        ((c.kind == MGR_GFX_TEXTURE || c.kind == MGR_GFX_CUBE) && c.method == 19) ||
        (c.kind == MGR_GFX_DEVICE && c.method == 32)) return 2;
    if (c.kind == MGR_GFX_DEVICE && c.method >= 81 && c.method <= 84) return 3;
    if (c.kind == MGR_GFX_DEVICE &&
        (c.method == 57 || c.method == 65 || c.method == 69 ||
         c.method == 92 || c.method == 107 || c.method == 94 || c.method == 109 ||
         c.method == 100 || c.method == 104 || c.method == 37 || c.method == 39)) return 4;
    if (c.kind == MGR_GFX_QUERY) return 5;
    return 6;
  }
  struct ApiTimer {
    Impl &r;
    MgrGraphicsCall &call;
    uint64_t frame, cpu = 0;
    pid_t tid = 0;
    int first_cpu = -1;
    bool sampled = false, present_call = false, instrumented = false;
    std::chrono::steady_clock::time_point start{};
    ApiTimer(Impl &owner, MgrGraphicsCall &c) : r(owner), call(c), frame(r.frames) {
      if (!r.cpu_phases) return;
      present_call = api_category(c) == 0;
      sampled = frame % 120 == 0;
      if (!sampled && !present_call) return;
      start = std::chrono::steady_clock::now();
      cpu = thread_time_ns(); tid = gettid(); first_cpu = sched_getcpu();
      instrumented = r.profile_requested || (r.profiling && frame % 60 == 0);
      if (!sampled) return;
      if (r.api_phase_frame != frame) {
        r.api_phase_frame = frame; r.api_phases = {}; r.sample_tid = tid;
        r.sample_cross_tid = 0; r.sample_max_gap_ms = 0;
        r.previous_api_end = r.last_api_present;
      }
      r.sample_cross_tid += tid != r.sample_tid;
      if (r.previous_api_end.time_since_epoch().count()) {
        auto gap = std::chrono::duration<double,std::milli>(start-r.previous_api_end).count();
        if (gap > r.sample_max_gap_ms) {
          r.sample_max_gap_ms = gap; r.sample_gap_kind = c.kind;
          r.sample_gap_method = c.method;
        }
      }
    }
    ~ApiTimer() {
      if (!sampled && !present_call) return;
      const auto end = std::chrono::steady_clock::now();
      const auto end_cpu = thread_time_ns();
      auto ms = [](auto a, auto b) {
        return std::chrono::duration<double,std::milli>(a-b).count();
      };
      if (sampled) {
        auto &phase = r.api_phases[api_category(call)];
        ++phase.calls; phase.wall_ms += ms(end,start);
        if (cpu && end_cpu >= cpu) phase.thread_ms += double(end_cpu-cpu)/1e6;
        if (call.kind == MGR_GFX_QUERY && call.method == 7 && call.result == 1)
          ++phase.pending;
        r.previous_api_end = end;
      }
      if (!present_call || r.frames == frame) return;
      if (sampled && r.last_api_present.time_since_epoch().count()) {
        double api_wall = 0, api_cpu = 0;
        for (const auto &p : r.api_phases) {api_wall += p.wall_ms; api_cpu += p.thread_ms;}
        const double interval = ms(end,r.last_api_present);
        const double full_cpu = tid == r.last_present_tid && r.last_present_thread_ns &&
                                 end_cpu >= r.last_present_thread_ns
                                    ? double(end_cpu-r.last_present_thread_ns)/1e6 : -1;
        std::fprintf(stderr,
            "[MGR Vulkan FRAME CPU] frame=%llu tid=%d cpu_begin=%d cpu_end=%d "
            "interval_ms=%.3f api_wall_ms=%.3f api_thread_ms=%.3f "
            "outside_api_wall_ms=%.3f frame_thread_ms=%.3f "
            "max_outside_gap_ms=%.3f gap_before_kind=%u gap_before_method=%u "
            "cross_tid_calls=%u instrumented=%u\n",
            static_cast<unsigned long long>(frame), int(tid), first_cpu, sched_getcpu(),
            interval, api_wall, api_cpu, interval-api_wall, full_cpu,
            r.sample_max_gap_ms, r.sample_gap_kind, r.sample_gap_method,
            r.sample_cross_tid, instrumented ? 1u : 0u);
        constexpr const char *names[]{"present","getdata","readback_lock","draw",
                                     "state","query_issue","other"};
        for (size_t i=0;i<r.api_phases.size();++i) {
          const auto &p=r.api_phases[i];
          std::fprintf(stderr,
              "[MGR Vulkan API CPU] frame=%llu category=%s calls=%llu pending=%llu "
              "wall_ms=%.3f thread_ms=%.3f instrumented=%u\n",
              static_cast<unsigned long long>(frame), names[i],
              static_cast<unsigned long long>(p.calls),
              static_cast<unsigned long long>(p.pending),p.wall_ms,p.thread_ms,
              instrumented ? 1u : 0u);
        }
      }
      r.last_api_present=end; r.last_present_thread_ns=end_cpu; r.last_present_tid=tid;
    }
  };
  bool profiling = [] {
    const char *value = std::getenv("MGR_NATIVE_PROFILE");
    return value && *value && std::strcmp(value, "0") != 0;
  }();
  bool profile_detail_dumped = false;
  bool profile_requested = false;
  uint64_t profile_poll_frame = ~uint64_t(0);
  std::string profile_request_path = [] {
    const char *value = std::getenv("MGR_NATIVE_PROFILE_REQUEST");
    return value ? std::string(value) : std::string();
  }();
  bool profile_ops = [] {
    const char *value = std::getenv("MGR_NATIVE_PROFILE_OPS");
    return value && *value && std::strcmp(value, "0") != 0;
  }();
  enum class ClearMode { Merge, Legacy, Ab };
  ClearMode clear_mode = ClearMode::Merge;
  bool merge_clears = true;
  struct FileCloser {
    void operator()(std::FILE *file) const noexcept {
      if (file)
        std::fclose(file);
    }
  };
  std::unique_ptr<std::FILE, FileCloser> frame_log;
  std::optional<std::chrono::steady_clock::time_point> previous_present_end;
  uint64_t previous_present_draws = 0;
  void choose_clear_policy() {
    if (clear_mode != ClearMode::Ab) {
      merge_clears = clear_mode == ClearMode::Merge;
      return;
    }
    // Each four-frame block contains exactly two of each policy. Hash the
    // block into a balanced permutation, avoiding engine odd/even correlation.
    uint64_t hash = frames / 4 + 0x9e3779b97f4a7c15ull;
    hash = (hash ^ (hash >> 30)) * 0xbf58476d1ce4e5b9ull;
    hash = (hash ^ (hash >> 27)) * 0x94d049bb133111ebull;
    hash ^= hash >> 31;
    constexpr uint8_t permutations[]{3, 5, 6, 9, 10, 12};
    merge_clears = (permutations[hash % 6] >> (frames % 4)) & 1;
  }
  std::map<uint32_t, std::array<float, 16>> transforms;
  std::array<uint8_t, 68> material{};
  std::map<uint32_t, std::array<uint8_t, 104>> lights;
  std::map<uint32_t, bool> light_enable;
  std::map<uint32_t, std::array<float, 4>> clip_planes;
  std::array<uint8_t, 8> clip_status{};
  std::array<uint16_t, 768> gamma{};
  uint32_t current_palette = 0;
  bool scene = false, record_state = false, cursor = false;
  struct BasePipelineSpec {
    PipelineSpec spec;
    DepthBehavior depth_behavior;
    bool alpha_test = false, point_sprite = false;
  };
  struct FrameOp {
    enum Kind {
      DrawKind,
      ClearKind,
      CopyKind,
      QueryBeginKind,
      QueryEndKind,
      EventEndKind,
      ReadbackKind
    } kind = DrawKind;
    std::shared_ptr<QueryVersion> query;
    std::shared_ptr<PendingReadback> readback;
    std::array<std::shared_ptr<Surface>, 4> targets{};
    std::shared_ptr<Surface> depth;
    DrawState draw;
    std::array<VertexStream, 16> draw_streams{};
    uint8_t draw_stream_count = 0;
    uint32_t base_pipeline = UINT32_MAX;
    uint32_t vc_offset = 0, vc_size = 0, pc_offset = 0, pc_size = 0;
    bool active_query = false, shadow_zero_cascade = false,
         shadow_unit_bounds = false, shadow_r8 = false;
    bool rgb_half_enabled = true;
    bool chain_half_enabled = true;
    uint32_t shadow_clip_policy = 0;
    uint32_t shadow_gather_policy = 0;
    uint8_t post_unit_mask = 0;
    struct UniformSampler {
      GpuImage *image = nullptr;
      uint32_t border_axes = 0;
      std::array<float, 4> border{};
      bool alpha_one_eligible = false;
    };
    std::array<UniformSampler, 16> uniform_samplers;
    std::vector<std::string> texture_diagnostics;
    std::shared_ptr<Shader> vs, ps;
    std::array<GpuBuffer *, 17> buffer_keep{};
    uint8_t buffer_keep_count = 0;
    std::array<GpuImage *, 20> texture_keep{};
    uint8_t texture_keep_count = 0;
    uint32_t clear_flags = 0, color = 0, stencil = 0;
    float clear_z = 1;
    std::vector<Rect> rects;
    std::shared_ptr<Surface> source, destination;
    std::shared_ptr<GpuImage> copy_source, copy_destination;
    Rect source_rect{}, destination_rect{};
    uint32_t filter = 0;
    bool srgb_write = false;
    bool full_color_overwrite = false;
    bool fused_shadow = false, shadow_stencil_replay = false;
  };
  std::vector<FrameOp> frame;
  // Bound Vulkan staging independently of the number of SYSTEMMEM surfaces.
  // CPU results belong to their actual destination until first observation.
  std::vector<std::weak_ptr<PendingReadback>> pending_readbacks;
  uint32_t bound_readback_mask = 0;
  static constexpr VkDeviceSize readback_staging_budget = 16 * 1024 * 1024;
  bool defer_readbacks = [] {
    const char *value = std::getenv("MGR_NATIVE_DEFER_READBACK");
    return !(value && !std::strcmp(value, "0"));
  }();
  // Previous submitted frame, kept alive until its fence is retired so that
  // use_count()==1 in-place resource reuse can never touch in-flight data.
  std::vector<FrameOp> inflight_frame;
  bool fused_shadows_enabled = false;
  bool dead_copies_enabled = true;
  uint32_t menu_ab_mode = 0;
  bool merge_ds0_enabled = true;
  uint32_t fdm_mode = 0;
  std::array<ResourceId, 2> fdm_ids{0, 0};
  std::array<bool, 2> fdm_uploaded{false, false};
  bool mp_batch_enabled = true;
  bool model_half_enabled = [] {
    const char *value = std::getenv("MGR_NATIVE_MODEL_RGB_HALF");
    return value && !std::strcmp(value, "1");
  }();
  bool softpt_gather_enabled = [] {
    const char *value = std::getenv("MGR_NATIVE_SOFTPT_GATHER");
    return value && !std::strcmp(value, "1");
  }();
  bool sp_batch_enabled = false;
  uint32_t half_softpt_mode = 2;
  uint32_t half_softpt_w = 0, half_softpt_h = 0;
  // The old half-shadow rewrite left original resource observers and cached
  // uniform proofs pointing at an image no longer rendered. Keep requests
  // recognizable, but fail closed until a versioned producer/consumer path
  // preserves copies, readbacks, other samplers and future-frame readers.
  ResourceId half_color_id = 0, half_depth_id = 0, half_lin_depth_id = 0;
  ResourceId half_sampler_id = 0, half_depth_sampler_id = 0;
  ResourceId half_depth_pipe = 0;
  std::unordered_map<uint64_t, ResourceId> half_comp_pipes;
  std::unordered_map<ResourceId, ResourceId> half_softpt_pipes;
  ResourceId half_shadow_color_id = 0, half_shadow_depth_id = 0;
  std::shared_ptr<Surface> half_shadow_color_surface, half_shadow_depth_surface;
  ResourceId half_shadow_map_id = 0, half_shadow_map_ds_id = 0;
  std::shared_ptr<Surface> half_shadow_map_surface, half_shadow_map_ds_surface;
  ResourceId half_post_copy_id = 0, quarter_post_copy_id = 0, quarter_snap_copy_id = 0;
  std::shared_ptr<GpuImage> half_post_copy_gpu, quarter_post_copy_gpu, quarter_snap_copy_gpu;
  std::unordered_map<const uint32_t *, std::vector<uint32_t>> half_shadow_spirv_cache;
  std::unordered_map<ResourceId, ResourceId> mp_batch_pipelines;
  struct GatherPipeline {
    uint32_t base;
    std::shared_ptr<Shader> vs, ps;
  };
  std::unordered_map<uint32_t, GatherPipeline> softpt_gather_pipelines;

  void ensure_half_softpt_images(uint32_t w, uint32_t h);
  void ensure_half_shadow_images();
  void ensure_half_post_images();
  static bool is_softpt_depth_shader(const std::string &label) {
    return label.find("espshaderpointlight2") != std::string::npos ||
           label.find("espshaderpointlight3d") != std::string::npos ||
           label.find("espshadertonecurvemasksp") != std::string::npos ||
           label.find("espshadersoftpttonecurve") != std::string::npos ||
           label.find("EspShaderSoftPT3D_TexBlend") != std::string::npos;
  }
  ResourceId get_half_comp_pipe(VkRenderPass rp, uint32_t subpass);
  std::span<const uint32_t> patch_shadow_receiver_r8_spirv(std::span<const uint32_t> src);
  void gather_softpt_quads(bool detail);
  std::shared_ptr<GpuImage> fused_near_image;
  std::shared_ptr<Shader> fused_vs_shader, fused_ps_shader;
  const Shader *fused_original_vs = nullptr, *fused_original_ps = nullptr;
  uint32_t fused_pipeline = UINT32_MAX;
  uint32_t fused_original_base = UINT32_MAX;
  std::map<uint32_t,uint32_t> shadow_replay_pipeline_bases;
  struct DeferredShadowStencil {
    std::vector<FrameOp> operations;
    std::array<ShaderConstants,2> vertex{}, fragment{};
    FrameResources resources;
    ResourceId depth = 0;
    uint32_t near_base = UINT32_MAX, far_base = UINT32_MAX;
  } deferred_shadow_stencil;
  bool pipeline_frames = true;
  uint64_t cumulative_overlap_flushes = 0, maintenance_retire_flushes = 0;
  bool fuse_snapshots = true;
  bool fuse_snapshot_tail = true;
  bool snapshot_shader_resolve = true;
  std::map<std::tuple<uint32_t, uint32_t, VkFormat>, std::shared_ptr<GpuImage>>
      snapshot_scratch;
  bool cache_versions = true;
  bool batch_quads = true;
  uint32_t quad_diagnostics = 0;
  std::unordered_map<uint32_t, uint32_t> restart_pipelines;
  std::vector<std::byte> const_arena;
  std::unordered_map<VertexLayoutKey, legacy::VertexLayout, VertexLayoutKeyHash>
      vertex_layout_cache;
  std::vector<BasePipelineSpec> base_pipeline_storage;
  std::unordered_map<std::string, uint32_t> base_pipeline_map;
  std::string base_key_scratch, uniform_key_scratch;
  std::unordered_map<ResolvedPipelineKey, ResourceId, ResolvedPipelineKeyHash>
      fast_pipelines;
  std::unordered_map<std::string, ResourceId> uniform_pipelines, samplers;
  uint64_t rs_generation = 1, cached_rs_key_gen = 0;
  std::string cached_rs_key;
  struct ResolvedCache {
    uint64_t rs_gen = 0;
    uint32_t topology = 0, target_count = 0;
    VkSampleCountFlagBits target0_samples = VK_SAMPLE_COUNT_1_BIT;
    bool has_vs = false, has_ps = false, valid = false;
    legacy::ResolvedState value;
  } resolved_cache;
  struct SamplerCacheEntry {
    bool valid = false, srgb_texture = false;
    ResourceId id = 0;
    VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  };
  std::array<SamplerCacheEntry, 20> sampler_cache{};
  std::unordered_map<VkFormat, bool> vertex_format_support;
  struct UpArena {
    std::shared_ptr<GpuBuffer> buffer;
    VkDeviceSize capacity = 0, offset = 0;
    void reset() {
      buffer.reset();
      capacity = 0;
      offset = 0;
    }
  } up_arena, up_arena_spare;
  // Wait for the (single) in-flight frame and release everything it pinned.
  void retire() {
    renderer.wait_all();
    inflight_frame.clear();
    inflight_resources.clear();
  }
  void invalidate_sampler_cache() {
    for (auto &entry : sampler_cache)
      entry.valid = false;
  }
  uint64_t frames = 0, draws = 0;
  uint32_t shadow_snapshots = 0;
  std::chrono::steady_clock::time_point start =
                                            std::chrono::steady_clock::now(),
                                        last = start;
  Impl(Device &device, GameCallbacks callbacks);
  ~Impl();
  uint32_t make(uint32_t kind, uint32_t id) { return cb.make_object(kind, id); }
  uint32_t retain(uint32_t shell) {
    if (shell)
      ++ptr<MgrGraphicsObject>(shell)->refs;
    return shell;
  }
  void release_resource(uint32_t kind, uint32_t id);
  void drop(uint32_t shell);
  void bind(uint32_t &destination, uint32_t value);
  void retain_state(State &s);
  void drop_state(State &s);
  std::shared_ptr<CpuBuffer> buffer(uint32_t shell) {
    auto i = buffers.find(object_id(shell));
    if (i == buffers.end())
      throw std::invalid_argument("Unknown native buffer");
    return i->second;
  }
  std::shared_ptr<Texture> texture(uint32_t shell) {
    auto i = textures.find(object_id(shell));
    if (i == textures.end())
      throw std::invalid_argument("Unknown native texture");
    return i->second;
  }
  std::shared_ptr<Surface> surface(uint32_t shell) {
    if (!shell)
      return {};
    auto i = surfaces.find(object_id(shell));
    if (i == surfaces.end())
      throw std::invalid_argument("Unknown native surface");
    return i->second;
  }
  std::shared_ptr<Shader> shader(uint32_t shell) {
    auto i = shaders.find(object_id(shell));
    if (i == shaders.end())
      throw std::invalid_argument("Unknown native shader");
    return i->second;
  }
  uint32_t create_buffer(uint32_t kind, uint32_t length, uint32_t usage,
                         uint32_t format, uint32_t pool, uint32_t fvf);
  std::shared_ptr<GpuBuffer> gpu_buffer(const std::shared_ptr<CpuBuffer> &b);
  struct UpSlice {
    std::shared_ptr<GpuBuffer> buffer;
    VkDeviceSize offset = 0;
  };
  UpSlice alloc_up(const void *data, uint32_t bytes);
  std::shared_ptr<Texture> new_texture(uint32_t kind, uint32_t width, uint32_t height,
                                       uint32_t levels, uint32_t usage, uint32_t format,
                                       uint32_t pool,
                                       VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT);
  uint32_t new_surface(const std::shared_ptr<Texture> &t, uint32_t level = 0,
                       uint32_t face = 0);
  std::unordered_set<uint64_t> astc_bindings;
  uint32_t astc_diagnostics = 0;
  bool astc_runtime_enabled = true;
  void native_texture(const std::shared_ptr<Texture> &t);
  std::shared_ptr<GpuImage> cached_astc_texture(const std::shared_ptr<Texture> &t);
  std::shared_ptr<GpuImage> gpu_texture(const std::shared_ptr<Texture> &t);
  std::shared_ptr<GpuImage> null_image(uint8_t dimension);
  SurfaceDesc desc(const std::shared_ptr<Surface> &s);
  void lock_level(const std::shared_ptr<Texture> &t, uint32_t level,
                  uint32_t face, uint32_t locked, uint32_t rect, uint32_t flags);
  void unlock_level(const std::shared_ptr<Texture> &t, uint32_t level, uint32_t face);
  void caps(uint32_t address);
  bool check_format(uint32_t fmt, uint32_t usage);
  DisplayMode mode() const { return {width, height, 60, 22}; }
  VkSampleCountFlagBits sample_count(uint32_t type);
  void reset(uint32_t address);
  void readback(const std::shared_ptr<Texture> &t, uint32_t level,
                uint32_t face, CpuLevel &c);
  void finish_readback(const std::shared_ptr<PendingReadback> &pending);
  void resolve_readback(CpuLevel &level);
  void queue_readback(const std::shared_ptr<Surface> &source, CpuLevel &level);
  void refresh_bound_readback(uint32_t slot);
  void refresh_bound_readbacks();
  void resolve_bound_readbacks();
  uint32_t sampler_index(uint32_t stage) {
    return stage < 16 ? stage : stage >= 257 && stage <= 260 ? stage - 241 : 0;
  }
  const legacy::ResolvedState &resolved(uint32_t topology);
  const SamplerCacheEntry &sampler_entry(uint32_t i);
  struct UpOverride {
    std::shared_ptr<GpuBuffer> vertex_buffer, index_buffer;
    VkDeviceSize vertex_offset = 0, index_offset = 0;
    uint32_t vertex_stride = 0;
    VkIndexType index_type = VK_INDEX_TYPE_UINT16;
    bool has_index = false;
    std::span<const std::byte> vertex_data;
  };
  void enqueue_draw(uint32_t topology, uint32_t start, uint32_t primitive_count,
                    bool indexed, int32_t base_vertex = 0,
                    const UpOverride *up = nullptr);
  void enqueue_clear(uint32_t flags, uint32_t color, float z, uint32_t stencil,
                     uint32_t count, uint32_t rects);
  TargetsKey targets_key(const FrameOp &op) {
    TargetsKey k;
    for (size_t i = 0; i < 4; ++i)
      k.targets[i] = op.targets[i] ? op.targets[i]->texture->gpu->id : 0;
    k.depth = op.depth ? op.depth->texture->gpu->id : 0;
    k.srgb_write = op.srgb_write;
    if (op.targets[0])
      k.samples = uint32_t(op.targets[0]->texture->samples);
    return k;
  }
  std::optional<size_t> overwritten_before_use(const std::shared_ptr<Surface> &surface,
                                               VkImageAspectFlagBits aspect,
                                               size_t after_op);
  void flush(ResourceId present_target = 0, const char *reason = "unspecified");
#include "fused_shadow_runtime.inc"
  void flush_recorded(ResourceId present_target, const char *reason);
  void poll_profile_request();
  void present();
  int32_t direct3d(MgrGraphicsCall &c);
  int32_t device(MgrGraphicsCall &c);
  int32_t resource(MgrGraphicsCall &c);
};
} // namespace mgr::vulkan
