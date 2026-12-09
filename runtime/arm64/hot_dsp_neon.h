#pragma once

#include <arm_neon.h>
#include <cstdint>
#include <cstring>

#include "runtime.h"
#include "hot_dsp_gate.h"

namespace mgr::arm64 {

// Proposed ARMv8.2-A NEON building blocks for Wwise DSP / Vorbis hotspots.
// These are not complete x86 replacements: try_hot_dsp_neon currently declines
// every case. MGR_AOT_HOT_DSP separately hooks one compiled guest function;
// it is not a switch for all NEON code in the runtime or FEX.
//   0x0141ad60: IMDCT / MDCT butterfly transform
//   0x0141b8f0: IMDCT overlap-add windowing
//   0x0141e580: Vorbis Huffman bit-traversal
//   0x0141e870: Vorbis codebook bit-extraction & vector accumulation

namespace detail {

// 4-wide NEON complex/butterfly step:
//   r0 = a * c + b * s
//   r1 = a * s - b * c
static inline void neon_butterfly4(float * __restrict out_a,
                                   float * __restrict out_b,
                                   const float * __restrict c_ptr,
                                   const float * __restrict s_ptr) {
  float32x4_t a = vld1q_f32(out_a);
  float32x4_t b = vld1q_f32(out_b);
  float32x4_t c = vld1q_f32(c_ptr);
  float32x4_t s = vld1q_f32(s_ptr);
  float32x4_t ac = vmulq_f32(a, c);
  float32x4_t as = vmulq_f32(a, s);
  float32x4_t r0 = vfmaq_f32(ac, b, s);
  float32x4_t r1 = vfmsq_f32(as, b, c);
  vst1q_f32(out_a, r0);
  vst1q_f32(out_b, r1);
}

// 4-wide NEON overlap-add windowing:
//   out[i] = in1[i] * win1[i] + in2[i] * win2[i]
static inline void neon_overlap_add4(float * __restrict out,
                                     const float * __restrict in1,
                                     const float * __restrict win1,
                                     const float * __restrict in2,
                                     const float * __restrict win2,
                                     uint32_t count) {
  uint32_t i = 0;
  for (; i + 4 <= count; i += 4) {
    float32x4_t v1 = vld1q_f32(in1 + i);
    float32x4_t w1 = vld1q_f32(win1 + i);
    float32x4_t v2 = vld1q_f32(in2 + i);
    float32x4_t w2 = vld1q_f32(win2 + i);
    float32x4_t acc = vmulq_f32(v1, w1);
    acc = vfmaq_f32(acc, v2, w2);
    vst1q_f32(out + i, acc);
  }
  for (; i < count; ++i) {
    out[i] = in1[i] * win1[i] + in2[i] * win2[i];
  }
}

// 4-wide NEON vector accumulate: dst[i] += src[i]
static inline void neon_vec_add_f32(float * __restrict dst,
                                    const float * __restrict src,
                                    uint32_t count) {
  uint32_t i = 0;
  for (; i + 4 <= count; i += 4) {
    float32x4_t d = vld1q_f32(dst + i);
    float32x4_t s = vld1q_f32(src + i);
    vst1q_f32(dst + i, vaddq_f32(d, s));
  }
  for (; i < count; ++i) {
    dst[i] += src[i];
  }
}

}  // namespace detail

// Reserved dispatch points for complete, independently verified replacements.
// Return false until both the full calculation and x86 state effects exist.
static inline bool try_hot_dsp_neon(State &cpu, uint32_t pc, Memory &runtime) {
  switch (pc) {
    case 0x0141ad60: {
      // Wwise IMDCT float transform: void imdct(int n, float *buffer)
      const uint32_t esp = cpu.gpr.rsp.dword;
      if (!runtime.guest.accessible(esp, 12, GuestPermission::Read)) return false;
      const uint32_t length = runtime.guest.read<uint32_t>(esp + 4);
      const uint32_t buffer_va = runtime.guest.read<uint32_t>(esp + 8);
      if (length < 32 || length > 8192 || (length & (length - 1)) || (buffer_va & 15)) {
        return false;
      }
      if (!runtime.guest.accessible(buffer_va, length * 4, GuestPermission::Write)) {
        return false;
      }
      // The helper alone does not implement the complete transform or its
      // machine-state effects. Keep execution on the lifted/native path.
      (void)detail::neon_butterfly4;
      return false;
    }
    case 0x0141b8f0: {
      // Wwise IMDCT overlap-add windowing
      (void)detail::neon_overlap_add4;
      return false;
    }
    case 0x0141e580: {
      // Wwise Vorbis Huffman bit-traversal
      return false;
    }
    case 0x0141e870: {
      // Wwise Vorbis codebook bit-extraction & vector accumulation
      (void)detail::neon_vec_add_f32;
      return false;
    }
    default:
      return false;
  }
}

}  // namespace mgr::arm64
