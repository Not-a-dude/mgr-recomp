#pragma once
#include "shadow_projection.h"
#include <bit>
#include <cstdint>
#include <span>

namespace mgr::vulkan {

// One depth fetch, two distinct map generations, near-first coverage. The
// original logical map remains FAR; a private R32 image receives NEAR casters.
inline constexpr uint32_t fused_shadow_abi = 1;
inline constexpr uint32_t fused_shadow_abi_spec = 307;
inline constexpr uint32_t fused_shadow_near_sampler = 11;
inline constexpr uint32_t fused_shadow_far_sampler = 12;
inline constexpr uint32_t fused_shadow_far_register_base = 214;
inline constexpr uint32_t fused_shadow_far_projection_base = 228;
inline constexpr uint32_t fused_shadow_clear_register = 234;
inline constexpr std::array<unsigned, 14> fused_shadow_far_registers{
    10,11,12,13,14,15,28,29,31,34,184,185,189,193};

template<class Constants> struct FusedShadowConstants {
  Constants vertex;
  Constants fragment;
};

// The original receiver VS reads only these application float constants plus
// its own DEF c0. Equality of geometry/buffers/viewport/correction is a separate
// packet guard. Compare bits: NaN and signed zero may not be silently equated.
template<class Constants>
bool same_fused_shadow_vertex_constants(const Constants &near_vc,
                                        const Constants &far_vc) {
  for(unsigned index:{4u,5u,24u,25u,26u,27u})
    for(unsigned lane=0;lane<4;++lane)
      if(std::bit_cast<uint32_t>(near_vc.c[index][lane])!=
         std::bit_cast<uint32_t>(far_vc.c[index][lane])) return false;
  return true;
}

template<class Constants>
std::optional<FusedShadowConstants<Constants>> prepare_fused_shadow_constants(
    const Constants &near_vc,const Constants &far_vc,
    const Constants &near_pc,const Constants &far_pc,
    const std::array<float,4> &clear_rgba) {
  if(!same_fused_shadow_vertex_constants(near_vc,far_vc))return std::nullopt;
  for(float value:clear_rgba)
    if(!std::isfinite(value)||value<0.0f||value>1.0f)return std::nullopt;
  const auto near_rows=compose_shadow_projection(near_pc);
  const auto far_rows=compose_shadow_projection(far_pc);
  if(!near_rows||!far_rows)return std::nullopt;
  FusedShadowConstants<Constants> result{near_vc,near_pc};
  for(unsigned row=0;row<6;++row) {
    result.vertex.c[shadow_projection_register_base+row]=(*near_rows)[row];
    result.fragment.c[shadow_projection_register_base+row]=(*near_rows)[row];
    result.vertex.c[fused_shadow_far_projection_base+row]=(*far_rows)[row];
    result.fragment.c[fused_shadow_far_projection_base+row]=(*far_rows)[row];
  }
  for(unsigned row=0;row<fused_shadow_far_registers.size();++row)
    result.fragment.c[fused_shadow_far_register_base+row]=
        far_pc.c[fused_shadow_far_registers[row]];
  result.fragment.c[fused_shadow_clear_register]=clear_rgba;
  return result;
}

enum class FusedShadowOpKind { Draw, Clear, Copy, Query, Readback, Other };
struct FusedShadowOpView {
  FusedShadowOpKind kind = FusedShadowOpKind::Other;
  std::span<const uint32_t> colors;
  std::span<const uint32_t> reads;
  uint32_t depth_stencil = 0;
  bool active_query = false;
  bool full_color_clear = false;
  bool full_stencil_clear = false;
  uint32_t stencil_clear = 0;
};
struct FusedShadowChain {
  size_t near_map_clear=0,mask_clear=0,near_receiver=0,
         far_map_clear=0,far_receiver=0;
  uint32_t logical_map=0,caster_depth=0,mask=0,mask_depth=0;
  // Caller proves pixel/sampler/pipeline state and the SAME exact fullscreen
  // geometry, viewport and correction for both receivers. Original MIN B/A,
  // first RGBA replacement, stencil !=1/inc-wrap(ref1), full clear(stencil0).
  bool receiver_contract=false;
  bool image_contract=false;
  // A same-batch use scan alone cannot prove death across a future flush.
  // Omit DS only if the caller has established this resource's closed role or
  // can materialize the legacy stencil before any later unexpected observer.
  // The application allocation itself must not be destroyed by this helper.
  bool mask_depth_observer_contract=false;
};

inline bool contains_fused_shadow_id(std::span<const uint32_t> ids,uint32_t id) {
  for(auto value:ids)if(value==id)return true;
  return false;
}
inline bool sole_fused_shadow_color(const FusedShadowOpView &op,uint32_t id) {
  return op.colors.size()==1&&op.colors[0]==id;
}

// Conservative schedule proof for removing only mask-clear/receiver draws and
// redirecting NEAR producer targets. Original FAR writes/order stay unchanged.
// The caller must additionally check receiver states and immutable draw bytes.
inline bool eligible_fused_shadow_chain(std::span<const FusedShadowOpView> ops,
                                        const FusedShadowChain &c) {
  if(!c.receiver_contract||!c.image_contract||!c.mask_depth_observer_contract||
      !(c.near_map_clear<c.mask_clear&&c.mask_clear<c.near_receiver&&
        c.near_receiver<c.far_map_clear&&c.far_map_clear<c.far_receiver&&
        c.far_receiver<ops.size())||!c.logical_map||!c.mask||!c.mask_depth||
      !c.caster_depth||c.logical_map==c.mask||c.mask_depth==c.caster_depth)
    return false;
  const auto &near_clear=ops[c.near_map_clear];
  const auto &far_clear=ops[c.far_map_clear];
  const auto &mask_clear=ops[c.mask_clear];
  if(near_clear.kind!=FusedShadowOpKind::Clear||
      far_clear.kind!=FusedShadowOpKind::Clear||
      !near_clear.full_color_clear||!far_clear.full_color_clear||
      !sole_fused_shadow_color(near_clear,c.logical_map)||
      !sole_fused_shadow_color(far_clear,c.logical_map)||
      near_clear.depth_stencil!=c.caster_depth||
      far_clear.depth_stencil!=c.caster_depth||
      mask_clear.kind!=FusedShadowOpKind::Clear||
      !mask_clear.full_color_clear||!mask_clear.full_stencil_clear||
      mask_clear.stencil_clear!=0||
      !sole_fused_shadow_color(mask_clear,c.mask)||
      mask_clear.depth_stencil!=c.mask_depth)return false;
  for(size_t at=0;at<ops.size();++at) {
    const auto &op=ops[at];
    if(at>=c.near_map_clear&&at<=c.far_receiver&&op.active_query)return false;
    const bool receiver=at==c.near_receiver||at==c.far_receiver;
    if(receiver) {
      if(op.kind!=FusedShadowOpKind::Draw||!sole_fused_shadow_color(op,c.mask)||
          op.depth_stencil!=c.mask_depth||
          !contains_fused_shadow_id(op.reads,c.logical_map))return false;
      continue;
    }
    if(at!=c.mask_clear&&(op.depth_stencil==c.mask_depth||
        contains_fused_shadow_id(op.reads,c.mask_depth)||
        contains_fused_shadow_id(op.colors,c.mask_depth)))return false;
    if(at<c.near_map_clear||at>c.far_receiver)continue;
    if(at==c.mask_clear)continue;
    if(op.kind!=FusedShadowOpKind::Draw&&op.kind!=FusedShadowOpKind::Clear)
      return false;
    if(!sole_fused_shadow_color(op,c.logical_map)||
        op.depth_stencil!=c.caster_depth||
        contains_fused_shadow_id(op.reads,c.logical_map)||
        contains_fused_shadow_id(op.reads,c.mask)||
        contains_fused_shadow_id(op.reads,c.mask_depth)||
        contains_fused_shadow_id(op.reads,c.caster_depth))return false;
  }
  return true;
}
} // namespace mgr::vulkan
