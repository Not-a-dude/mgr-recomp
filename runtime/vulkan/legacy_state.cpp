#include "legacy_state.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <set>

namespace mgr::vulkan::legacy {
namespace {
[[noreturn]] void unsupported(const char *kind, uint32_t value) {
  throw std::invalid_argument(std::string("Unsupported legacy ") + kind + " " +
                              std::to_string(value));
}
constexpr uint32_t fourcc(char a, char b, char c, char d) {
  return uint32_t(uint8_t(a)) | (uint32_t(uint8_t(b)) << 8) |
         (uint32_t(uint8_t(c)) << 16) | (uint32_t(uint8_t(d)) << 24);
}
bool boolean(uint32_t value) { return value != 0; }
VkStencilOp stencil(uint32_t value) {
  switch (value) {
  case 1:
    return VK_STENCIL_OP_KEEP;
  case 2:
    return VK_STENCIL_OP_ZERO;
  case 3:
    return VK_STENCIL_OP_REPLACE;
  case 4:
    return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
  case 5:
    return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
  case 6:
    return VK_STENCIL_OP_INVERT;
  case 7:
    return VK_STENCIL_OP_INCREMENT_AND_WRAP;
  case 8:
    return VK_STENCIL_OP_DECREMENT_AND_WRAP;
  default:
    unsupported("stencil op", value);
  }
}
VkBlendFactor blend_factor(uint32_t value) {
  switch (value) {
  case 1:
    return VK_BLEND_FACTOR_ZERO;
  case 2:
    return VK_BLEND_FACTOR_ONE;
  case 3:
    return VK_BLEND_FACTOR_SRC_COLOR;
  case 4:
    return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
  case 5:
    return VK_BLEND_FACTOR_SRC_ALPHA;
  case 6:
    return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
  case 7:
    return VK_BLEND_FACTOR_DST_ALPHA;
  case 8:
    return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
  case 9:
    return VK_BLEND_FACTOR_DST_COLOR;
  case 10:
    return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
  case 11:
    return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
  case 14:
    return VK_BLEND_FACTOR_CONSTANT_COLOR;
  case 15:
    return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
  default:
    unsupported("blend factor (dual-source needs shader support)", value);
  }
}
VkBlendOp blend_op(uint32_t value) {
  switch (value) {
  case 1:
    return VK_BLEND_OP_ADD;
  case 2:
    return VK_BLEND_OP_SUBTRACT;
  case 3:
    return VK_BLEND_OP_REVERSE_SUBTRACT;
  case 4:
    return VK_BLEND_OP_MIN;
  case 5:
    return VK_BLEND_OP_MAX;
  default:
    unsupported("blend op", value);
  }
}
float as_float(uint32_t value) {
  float f = std::bit_cast<float>(value);
  if (!std::isfinite(f))
    throw std::invalid_argument("Nonfinite legacy float state");
  return f;
}
VkSamplerAddressMode address(uint32_t value, bool mirror_clamp) {
  switch (value) {
  case 1:
    return VK_SAMPLER_ADDRESS_MODE_REPEAT;
  case 2:
    return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
  case 3:
    return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  case 4:
    return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
  case 5:
    if (mirror_clamp)
      return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    [[fallthrough]];
  default:
    unsupported("sampler address", value);
  }
}
std::pair<VkFormat, uint32_t> attribute(uint32_t type) {
  switch (type) {
  case 0:
    return {VK_FORMAT_R32_SFLOAT, 4};
  case 1:
    return {VK_FORMAT_R32G32_SFLOAT, 8};
  case 2:
    return {VK_FORMAT_R32G32B32_SFLOAT, 12};
  case 3:
    return {VK_FORMAT_R32G32B32A32_SFLOAT, 16};
  case 4:
    return {VK_FORMAT_B8G8R8A8_UNORM,
            4}; // D3DCOLOR DWORD ARGB -> little-endian BGRA.
  case 5:
    return {VK_FORMAT_R8G8B8A8_USCALED, 4};
  case 6:
    return {VK_FORMAT_R16G16_SSCALED, 4};
  case 7:
    return {VK_FORMAT_R16G16B16A16_SSCALED, 8};
  case 8:
    return {VK_FORMAT_R8G8B8A8_UNORM, 4};
  case 9:
    return {VK_FORMAT_R16G16_SNORM, 4};
  case 10:
    return {VK_FORMAT_R16G16B16A16_SNORM, 8};
  case 11:
    return {VK_FORMAT_R16G16_UNORM, 4};
  case 12:
    return {VK_FORMAT_R16G16B16A16_UNORM, 8};
  case 15:
    return {VK_FORMAT_R16G16_SFLOAT, 4};
  case 16:
    return {VK_FORMAT_R16G16B16A16_SFLOAT, 8};
  // Packed UDEC3/DEC3N have implicit w=1. A Vulkan A2* format exposes actual
  // spare bits instead. Require an explicit repack/shader variant, don't guess.
  default:
    unsupported("vertex declaration type", type);
  }
}
} // namespace
Format format(uint32_t value) {
  Format f;
  switch (value) {
  case 20:
    f.linear = VK_FORMAT_B8G8R8_UNORM;
    f.srgb = VK_FORMAT_B8G8R8_SRGB;
    break;
  case 21:
  case 22:
    f.linear = VK_FORMAT_B8G8R8A8_UNORM;
    f.srgb = VK_FORMAT_B8G8R8A8_SRGB;
    break;
  case 23:
    f.linear = VK_FORMAT_R5G6B5_UNORM_PACK16;
    break;
  case 24:
  case 25:
    f.linear = VK_FORMAT_A1R5G5B5_UNORM_PACK16;
    break;
  case 26:
  case 30:
    f.linear = VK_FORMAT_A4R4G4B4_UNORM_PACK16;
    break;
  case 28: // D3DFMT_A8 samples RGB as one and the stored byte as alpha.
    f.linear = VK_FORMAT_R8_UNORM;
    f.components = {VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_ONE,
                    VK_COMPONENT_SWIZZLE_ONE, VK_COMPONENT_SWIZZLE_R};
    break;
  case 31:
    f.linear = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    break;
  case 32:
  case 33:
    f.linear = VK_FORMAT_R8G8B8A8_UNORM;
    f.srgb = VK_FORMAT_R8G8B8A8_SRGB;
    break;
  case 34:
    f.linear = VK_FORMAT_R16G16_UNORM;
    break;
  case 35:
    f.linear = VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    break;
  case 36:
    f.linear = VK_FORMAT_R16G16B16A16_UNORM;
    break;
  case 60:
    f.linear = VK_FORMAT_R8G8_SNORM;
    break;
  case 63:
    f.linear = VK_FORMAT_R8G8B8A8_SNORM;
    break;
  case 64:
    f.linear = VK_FORMAT_R16G16_SNORM;
    break;
  case 110:
    f.linear = VK_FORMAT_R16G16B16A16_SNORM;
    break;
  case 111:
    f.linear = VK_FORMAT_R16_SFLOAT;
    break;
  case 112:
    f.linear = VK_FORMAT_R16G16_SFLOAT;
    break;
  case 113:
    f.linear = VK_FORMAT_R16G16B16A16_SFLOAT;
    break;
  case 114:
    f.linear = VK_FORMAT_R32_SFLOAT;
    break;
  case 115:
    f.linear = VK_FORMAT_R32G32_SFLOAT;
    break;
  case 116:
    f.linear = VK_FORMAT_R32G32B32A32_SFLOAT;
    break;
  case 70:
  case 80:
    f.linear = VK_FORMAT_D16_UNORM;
    f.aspects = VK_IMAGE_ASPECT_DEPTH_BIT;
    break;
  case 75:
    f.linear = VK_FORMAT_D24_UNORM_S8_UINT;
    f.aspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    break;
  case 77:
    f.linear = VK_FORMAT_X8_D24_UNORM_PACK32;
    f.aspects = VK_IMAGE_ASPECT_DEPTH_BIT;
    break;
  case 82:
    f.linear = VK_FORMAT_D32_SFLOAT;
    f.aspects = VK_IMAGE_ASPECT_DEPTH_BIT;
    break;
  case 85:
    f.linear = VK_FORMAT_S8_UINT;
    f.aspects = VK_IMAGE_ASPECT_STENCIL_BIT;
    break;
  case fourcc('D', 'X', 'T', '1'):
    f.linear = VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    f.srgb = VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    break;
  case fourcc('D', 'X', 'T', '2'):
    f.premultiplied = true;
    [[fallthrough]];
  case fourcc('D', 'X', 'T', '3'):
    f.linear = VK_FORMAT_BC2_UNORM_BLOCK;
    f.srgb = VK_FORMAT_BC2_SRGB_BLOCK;
    break;
  case fourcc('D', 'X', 'T', '4'):
    f.premultiplied = true;
    [[fallthrough]];
  case fourcc('D', 'X', 'T', '5'):
    f.linear = VK_FORMAT_BC3_UNORM_BLOCK;
    f.srgb = VK_FORMAT_BC3_SRGB_BLOCK;
    break;
  default:
    unsupported("image format", value);
  }
  if (value == 22 || value == 24 || value == 30 || value == 33)
    f.components.a = VK_COMPONENT_SWIZZLE_ONE;
  return f;
}
VkIndexType index_type(uint32_t value) {
  switch (value) {
  case 101:
    return VK_INDEX_TYPE_UINT16;
  case 102:
    return VK_INDEX_TYPE_UINT32;
  default:
    unsupported("index format", value);
  }
}
Primitive primitive(uint32_t type, uint32_t count) {
  VkPrimitiveTopology topology;
  uint64_t elements = count;
  switch (type) {
  case 1:
    topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    break;
  case 2:
    topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    elements *= 2;
    break;
  case 3:
    topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    if (count)
      ++elements;
    break;
  case 4:
    topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    elements *= 3;
    break;
  case 5:
    topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    if (count)
      elements += 2;
    break;
  case 6:
    topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
    if (count)
      elements += 2;
    break;
  default:
    unsupported("primitive topology", type);
  }
  if (elements > UINT32_MAX)
    throw std::overflow_error("Legacy primitive element count overflow");
  return {topology, uint32_t(elements)};
}
VkCompareOp compare(uint32_t value) {
  if (value < 1 || value > 8)
    unsupported("compare", value);
  return static_cast<VkCompareOp>(value - 1);
}
namespace {
constexpr std::array<std::pair<uint32_t, uint32_t>, 39> kRenderStateDefaults{{
    {7, 1},           {8, 3},           {14, 1},          {15, 0},
    {19, 2},          {20, 1},          {22, 3},          {23, 4},
    {24, 0},          {25, 8},          {27, 0},          {28, 0},
    {52, 0},          {53, 1},          {54, 1},          {55, 1},
    {56, 8},          {57, 0},          {58, UINT32_MAX}, {59, UINT32_MAX},
    {168, 15},        {171, 1},         {174, 0},         {175, 0},
    {185, 0},         {186, 1},         {187, 1},         {188, 1},
    {189, 8},         {190, 15},        {191, 15},        {192, 15},
    {193, UINT32_MAX},{194, 0},         {195, 0},         {206, 0},
    {207, 2},         {208, 1},         {209, 1},
}};

constexpr std::array<bool, 210> build_supported_mask() {
  std::array<bool, 210> mask{};
  for (auto [k, v] : kRenderStateDefaults) {
    (void)v;
    mask[k] = true;
  }
  return mask;
}

constexpr std::array<uint32_t, 210> build_default_values() {
  std::array<uint32_t, 210> vals{};
  for (auto [k, v] : kRenderStateDefaults)
    vals[k] = v;
  return vals;
}

constexpr auto kSupportedRenderState = build_supported_mask();
constexpr auto kDefaultRenderStateValues = build_default_values();

constexpr bool is_supported_render_state(uint32_t state) {
  return state < kSupportedRenderState.size() && kSupportedRenderState[state];
}
} // namespace

RenderState::RenderState() : values_(kDefaultRenderStateValues) {}
bool RenderState::try_set(uint32_t state, uint32_t value) {
  if (!is_supported_render_state(state))
    return false;
  values_[state] = value;
  return true;
}
void RenderState::set(uint32_t state, uint32_t value) {
  if (!try_set(state, value))
    unsupported("render state", state);
}
uint32_t RenderState::get(uint32_t state) const {
  if (!is_supported_render_state(state))
    unsupported("render state", state);
  return values_[state];
}
ResolvedState RenderState::resolve(uint32_t colors, bool flip) const {
  if (colors > 4)
    throw std::invalid_argument("Legacy D3D9 MRT count exceeds four");
  ResolvedState out;
  auto &p = out.pipeline;
  if (get(7) > 1)
    unsupported("depth enable / W-buffer", get(7));
  p.depth_test = boolean(get(7));
  p.depth_write = boolean(get(14));
  p.depth_compare = compare(get(23));
  switch (get(8)) {
  case 1:
    p.polygon_mode = VK_POLYGON_MODE_POINT;
    break;
  case 2:
    p.polygon_mode = VK_POLYGON_MODE_LINE;
    break;
  case 3:
    p.polygon_mode = VK_POLYGON_MODE_FILL;
    break;
  default:
    unsupported("fill mode", get(8));
  }
  auto cull = get(22);
  if (cull < 1 || cull > 3)
    unsupported("cull mode", cull);
  p.cull = cull == 1 ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT;
  bool front_ccw = cull != 3;
  if (flip)
    front_ccw = !front_ccw;
  p.front_face =
      front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
  if (get(28))
    throw std::invalid_argument(
        "Fixed-function fog requires an explicit shader variant");
  if (as_float(get(175)) != 0 || as_float(get(195)) != 0)
    throw std::invalid_argument(
        "Depth bias needs depth-format-aware native pipeline support");
  out.alpha = {boolean(get(15)), compare(get(25)), uint8_t(get(24) & 255)};
  if (out.alpha.enabled)
    p.fragment_specialization = {
        {0, 1u}, {1, get(25)}, {2, uint32_t(out.alpha.reference)}};
  out.scissor = boolean(get(174));
  out.srgb_write = boolean(get(194));
  out.stencil_reference = get(57) & 255;
  p.stencil_test = boolean(get(52));
  auto face = [&](uint32_t fail, uint32_t zfail, uint32_t pass, uint32_t func) {
    return VkStencilOpState{stencil(get(fail)),   stencil(get(pass)),
                            stencil(get(zfail)),  compare(get(func)),
                            get(58) & 255,        get(59) & 255,
                            out.stencil_reference};
  };
  auto cw = face(53, 54, 55, 56),
       ccw = boolean(get(185)) ? face(186, 187, 188, 189) : cw;
  // VkStencilOpState front/back refer to the chosen frontFace orientation.
  if ((p.front_face == VK_FRONT_FACE_COUNTER_CLOCKWISE) != flip) {
    p.stencil_front = ccw;
    p.stencil_back = cw;
  } else {
    p.stencil_front = cw;
    p.stencil_back = ccw;
  }
  VkPipelineColorBlendAttachmentState blend{};
  blend.blendEnable = boolean(get(27));
  auto src = get(19), dst = get(20);
  if (src == 12) {
    src = 5;
    dst = 6;
  } else if (src == 13) {
    src = 6;
    dst = 5;
  }
  blend.srcColorBlendFactor = blend_factor(src);
  blend.dstColorBlendFactor = blend_factor(dst);
  blend.colorBlendOp = blend_op(get(171));
  if (boolean(get(206))) {
    blend.srcAlphaBlendFactor = blend_factor(get(207));
    blend.dstAlphaBlendFactor = blend_factor(get(208));
    blend.alphaBlendOp = blend_op(get(209));
  } else {
    blend.srcAlphaBlendFactor = blend.srcColorBlendFactor;
    blend.dstAlphaBlendFactor = blend.dstColorBlendFactor;
    blend.alphaBlendOp = blend.colorBlendOp;
  }
  for (uint32_t i = 0; i < colors; ++i) {
    auto b = blend;
    auto mask = get(i ? 189 + i : 168);
    if (mask & ~15u)
      unsupported("color mask", mask);
    b.colorWriteMask = mask;
    p.blend.push_back(b);
  }
  uint32_t argb = get(193);
  out.blend_constants = {float(argb >> 16 & 255) / 255,
                         float(argb >> 8 & 255) / 255, float(argb & 255) / 255,
                         float(argb >> 24) / 255};
  out.depth_behavior.test = p.depth_test;
  out.depth_behavior.write = p.depth_write;
  out.depth_behavior.compare = p.depth_compare;
  out.depth_behavior.fragment_discard = out.alpha.enabled;
  out.depth_behavior.stencil_write =
      p.stencil_test &&
      ((p.stencil_front.writeMask &&
        (p.stencil_front.failOp != VK_STENCIL_OP_KEEP ||
         p.stencil_front.passOp != VK_STENCIL_OP_KEEP ||
         p.stencil_front.depthFailOp != VK_STENCIL_OP_KEEP)) ||
       (p.stencil_back.writeMask &&
        (p.stencil_back.failOp != VK_STENCIL_OP_KEEP ||
         p.stencil_back.passOp != VK_STENCIL_OP_KEEP ||
         p.stencil_back.depthFailOp != VK_STENCIL_OP_KEEP)));
  return out;
}
SamplerState::SamplerState() {
  values_[1] = values_[2] = values_[3] = 1;
  values_[5] = values_[6] = 1;
  values_[10] = 1;
}
void SamplerState::set(uint32_t state, uint32_t value) {
  if (!state || state > 11)
    unsupported("sampler state", state);
  values_[state] = value;
}
ResolvedSampler SamplerState::resolve(const SamplerCapabilities &caps) const {
  ResolvedSampler out;
  auto &s = out.info;
  s.addressModeU = address(values_[1], caps.mirror_clamp);
  s.addressModeV = address(values_[2], caps.mirror_clamp);
  s.addressModeW = address(values_[3], caps.mirror_clamp);
  auto filter = [](uint32_t value) {
    if (value < 1 || value > 3)
      unsupported("texture filter", value);
    return value == 1 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
  };
  if (values_[5] > 2)
    unsupported("magnification filter", values_[5]);
  s.magFilter = filter(values_[5]);
  s.minFilter = filter(values_[6]);
  if (values_[7] > 2)
    unsupported("mipmap filter", values_[7]);
  s.mipmapMode = values_[7] == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                 : VK_SAMPLER_MIPMAP_MODE_NEAREST;
  s.mipLodBias = as_float(values_[8]);
  if (std::abs(s.mipLodBias) > caps.max_lod_bias)
    throw std::invalid_argument("LOD bias exceeds enabled device limit");
  s.minLod = float(values_[9]);
  s.maxLod = values_[7] ? std::max(s.minLod, VK_LOD_CLAMP_NONE) : s.minLod;
  s.anisotropyEnable = values_[6] == 3;
  s.maxAnisotropy = 1;
  if (s.anisotropyEnable) {
    if (!caps.anisotropy || !values_[10] ||
        float(values_[10]) > caps.max_anisotropy)
      throw std::invalid_argument(
          "Anisotropy exceeds enabled device capabilities");
    s.maxAnisotropy = float(values_[10]);
    // At a ratio of one anisotropic filtering is ordinary linear filtering.
    // Avoid the driver's anisotropic path for this common legacy state.
    s.anisotropyEnable = values_[10] > 1;
  }
  bool border = s.addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                s.addressModeV == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
                s.addressModeW == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
  switch (values_[4]) {
  case 0:
    s.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    break;
  case 0xff000000:
    s.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    break;
  case 0xffffffff:
    s.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    break;
  default:
    if (border)
      throw std::invalid_argument(
          "Arbitrary border color needs enabled custom-border-color support");
    s.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
  }
  out.srgb_texture = boolean(values_[11]);
  return out;
}
VertexLayout vertex_layout(std::span<const VertexElement> declaration,
                           std::span<const ShaderInput> inputs,
                           std::span<const StreamLayout> streams,
                           const std::function<bool(VkFormat)> &supported,
                           bool zero_missing_inputs) {
  if (!supported)
    throw std::invalid_argument("Vertex format capability callback required");
  if (declaration.empty() || declaration.size() > 65)
    throw std::invalid_argument("Invalid legacy vertex declaration length");
  std::set<uint32_t> stream_ids;
  for (const auto &stream : streams)
    if (stream.stream >= 16 || !stream_ids.insert(stream.stream).second)
      throw std::invalid_argument("Invalid/duplicate vertex stream layout");
  size_t end = 0;
  for (; end < declaration.size(); ++end)
    if (declaration[end].stream == 0xff && declaration[end].type == 17)
      break;
  if (end == declaration.size())
    throw std::invalid_argument("Missing vertex declaration terminator");
  std::set<std::pair<uint8_t, uint8_t>> semantics;
  for (size_t i = 0; i < end; ++i) {
    const auto &e = declaration[i];
    if (e.stream >= 16 || e.method != 0 ||
        !semantics.insert({e.usage, e.usage_index}).second)
      throw std::invalid_argument(
          "Invalid/duplicate vertex semantic or non-default method");
  }
  VertexLayout result;
  std::set<uint32_t> locations, used_streams;
  for (const auto &input : inputs) {
    if (input.location >= 16 || !locations.insert(input.location).second)
      throw std::invalid_argument("Invalid/duplicate shader input location");
    auto e = std::find_if(
        declaration.begin(), declaration.begin() + end, [&](const auto &e) {
          return e.usage == input.usage && e.usage_index == input.usage_index;
        });
    if (e == declaration.begin() + end) {
      if (zero_missing_inputs) {
        constexpr auto format = VK_FORMAT_R32G32B32A32_SFLOAT;
        if (!supported(format))
          throw std::invalid_argument("Zero vertex input format unsupported");
        result.attributes.push_back({input.location, UINT32_MAX, format, 0});
        continue;
      }
      throw std::invalid_argument(
          "Shader input semantic absent from vertex declaration: usage=" +
          std::to_string(input.usage) + " index=" +
          std::to_string(input.usage_index) + " location=" +
          std::to_string(input.location));
    }
    auto s = std::find_if(streams.begin(), streams.end(),
                          [&](const auto &s) { return s.stream == e->stream; });
    if (s == streams.end())
      throw std::invalid_argument("Vertex stream stride absent");
    auto [format, bytes] = attribute(e->type);
    if (!supported(format))
      throw std::invalid_argument("Vertex format lacks VERTEX_BUFFER support");
    if (!s->stride || e->offset > s->stride || bytes > s->stride - e->offset)
      throw std::invalid_argument("Vertex attribute exceeds stream stride");
    if (s->rate != VK_VERTEX_INPUT_RATE_VERTEX &&
        s->rate != VK_VERTEX_INPUT_RATE_INSTANCE)
      throw std::invalid_argument("Invalid vertex input rate");
    result.attributes.push_back({input.location, e->stream, format, e->offset});
    if (used_streams.insert(e->stream).second)
      result.bindings.push_back({e->stream, s->stride, s->rate});
  }
  for (auto &attribute : result.attributes) {
    if (attribute.binding != UINT32_MAX)
      continue;
    if (!result.zero_binding) {
      uint32_t binding = 0;
      while (binding < 16 && used_streams.contains(binding))
        ++binding;
      if (binding == 16)
        throw std::invalid_argument("No binding for missing vertex inputs");
      result.zero_binding = binding;
      result.bindings.push_back({binding, 0, VK_VERTEX_INPUT_RATE_VERTEX});
    }
    attribute.binding = *result.zero_binding;
  }
  return result;
}
} // namespace mgr::vulkan::legacy
