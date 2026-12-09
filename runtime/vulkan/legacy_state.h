#pragma once
#include "backend.h"
#include "render_graph.h"
#include <array>
#include <functional>
#include <stdexcept>

namespace mgr::vulkan::legacy {
// Numeric input values are D3D9 guest ABI values, not host Wine structures.
struct Format {
  VkFormat linear = VK_FORMAT_UNDEFINED, srgb = VK_FORMAT_UNDEFINED;
  VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT;
  VkComponentMapping components{
      VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
      VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
  bool premultiplied = false;
};
Format format(uint32_t guest_format);
VkIndexType index_type(uint32_t guest_format);
struct Primitive {
  VkPrimitiveTopology topology;
  uint32_t element_count;
};
Primitive primitive(uint32_t type, uint32_t primitive_count);
VkCompareOp compare(uint32_t value);

struct AlphaTest {
  bool enabled = false;
  VkCompareOp compare = VK_COMPARE_OP_ALWAYS;
  uint8_t reference = 0;
};
struct ResolvedState {
  PipelineSpec pipeline;
  AlphaTest alpha;
  bool scissor = false, srgb_write = false;
  uint32_t stencil_reference = 0;
  std::array<float, 4> blend_constants{};
  DepthBehavior depth_behavior;
};
class RenderState {
  static constexpr uint32_t kMaxState = 210;
  std::array<uint32_t, kMaxState> values_{};

public:
  RenderState(); // D3D9 defaults for the supported subset.
  bool try_set(uint32_t state, uint32_t value);
  void set(uint32_t state, uint32_t value);
  uint32_t get(uint32_t state) const;
  // winding_flipped is the verified legacy->native viewport/position policy.
  // Alpha-test/sRGB/scissor are explicit obligations in the result, not
  // ignored.
  ResolvedState resolve(uint32_t color_attachments, bool winding_flipped) const;
};
struct SamplerCapabilities {
  bool anisotropy = false, mirror_clamp = false;
  float max_anisotropy = 1, max_lod_bias = 0;
};
struct ResolvedSampler {
  VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  bool srgb_texture = false; // Select an sRGB view; not a sampler flag.
};
class SamplerState {
  std::array<uint32_t, 14> values_{};

public:
  SamplerState();
  void set(uint32_t state, uint32_t value);
  ResolvedSampler resolve(const SamplerCapabilities &caps) const;
};
struct VertexElement {
  uint16_t stream, offset;
  uint8_t type, method, usage, usage_index;
};
static_assert(sizeof(VertexElement) == 8);
struct ShaderInput {
  uint8_t usage, usage_index;
  uint32_t location;
};
struct StreamLayout {
  uint32_t stream, stride;
  VkVertexInputRate rate = VK_VERTEX_INPUT_RATE_VERTEX;
};
struct VertexLayout {
  std::vector<VkVertexInputBindingDescription> bindings;
  std::vector<VkVertexInputAttributeDescription> attributes;
  std::optional<uint32_t> zero_binding;
};
// The shader DCL usage maps to a vN register/location; declaration order does
// not. Capability callback must report actual/cached VERTEX_BUFFER format
// support. The game compatibility path supplies absent semantics through the
// returned constant-zero binding; strict callers can retain validation errors.
VertexLayout vertex_layout(std::span<const VertexElement> declaration,
                           std::span<const ShaderInput> inputs,
                           std::span<const StreamLayout> streams,
                           const std::function<bool(VkFormat)> &supported,
                           bool zero_missing_inputs = false);
} // namespace mgr::vulkan::legacy
