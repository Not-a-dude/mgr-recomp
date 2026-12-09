/* Integer-ABI adapters to Berkeley SoftFloat's genuine extended80 arithmetic. */
#include "softfloat_ext80.h"
#include "platform.h"
#include "softfloat.h"

enum { kGuestControlOffset = 2768, kGuestFlagsOffset = 2736 };

static extFloat80_t unpack(MgrExt80Bits bits) {
  extFloat80_t result;
  result.signif = (uint64_t)bits;
  result.signExp = (uint16_t)(bits >> 64);
  return result;
}

static MgrExt80Bits pack(extFloat80_t value) {
  return ((MgrExt80Bits)value.signExp << 64) | value.signif;
}

void __mgr_ext80_begin(void *state) {
  uint16_t control = 0x037f;
  if (state) __builtin_memcpy(&control, (uint8_t *)state + kGuestControlOffset, 2);
  static const uint8_t rounding[] = {softfloat_round_near_even, softfloat_round_min,
                                    softfloat_round_max, softfloat_round_minMag};
  softfloat_roundingMode = rounding[(control >> 10) & 3];
  switch ((control >> 8) & 3) {
    case 0: extF80_roundingPrecision = 32; break;
    case 2: extF80_roundingPrecision = 64; break;
    default: extF80_roundingPrecision = 80; break;
  }
  softfloat_exceptionFlags = 0;
}

void __mgr_ext80_finish(void *state) {
  if (!state) return;
  uint8_t *flags = (uint8_t *)state + kGuestFlagsOffset;
  uint16_t status;
  __builtin_memcpy(&status, (uint8_t *)state + kGuestControlOffset + 2, 2);
  if (softfloat_exceptionFlags & softfloat_flag_inexact) { flags[9] = 1; status |= 0x20; }
  if (softfloat_exceptionFlags & softfloat_flag_underflow) { flags[11] = 1; status |= 0x10; }
  if (softfloat_exceptionFlags & softfloat_flag_overflow) { flags[13] = 1; status |= 0x08; }
  if (softfloat_exceptionFlags & softfloat_flag_infinite) { flags[15] = 1; status |= 0x04; }
  if (softfloat_exceptionFlags & softfloat_flag_invalid) { flags[19] = 1; status |= 0x01; }
  __builtin_memcpy((uint8_t *)state + kGuestControlOffset + 2, &status, 2);
}

#define BINARY_WRAPPER(name) \
  MgrExt80Bits __mgr_ext80_##name(void *state, MgrExt80Bits a, MgrExt80Bits b) { \
    __mgr_ext80_begin(state); \
    extFloat80_t result = extF80_##name(unpack(a), unpack(b)); \
    __mgr_ext80_finish(state); \
    return pack(result); \
  }

BINARY_WRAPPER(add)
BINARY_WRAPPER(sub)
BINARY_WRAPPER(mul)
BINARY_WRAPPER(div)

uint32_t __mgr_ext80_class(MgrExt80Bits bits, uint32_t mask) {
  extFloat80_t value = unpack(bits);
  uint16_t exponent = value.signExp & 0x7fff;
  int negative = value.signExp >> 15;
  uint32_t classification;
  if (exponent == 0x7fff) {
    if (value.signif == UINT64_C(0x8000000000000000)) {
      classification = negative ? 4 : 512;
    } else {
      classification = value.signif & UINT64_C(0x4000000000000000) ? 2 : 1;
    }
  } else if (!exponent && !value.signif) {
    classification = negative ? 32 : 64;
  } else if (!exponent && !(value.signif >> 63)) {
    classification = negative ? 16 : 128;
  } else {
    classification = negative ? 8 : 256;
  }
  return (classification & mask) != 0;
}

MgrExt80Bits __mgr_ext80_rem(void *state, MgrExt80Bits a_bits, MgrExt80Bits b_bits) {
  __mgr_ext80_begin(state);
  extF80_roundingPrecision = 80;
  extFloat80_t a = unpack(a_bits), b = unpack(b_bits);
  extFloat80_t result = extF80_rem(a, b);
  /* SoftFloat rem is IEEE remainder. Adjust its sign to LLVM frem/fmod. */
  if (result.signif && (result.signExp & 0x7fff) != 0x7fff &&
      ((result.signExp ^ a.signExp) & 0x8000)) {
    b.signExp = (b.signExp & 0x7fff) | (a.signExp & 0x8000);
    result = extF80_add(result, b);
  }
  __mgr_ext80_finish(state);
  return pack(result);
}

MgrExt80Bits __mgr_ext80_remainder(void *state, MgrExt80Bits a, MgrExt80Bits b) {
  __mgr_ext80_begin(state);
  extFloat80_t result = extF80_rem(unpack(a), unpack(b));
  __mgr_ext80_finish(state);
  return pack(result);
}

MgrExt80Bits __mgr_ext80_sqrt(void *state, MgrExt80Bits a) {
  __mgr_ext80_begin(state);
  extFloat80_t result = extF80_sqrt(unpack(a));
  __mgr_ext80_finish(state);
  return pack(result);
}

MgrExt80Bits __mgr_ext80_round(void *state, MgrExt80Bits a, uint32_t mode) {
  __mgr_ext80_begin(state);
  /* 0=current, 1=ceil, 2=floor, 3=trunc, 4=round-away, 5=round-even. */
  static const uint8_t modes[] = {0, softfloat_round_max, softfloat_round_min,
      softfloat_round_minMag, softfloat_round_near_maxMag, softfloat_round_near_even};
  uint8_t rounding = mode && mode < 6 ? modes[mode] : softfloat_roundingMode;
  extFloat80_t result = extF80_roundToInt(unpack(a), rounding, true);
  __mgr_ext80_finish(state);
  return pack(result);
}

static int is_nan(extFloat80_t a) {
  return (a.signExp & 0x7fff) == 0x7fff && (a.signif & UINT64_C(0x7fffffffffffffff));
}

static void store_rounding_c1(void *state, extFloat80_t input,
                               extFloat80_t rounded, uint8_t exceptions) {
  if (!state) return;
  uint16_t fop;
  __builtin_memcpy(&fop, (uint8_t *)state + kGuestControlOffset + 6, 2);
  const unsigned escape = (fop >> 8) & 7, modrm = fop & 255;
  const unsigned reg = (modrm >> 3) & 7;
  if ((escape != 1 && escape != 5) || (modrm >> 6) == 3 ||
      (reg != 2 && reg != 3)) return;
  input.signExp &= 0x7fff;
  rounded.signExp &= 0x7fff;
  uint8_t increment = 0;
  if (!(exceptions & softfloat_flag_invalid) &&
      (exceptions & softfloat_flag_inexact) && !is_nan(input) && !is_nan(rounded))
    increment = extF80_lt_quiet(input, rounded);
  /* FST/FSTP C1 records a rounded significand increment, including negative
   * values, rather than the direction toward positive infinity. */
  ((uint8_t *)state)[kGuestFlagsOffset + 3] = increment;
  softfloat_exceptionFlags = exceptions;
}

uint32_t __mgr_ext80_cmp(void *state, MgrExt80Bits a_bits, MgrExt80Bits b_bits,
                          uint32_t predicate) {
  __mgr_ext80_begin(state);
  extFloat80_t a = unpack(a_bits), b = unpack(b_bits);
  int unordered = is_nan(a) || is_nan(b);
  int equal = !unordered && extF80_eq(a, b);
  int less = !unordered && extF80_lt_quiet(a, b);
  int greater = !unordered && extF80_lt_quiet(b, a);
  uint32_t result;
  switch (predicate) {
    case 0: result = 0; break;
    case 1: result = equal; break;
    case 2: result = greater; break;
    case 3: result = greater || equal; break;
    case 4: result = less; break;
    case 5: result = less || equal; break;
    case 6: result = !unordered && !equal; break;
    case 7: result = !unordered; break;
    case 8: result = unordered; break;
    case 9: result = unordered || equal; break;
    case 10: result = unordered || greater; break;
    case 11: result = unordered || greater || equal; break;
    case 12: result = unordered || less; break;
    case 13: result = unordered || less || equal; break;
    case 14: result = !equal; break;
    default: result = 1; break;
  }
  if (extF80_isSignalingNaN(a) || extF80_isSignalingNaN(b)) {
    softfloat_raiseFlags(softfloat_flag_invalid);
  }
  __mgr_ext80_finish(state);
  return result;
}

float __mgr_ext80_to_f32(void *state, MgrExt80Bits a) {
  __mgr_ext80_begin(state);
  float32_t result = extF80_to_f32(unpack(a));
  uint8_t exceptions = softfloat_exceptionFlags;
  store_rounding_c1(state, unpack(a), f32_to_extF80(result), exceptions);
  float value;
  __builtin_memcpy(&value, &result.v, 4);
  __mgr_ext80_finish(state);
  return value;
}

double __mgr_ext80_to_f64(void *state, MgrExt80Bits a) {
  __mgr_ext80_begin(state);
  float64_t result = extF80_to_f64(unpack(a));
  uint8_t exceptions = softfloat_exceptionFlags;
  store_rounding_c1(state, unpack(a), f64_to_extF80(result), exceptions);
  double value;
  __builtin_memcpy(&value, &result.v, 8);
  __mgr_ext80_finish(state);
  return value;
}

MgrExt80Bits __mgr_f32_to_ext80(void *state, float a) {
  __mgr_ext80_begin(state);
  float32_t value;
  __builtin_memcpy(&value.v, &a, 4);
  extFloat80_t result = f32_to_extF80(value);
  __mgr_ext80_finish(state);
  return pack(result);
}

MgrExt80Bits __mgr_f64_to_ext80(void *state, double a) {
  __mgr_ext80_begin(state);
  float64_t value;
  __builtin_memcpy(&value.v, &a, 8);
  extFloat80_t result = f64_to_extF80(value);
  __mgr_ext80_finish(state);
  return pack(result);
}

int64_t __mgr_ext80_to_i64(void *state, MgrExt80Bits a) {
  __mgr_ext80_begin(state);
  int64_t result = extF80_to_i64_r_minMag(unpack(a), true);
  __mgr_ext80_finish(state);
  return result;
}

uint64_t __mgr_ext80_to_u64(void *state, MgrExt80Bits a) {
  __mgr_ext80_begin(state);
  uint64_t result = extF80_to_ui64_r_minMag(unpack(a), true);
  __mgr_ext80_finish(state);
  return result;
}

MgrExt80Bits __mgr_i64_to_ext80(void *state, int64_t a) {
  __mgr_ext80_begin(state);
  extFloat80_t result = i64_to_extF80(a);
  __mgr_ext80_finish(state);
  return pack(result);
}

MgrExt80Bits __mgr_u64_to_ext80(void *state, uint64_t a) {
  __mgr_ext80_begin(state);
  extFloat80_t result = ui64_to_extF80(a);
  __mgr_ext80_finish(state);
  return pack(result);
}
