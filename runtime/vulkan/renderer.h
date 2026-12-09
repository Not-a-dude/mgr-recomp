#pragma once
#include "backend.h"
#include "render_graph.h"
#include <memory>
#include <optional>
#include <stdexcept>
#include <unordered_map>

namespace mgr::vulkan {
using ResourceId = uint32_t;
// ID bits: kind:2 | generation:16 | slot:14. Exhausted generations retire a
// slot permanently instead of allowing a stale ID to become valid again.
template <class T, uint32_t Kind> class ResourceTable {
  static_assert(Kind < 4);
  struct Slot {
    uint32_t generation = 1;
    std::optional<T> value;
  };
  std::vector<Slot> slots_;
  std::vector<uint32_t> free_slots_;

public:
  ResourceId insert(T value) {
    if (!free_slots_.empty()) {
      uint32_t i = free_slots_.back();
      slots_[i].value.emplace(std::move(value));
      free_slots_.pop_back();
      return (Kind << 30) | (slots_[i].generation << 14) | i;
    }
    if (slots_.size() >= 0x4000)
      throw std::runtime_error("Native resource table exhausted");
    uint32_t i = slots_.size();
    slots_.push_back(Slot{});
    slots_.back().value.emplace(std::move(value));
    return (Kind << 30) | (1u << 14) | i;
  }
  T &get(ResourceId id) {
    uint32_t i = id & 0x3fff, g = (id >> 14) & 0xffff;
    if ((id >> 30) != Kind || i >= slots_.size() || !slots_[i].value ||
        slots_[i].generation != g)
      throw std::invalid_argument("Invalid/stale native resource ID");
    return *slots_[i].value;
  }
  const T &get(ResourceId id) const {
    uint32_t i = id & 0x3fff, g = (id >> 14) & 0xffff;
    if ((id >> 30) != Kind || i >= slots_.size() || !slots_[i].value ||
        slots_[i].generation != g)
      throw std::invalid_argument("Invalid/stale native resource ID");
    return *slots_[i].value;
  }
  void erase(ResourceId id) {
    get(id);
    auto &s = slots_[id & 0x3fff];
    s.value.reset();
    ++s.generation;
    if (s.generation <= 0xffff)
      free_slots_.push_back(id & 0x3fff);
  }
  void clear() {
    slots_.clear();
    free_slots_.clear();
  }
};
struct TextureBinding {
  ResourceId image = 0, sampler = 0;
  bool srgb = false;
  bool operator==(const TextureBinding &) const = default;
};
struct VertexStream {
  ResourceId buffer = 0;
  VkDeviceSize offset = 0;
  uint32_t binding = 0;
};
struct ConstantSpan {
  uint16_t offset = 0;
  uint16_t size = 0;
};
struct ConstantUsage {
  std::vector<ConstantSpan> spans;
  uint32_t total_bytes = 0;
  bool full = false;
};
ConstantUsage analyze_shader_constants(std::span<const uint32_t> code,
                                       uint32_t expected_binding);
ConstantUsage merge_constant_usage(const ConstantUsage &a,
                                   const ConstantUsage &b);
struct ConstantOverride {
  uint32_t index = 0;
  std::array<uint32_t, 4> bits{};
};
struct DrawState {
  ResourceId pipeline = 0;
  std::array<TextureBinding, 4> vertex_textures{};
  std::array<TextureBinding, 16> fragment_textures{};
  std::array<float, 8> correction{0, 0, 1, 0, 0, 0, 0, 0};
  std::vector<VertexStream> streams;
  std::optional<ResourceId> index_buffer;
  VkDeviceSize index_offset = 0;
  VkIndexType index_type = VK_INDEX_TYPE_UINT16;
  uint32_t count = 0, instances = 1, first = 0, first_instance = 0;
  int32_t base_vertex = 0;
  VkViewport viewport{0, 0, 1, 1, 0, 1};
  VkRect2D scissor{{0, 0}, {1, 1}};
  std::array<float, 4> blend_constants{};
  uint32_t stencil_reference = 0;
  uint32_t query_counter_slot = UINT32_MAX;
};
struct Draw : DrawState {
  ShaderConstants vertex_constants{}, fragment_constants{};
};
class Renderer;
// One render-thread recorder. Captures each draw's descriptor and constant
// state once; no UBO/descriptor reuse until this batch's fence is retired.
class Batch {
  struct Work;
  Renderer *renderer_;
  std::unique_ptr<Work> work_;
  bool in_pass_ = false;
  uint32_t subpass_ = 0, subpass_count_ = 0;
  VkRenderPass pass_ = VK_NULL_HANDLE;
  VkPipeline bound_pipeline_ = VK_NULL_HANDLE;
  VkDescriptorSet bound_set1_ = VK_NULL_HANDLE;
  VkDescriptorSet bound_set2_ = VK_NULL_HANDLE;
  bool has_viewport_ = false, has_scissor_ = false, has_blend_ = false,
       has_stencil_ = false, has_correction_ = false;
  VkViewport bound_viewport_{};
  VkRect2D bound_scissor_{};
  std::array<float, 4> bound_blend_{};
  uint32_t bound_stencil_ = 0;
  std::array<float, 8> bound_correction_{};
  uint32_t bound_query_counter_slot_ = UINT32_MAX;
  bool descriptor_bindings_frozen_ = false;
  std::vector<std::pair<ResourceId, VkImageLayout>> layouts_;
  std::vector<std::pair<ResourceId, VkImageLayout>> pass_final_;
  std::vector<uint32_t> compatibility_;
  struct SubpassShape {
    uint32_t colors = 0;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkImageAspectFlags depth_aspects = 0;
    std::vector<ResourceId> inputs;
  };
  std::vector<SubpassShape> shapes_;
  uint32_t pass_width_ = 0, pass_height_ = 0;
  explicit Batch(Renderer &, uint32_t max_draws);
  friend class Renderer;
  VkImageLayout layout(ResourceId);
  void set_layout(ResourceId, VkImageLayout);
  void reset_bound_state();
  void draw_impl(const DrawState &draw, std::span<const VertexStream> streams,
                 const Draw *full_draw, const ConstantUsage *vs_usage,
                 std::span<const std::byte> packed_vs,
                 const ConstantUsage *ps_usage,
                 std::span<const std::byte> packed_ps,
                 std::span<const ConstantOverride> vs_overrides);

public:
  ~Batch();
  Batch(const Batch &) = delete;
  Batch &operator=(const Batch &) = delete;
  VkCommandBuffer command() const;
  VkRenderPass render_pass() const { return pass_; }
  uint32_t subpass() const { return subpass_; }
  // Includes transitions recorded in this batch, before fence retirement.
  VkImageLayout tracked_layout(ResourceId image) { return layout(image); }
  // Borrowed storage allocation; caller retains it through actual submission
  // completion. Configure once before any pass, never update between draws.
  void set_query_counter_buffer(VkBuffer buffer, VkDeviceSize byte_range);
  void begin_pass(const RenderPassPlan &,
                  std::span<const ResourceId> attachments,
                  std::span<const VkClearValue> clears);
  void begin_pass(const RenderPassPlan &,
                  std::span<const ResourceId> attachments,
                  std::span<const VkClearValue> clears,
                  bool final_shader_resolve);
  void next_subpass();
  // Full single-sample UNORM color snapshot in the current input-only subpass.
  // This draw is outside application occlusion-query segments.
  void copy_color_input(ResourceId source);
  void end_pass();
  void transition(ResourceId image, VkImageLayout next,
                  VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                  VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access);
  // Outside a render pass. Copies caller data immediately; records only,
  // with staging owned by this batch until its submission fence is retired.
  // Does not submit/wait. Validation failures record no upload commands.
  void upload_image(ResourceId image, std::span<const std::byte> data,
                    std::span<const VkBufferImageCopy> regions);
  void draw(const Draw &);
  uint32_t push_batch_item(std::span<const std::byte> item_bytes);
  VkRenderPass current_render_pass() const { return pass_; }
  uint32_t current_subpass() const { return subpass_; }
  void draw_packed(const DrawState &draw,
                   std::span<const VertexStream> streams,
                   const ConstantUsage &vs_usage,
                   std::span<const std::byte> packed_vs,
                   const ConstantUsage &ps_usage,
                   std::span<const std::byte> packed_ps,
                   std::span<const ConstantOverride> vs_overrides = {});
  // Monotonic identity of this submission; it remains valid after Work/fence
  // recycling and can be used for conservative event-query completion.
  uint64_t submit();
};
class Renderer {
  friend class Batch;
  struct Texture {
    Image image;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
  };
  struct Sampler {
    Device *device = nullptr;
    VkSampler handle = VK_NULL_HANDLE;
    Sampler() = default;
    Sampler(Device &, VkSampler);
    ~Sampler();
    Sampler(Sampler &&) noexcept;
    Sampler &operator=(Sampler &&) noexcept;
    Sampler(const Sampler &) = delete;
    Sampler &operator=(const Sampler &) = delete;
  };
  struct Pipeline {
    Device *device = nullptr;
    VkPipeline handle = VK_NULL_HANDLE;
    uint32_t subpass = 0, vs_samplers = 0, ps_samplers = 0;
    ConstantUsage vs_constants, ps_constants;
    std::vector<uint32_t> compatibility;
    Pipeline() = default;
    ~Pipeline();
    Pipeline(Pipeline &&) noexcept;
    Pipeline &operator=(Pipeline &&) noexcept;
    Pipeline(const Pipeline &) = delete;
    Pipeline &operator=(const Pipeline &) = delete;
  };
  Device &device_;
  ShaderLayout layout_;
  struct BufferResource {
    Buffer buffer;
    VkBufferUsageFlags usage = 0;
  };
  ResourceTable<BufferResource, 0> buffers_;
  ResourceTable<Texture, 1> textures_;
  ResourceTable<Sampler, 2> samplers_;
  ResourceTable<Pipeline, 3> pipelines_;
  struct CachedFramebuffer {
    VkFramebuffer handle = VK_NULL_HANDLE;
    std::vector<ResourceId> image_ids;
  };
  std::unordered_map<std::string, VkRenderPass> render_pass_cache_;
  std::unordered_map<std::string, VkPipeline> color_copy_pipelines_;
  std::unordered_map<std::string, CachedFramebuffer> framebuffer_cache_;
  std::vector<std::unique_ptr<Batch::Work>> pending_;
  std::vector<std::unique_ptr<Batch::Work>> recycled_work_;
  uint64_t submitted_sequence_ = 0, completed_sequence_ = 0;
  bool recording_ = false;
  Batch *active_ = nullptr;
  long recording_tid_ = 0;
  // Optional one-frame-in-flight mode. Resource creation and buffer writes
  // may then happen while submitted batches are pending (callers guarantee a
  // written buffer range is not in flight); destruction is deferred to the next
  // wait_all(). Default false keeps the strict synchronous contract.
  bool async_resources_ = false;
  std::vector<ResourceId> deferred_buffers_, deferred_images_,
      deferred_samplers_, deferred_pipelines_;
  void require_mutable() const;
  void require_retired() const;
  bool defer_destroy(std::vector<ResourceId> &list, ResourceId id);
  void retire_pending_work();

public:
  explicit Renderer(Device &);
  ~Renderer();
  Renderer(const Renderer &) = delete;
  Renderer &operator=(const Renderer &) = delete;
  ResourceId create_buffer(VkDeviceSize size, VkBufferUsageFlags usage,
                           std::span<const std::byte> initial = {});
  void write_buffer(ResourceId, VkDeviceSize offset,
                    std::span<const std::byte>);
  ResourceId create_image(const ImageSpec &);
  VkImageLayout image_layout(ResourceId id) const {
    return textures_.get(id).layout;
  }
  // regions must cover valid buffer/image subresources; Vulkan validates
  // pitches. This synchronous load-time operation is forbidden while batches
  // are active.
  void upload_image(ResourceId, std::span<const std::byte>,
                    std::span<const VkBufferImageCopy> regions);
  ResourceId create_sampler(const VkSamplerCreateInfo &);
  // New pipeline creation is allowed during recording, e.g. with
  // Batch::render_pass. Descriptor requirements are derived from SPIR-V
  // DescriptorSet/Binding declarations.
  ResourceId create_pipeline(PipelineSpec spec);
  void destroy_buffer(ResourceId);
  void destroy_image(ResourceId);
  void destroy_sampler(ResourceId);
  void destroy_pipeline(ResourceId);
  std::unique_ptr<Batch> begin_batch(uint32_t max_draws = 256);
  void wait_all();
  // Wait/recycle only previously submitted work while preserving the current
  // recorder. Deferred resource IDs stay alive until an ordinary wait_all().
  void retire_previous_while_recording();
  // Nonblocking real fence poll. Retired submission identities never refer to
  // reset/recycled fences. A later completion also proves all earlier ones.
  bool submission_complete(uint64_t sequence);
  void set_async_resources(bool enabled) { async_resources_ = enabled; }
  bool has_pending() const { return !pending_.empty(); }
  size_t deferred_destruction_count() const {
    return deferred_buffers_.size() + deferred_images_.size() +
           deferred_samplers_.size() + deferred_pipelines_.size();
  }
  Device &device() { return device_; }
  VkPipelineLayout pipeline_layout() const { return layout_.handle; }
  // Native integration/testing only; IDs remain the guest-facing resource
  // identity.
  const Image &image(ResourceId id) { return textures_.get(id).image; }
  const Buffer &buffer(ResourceId id) { return buffers_.get(id).buffer; }
};
} // namespace mgr::vulkan
