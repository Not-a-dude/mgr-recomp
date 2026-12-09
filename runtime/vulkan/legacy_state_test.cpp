// Invented D3D9 state/vertex fixtures only; no game bytes, Vulkan loader or
// GPU.
#include "legacy_state.h"
#include <bit>
#include <cassert>
#include <iostream>

using namespace mgr::vulkan;
using namespace mgr::vulkan::legacy;
template <class F> void rejects(F function) {
  bool rejected = false;
  try {
    function();
  } catch (const std::exception &) {
    rejected = true;
  }
  assert(rejected);
}
int main() {
  auto argb = format(21);
  assert(argb.linear == VK_FORMAT_B8G8R8A8_UNORM);
  assert(argb.srgb == VK_FORMAT_B8G8R8A8_SRGB);
  assert(format(22).components.a == VK_COMPONENT_SWIZZLE_ONE);
  assert(format(26).linear == VK_FORMAT_A4R4G4B4_UNORM_PACK16);
  auto alpha8 = format(28);
  assert(alpha8.linear == VK_FORMAT_R8_UNORM);
  assert(alpha8.srgb == VK_FORMAT_UNDEFINED);
  assert(alpha8.components.r == VK_COMPONENT_SWIZZLE_ONE &&
         alpha8.components.g == VK_COMPONENT_SWIZZLE_ONE &&
         alpha8.components.b == VK_COMPONENT_SWIZZLE_ONE &&
         alpha8.components.a == VK_COMPONENT_SWIZZLE_R);
  assert(format(75).aspects ==
         (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT));
  assert(format(0x32545844).premultiplied);
  assert(format(0x35545844).linear == VK_FORMAT_BC3_UNORM_BLOCK);
  rejects([] { format(71); }); // D3D D32 UNORM is not Vulkan D32 float.
  rejects([] { format(0); });
  assert(index_type(101) == VK_INDEX_TYPE_UINT16);
  assert(index_type(102) == VK_INDEX_TYPE_UINT32);
  assert(primitive(4, 7).element_count == 21);
  assert(primitive(5, 7).element_count == 9);
  assert(primitive(6, 0).element_count == 0);
  assert(primitive(3, 4).element_count == 5);
  rejects([] { primitive(4, UINT32_MAX); });
  rejects([] { primitive(7, 2); });
  RenderState state;
  auto defaults = state.resolve(2, false);
  assert(defaults.pipeline.depth_test && defaults.pipeline.depth_write);
  assert(defaults.pipeline.depth_compare == VK_COMPARE_OP_LESS_OR_EQUAL);
  assert(defaults.pipeline.front_face == VK_FRONT_FACE_CLOCKWISE);
  assert(!defaults.alpha.enabled && !defaults.scissor && !defaults.srgb_write);
  assert(defaults.pipeline.fragment_specialization.empty());
  assert(defaults.pipeline.blend.size() == 2 &&
         defaults.pipeline.blend[1].colorWriteMask == 15);
  state.set(22, 2);
  assert(state.resolve(1, false).pipeline.front_face ==
         VK_FRONT_FACE_COUNTER_CLOCKWISE);
  assert(state.resolve(1, true).pipeline.front_face == VK_FRONT_FACE_CLOCKWISE);
  state.set(15, 1);
  state.set(25, 5);
  state.set(24, 128);
  state.set(174, 1);
  state.set(194, 1);
  auto alpha = state.resolve(1, false);
  assert(alpha.alpha.enabled && alpha.alpha.compare == VK_COMPARE_OP_GREATER &&
         alpha.alpha.reference == 128);
  assert(alpha.depth_behavior.fragment_discard && alpha.scissor &&
         alpha.srgb_write);
  assert(alpha.pipeline.fragment_specialization[0].id == 0 &&
         alpha.pipeline.fragment_specialization[0].value == 1);
  assert(alpha.pipeline.fragment_specialization[1].value == 5 &&
         alpha.pipeline.fragment_specialization[2].value == 128);
  state.set(27, 1);
  state.set(19, 12);
  state.set(190, 3);
  state.set(193, 0x80402010);
  auto blend = state.resolve(2, false);
  assert(blend.pipeline.blend[0].srcColorBlendFactor ==
         VK_BLEND_FACTOR_SRC_ALPHA);
  assert(blend.pipeline.blend[0].dstColorBlendFactor ==
         VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA);
  assert(blend.pipeline.blend[1].colorWriteMask == 3);
  assert(blend.blend_constants[0] == 64.0f / 255);
  state.set(52, 1);
  state.set(185, 1);
  state.set(55, 3);
  state.set(188, 8);
  auto stencil_state = state.resolve(1, false);
  assert(stencil_state.pipeline.stencil_front.passOp ==
         VK_STENCIL_OP_DECREMENT_AND_WRAP);
  assert(stencil_state.pipeline.stencil_back.passOp == VK_STENCIL_OP_REPLACE);
  assert(stencil_state.depth_behavior.stencil_write);
  rejects([&] { state.set(999, 0); });
  state.set(7, 2);
  rejects([&] { state.resolve(1, false); });
  state.set(7, 1);
  state.set(28, 1);
  rejects([&] { state.resolve(1, false); });
  state.set(28, 0);
  state.set(195, std::bit_cast<uint32_t>(0.5f));
  rejects([&] { state.resolve(1, false); });
  SamplerState sampler;
  SamplerCapabilities caps{true, false, 16, 16};
  auto s = sampler.resolve(caps);
  assert(s.info.magFilter == VK_FILTER_NEAREST && s.info.maxLod == 0);
  sampler.set(6, 3);
  sampler.set(10, 8);
  sampler.set(7, 2);
  sampler.set(11, 1);
  s = sampler.resolve(caps);
  assert(s.info.anisotropyEnable && s.info.maxAnisotropy == 8 &&
         s.srgb_texture);
  sampler.set(10, 1);
  s = sampler.resolve(caps);
  assert(!s.info.anisotropyEnable && s.info.maxAnisotropy == 1 &&
         s.info.minFilter == VK_FILTER_LINEAR);
  sampler.set(10, 8);
  sampler.set(1, 5);
  rejects([&] { sampler.resolve(caps); });
  caps.mirror_clamp = true;
  assert(sampler.resolve(caps).info.addressModeU ==
         VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE);
  sampler.set(1, 4);
  sampler.set(4, 0xff102030);
  rejects([&] { sampler.resolve(caps); });
  sampler.set(4, 0xff000000);
  assert(sampler.resolve(caps).info.borderColor ==
         VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK);
  sampler.set(8, std::bit_cast<uint32_t>(20.f));
  rejects([&] { sampler.resolve(caps); });
  const std::array<VertexElement, 4> declaration = {{{0, 0, 2, 0, 0, 0},
                                                     {0, 12, 4, 0, 10, 0},
                                                     {1, 0, 1, 0, 5, 3},
                                                     {0xff, 0, 17, 0, 0, 0}}};
  const std::array<ShaderInput, 3> inputs = {
      {{5, 3, 7}, {10, 0, 1}, {0, 0, 0}}};
  const std::array<StreamLayout, 2> streams = {
      {{0, 16, VK_VERTEX_INPUT_RATE_VERTEX},
       {1, 8, VK_VERTEX_INPUT_RATE_INSTANCE}}};
  auto all = [](VkFormat) { return true; };
  auto layout = vertex_layout(declaration, inputs, streams, all);
  assert(layout.attributes[0].location == 7 &&
         layout.attributes[0].binding == 1);
  assert(layout.attributes[1].format == VK_FORMAT_B8G8R8A8_UNORM &&
         layout.attributes[1].offset == 12);
  assert(layout.bindings[0].inputRate == VK_VERTEX_INPUT_RATE_INSTANCE);
  auto missing_inputs = inputs;
  missing_inputs[0] = {5, 2, 7};
  rejects([&] { vertex_layout(declaration, missing_inputs, streams, all); });
  auto missing = vertex_layout(declaration, missing_inputs, streams, all, true);
  assert(missing.zero_binding && *missing.zero_binding == 1);
  assert(missing.attributes[0].binding == *missing.zero_binding &&
         missing.attributes[0].format == VK_FORMAT_R32G32B32A32_SFLOAT &&
         missing.attributes[0].offset == 0);
  assert(missing.bindings.back().binding == *missing.zero_binding &&
         missing.bindings.back().stride == 0);
  assert(missing.attributes[1].binding == 0 &&
         missing.attributes[2].binding == 0);
  rejects([&] {
    vertex_layout(declaration, missing_inputs, streams,
                  [](VkFormat f) { return f != VK_FORMAT_R32G32B32A32_SFLOAT; },
                  true);
  });
  rejects([&] {
    vertex_layout(declaration, inputs, streams,
                  [](VkFormat f) { return f != VK_FORMAT_B8G8R8A8_UNORM; });
  });
  rejects([&] {
    vertex_layout(std::span(declaration).first(3), inputs, streams, all);
  });
  auto bad = declaration;
  bad[0].type = 13;
  rejects([&] { vertex_layout(bad, inputs, streams, all); });
  bad = declaration;
  bad[1].offset = 14;
  rejects([&] { vertex_layout(bad, inputs, streams, all); });
  std::cout << "legacy Vulkan state, formats, primitive counts and semantic "
               "vertex layout: PASS\n";
}
