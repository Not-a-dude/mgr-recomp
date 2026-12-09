// Compare software extended80 with native x87 and emit a portable result hash.
#include "../runtime/arm64/softfloat_ext80.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

using Bits80 = MgrExt80Bits;
using Operation = Bits80 (*)(void *, Bits80, Bits80);

static Bits80 bits(uint16_t exponent, uint64_t significand) {
  return (Bits80(exponent) << 64) | significand;
}

#if defined(__x86_64__)
__attribute__((noinline)) static Bits80 native_binary(unsigned operation, Bits80 a_bits,
                                                      Bits80 b_bits, uint16_t control) {
  long double a = 0, b = 0, result;
  std::memcpy(&a, &a_bits, 10);
  std::memcpy(&b, &b_bits, 10);
  asm volatile("fldcw %0" : : "m"(control));
  switch (operation) {
    case 0: result = a + b; break;
    case 1: result = a - b; break;
    case 2: result = a * b; break;
    case 3: result = a / b; break;
    default:
      // FPREM computes the truncating remainder represented by LLVM frem.
      asm volatile("fldt %2; fldt %1; 1: fprem; fnstsw %%ax; test $0x400, %%ax; "
                   "jnz 1b; fstpt %0; fstp %%st(0)"
                   : "=m"(result) : "m"(a), "m"(b) : "ax", "cc", "st");
      break;
  }
  Bits80 output = 0;
  std::memcpy(&output, &result, 10);
  return output;
}
#endif

static void check(bool condition, const char *message) {
  if (!condition) { std::fprintf(stderr, "%s\n", message); std::exit(1); }
}

int main() {
  alignas(16) std::array<uint8_t, 3504> state{};
  const Operation operations[] = {__mgr_ext80_add, __mgr_ext80_sub, __mgr_ext80_mul,
                                  __mgr_ext80_div, __mgr_ext80_rem};
  const Bits80 one = bits(0x3fff, UINT64_C(0x8000000000000000));
  const Bits80 tiny = bits(0x3fc0, UINT64_C(0x8000000000000000));
  const Bits80 huge = bits(0x6000, UINT64_C(0x8000000000000000));
  const Bits80 values[][2] = {
      {one, tiny}, {one, one}, {one, tiny | (Bits80(1) << 79)},
      {huge, one}, {bits(0, 1), one},
      {bits(0x4002, UINT64_C(0xa000000000000000)), bits(0x4000, UINT64_C(0xc000000000000000))},
      {bits(0xc001, UINT64_C(0xe000000000000000)), bits(0x4000, UINT64_C(0xc000000000000000))},
      {one, huge}, {bits(0x7ffe, UINT64_MAX), one}};
  const uint16_t precisions[] = {0x007f, 0x027f, 0x037f};
  uint64_t hash = UINT64_C(1469598103934665603);
  unsigned count = 0;
  for (auto precision : precisions) for (uint16_t rounding = 0; rounding < 4; ++rounding) {
    uint16_t control = precision | (rounding << 10);
    std::memcpy(state.data() + 2768, &control, 2);
    for (const auto &pair : values) for (unsigned op = 0; op < 5; ++op) {
      Bits80 result = operations[op](state.data(), pair[0], pair[1]);
#if defined(__x86_64__)
      Bits80 native = native_binary(op, pair[0], pair[1], control);
      if (result != native) {
        std::fprintf(stderr, "Mismatch cw=%04x op=%u case=%u soft=%04x:%016llx "
                     "native=%04x:%016llx\n", control, op, unsigned(&pair - values),
                     unsigned(result >> 64), (unsigned long long)result,
                     unsigned(native >> 64), (unsigned long long)native);
        return 1;
      }
#endif
      for (unsigned index = 0; index < 10; ++index) {
        hash ^= uint8_t(result >> (index * 8));
        hash *= UINT64_C(1099511628211);
      }
      ++count;
    }
  }
  uint16_t control = 0x037f;
  std::memcpy(state.data() + 2768, &control, 2);
#if defined(__x86_64__)
  asm volatile("fldcw %0" : : "m"(control));
#endif
  check(__mgr_ext80_add(state.data(), one, tiny) != one, "Lost the extended significand bit");
  check(__mgr_ext80_mul(state.data(), huge, one) == huge, "Lost the extended exponent range");
  check(__mgr_ext80_cmp(state.data(), bits(0x7fff, UINT64_C(0xc000000000000001)), one, 8),
        "NaN unordered comparison failed");
  check(__mgr_ext80_to_i64(state.data(), bits(0xc001, UINT64_C(0xe000000000000000))) == -7,
        "Integer conversion failed");
  std::printf("%u extended80 arithmetic cases %016llx\n", count, (unsigned long long)hash);
}
