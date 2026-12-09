#pragma once
#include <stdint.h>

#define MGR_HOT_DSP_PC UINT32_C(0x0141ad60)
#define MGR_HOT_DSP_PROLOGUE 21u
#define MGR_HOT_DSP_PROLOGUE_FNV UINT64_C(0xf1ee3a312338535d)

// The opt-in gate accepts only the length/control domain covered by the
// original-x86/AArch64 oracle. OS mapping permissions are checked separately.
static inline int mgr_hot_dsp_context_eligible(
    uint32_t length, uint32_t buffer, uint32_t stack, uint32_t flags,
    uint16_t control, uint16_t status, uint8_t tags, uint32_t mxcsr) {
  if (length < 32 || length > 8192 || (length & (length - 1)) ||
      (buffer & 15) || stack < 44 || (uint64_t)stack + 12 > UINT32_MAX ||
      (uint64_t)buffer + (uint64_t)length * 4 > UINT32_MAX ||
      (flags & UINT32_C(0x40500)) || (control & 0x3f) != 0x3f ||
      (status & 0x80) || (tags & (1u << (((status >> 11) + 7) & 7))) ||
      (mxcsr & UINT32_C(0xffff8040)) || (mxcsr & 0x1f80) != 0x1f80)
    return 0;
  return !((uint64_t)buffer < (uint64_t)stack + 12 &&
           (uint64_t)stack - 44 < (uint64_t)buffer + (uint64_t)length * 4);
}
