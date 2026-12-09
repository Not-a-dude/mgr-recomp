#pragma once
#include "backend.h"
#include "game_abi.h"
#include "legacy_state.h"
#include <functional>
#include <memory>
#include <string>

namespace mgr::vulkan {
struct GameShader {
  std::string debug_label;
  std::vector<uint32_t> spirv;
  // Optional experiments default to absent until a loader supplies them.
  std::vector<uint32_t> softpt_gather_spirv;
  bool model_half_candidate = false;
  // Optional paired full-resolution shadow receiver ABI1; ordinary path
  // remains independently available for guarded runtime OFF comparisons.
  std::vector<uint32_t> fused_shadow_spirv;
  // Exact real fragment sample counts for single-sample, non-discarding draws.
  // Original color/depth arithmetic stays FP32; optional ABI2 striped SSBO counter.
  std::vector<uint32_t> query_counter_spirv;
  // Fragment TEXCOORD semantics come from rasterized point coordinates when
  // D3DRS_POINTSPRITEENABLE is active for a real point-list draw.
  std::vector<uint32_t> point_sprite_spirv;
  std::vector<uint32_t> uniform_texture_spirv;
  uint32_t uniform_texture_sampler_mask = 0;
  struct FloatDefinition {
    uint32_t index;
    std::array<uint32_t, 4> bits;
  };
  std::vector<uint32_t> ubo_override_spirv;
  std::vector<FloatDefinition> float_defs;
  std::vector<legacy::ShaderInput> inputs;
  uint32_t sampler_mask = 0;
  // Native dimensionality of each declared sampler:0unknown,1=2D,2=cube.
  std::array<uint8_t, 16> sampler_dimensions{};
  bool discard = false, writes_depth = false, alpha_variant = false;
  // The compiler initializes oC0 and exports its complete vec4 on every
  // non-discarded path. Absent proof defaults to preserving attachment LOAD.
  bool color0_output = false;
};
struct GameCallbacks {
  // These return guest-addressable allocations, not native pointers/handles.
  std::function<uint32_t(size_t)> allocate_low;
  std::function<void(uint32_t)> free_low;
  std::function<uint32_t(uint32_t kind, uint32_t id)> make_object;
  std::function<GameShader(std::span<const std::byte>, bool alpha_variant)>
      shader;
  std::function<void(uint32_t width, uint32_t height)> resize;
  // Source is in TRANSFER_SRC_OPTIMAL. Presenter must preserve it in that
  // layout.
  std::function<void(const Image &)> present;
  std::function<void(const Image &, bool instrumented)> present_mode;
};
class NativeGameRenderer {
  struct Impl;
  std::unique_ptr<Impl> impl_;

public:
  NativeGameRenderer(Device &, GameCallbacks);
  ~NativeGameRenderer();
  NativeGameRenderer(const NativeGameRenderer &) = delete;
  NativeGameRenderer &operator=(const NativeGameRenderer &) = delete;
  // Direct3D/device/resource operations only. Returns E_NOTIMPL for unknowns.
  int32_t dispatch(MgrGraphicsCall &);
  void release(uint32_t kind, uint32_t id);
  uint32_t width() const;
  uint32_t height() const;
};
} // namespace mgr::vulkan
