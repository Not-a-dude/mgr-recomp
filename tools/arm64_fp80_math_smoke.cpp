#include "../runtime/arm64/softfloat_ext80.h"
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" MgrExt80Bits __mgr_ext80_atan(void *, MgrExt80Bits);
extern "C" MgrExt80Bits __mgr_ext80_log2(void *, MgrExt80Bits);
extern "C" MgrExt80Bits __mgr_ext80_exp2(void *, MgrExt80Bits);

static void check(bool condition, const char *message) {
  if (!condition) { std::fprintf(stderr, "%s\n", message); std::exit(1); }
}

static MgrExt80Bits bits(uint16_t exponent, uint64_t significand) {
  return (MgrExt80Bits(exponent) << 64) | significand;
}

static void close(MgrExt80Bits actual, MgrExt80Bits expected, const char *message) {
  MgrExt80Bits difference = actual > expected ? actual - expected : expected - actual;
  check(difference <= 4, message);
}

int main() {
  alignas(16) std::array<uint8_t, 3504> state{};
  const uint16_t control = 0x037f;
  std::memcpy(state.data() + 2768, &control, 2);
  const auto one = bits(0x3fff, UINT64_C(0x8000000000000000));
  const auto huge = bits(0x6000, UINT64_C(0x8000000000000000));
  close(__mgr_ext80_atan(state.data(), one),
        bits(0x3ffe, UINT64_C(0xc90fdaa22168c235)), "atan(1) differs by more than 4 ulp");
  close(__mgr_ext80_atan(state.data(), huge),
        bits(0x3fff, UINT64_C(0xc90fdaa22168c235)), "atan extended-range input failed");
  check(__mgr_ext80_log2(state.data(), huge) == __mgr_i64_to_ext80(state.data(), 8193),
        "log2 extended exponent failed");
  check(__mgr_ext80_exp2(state.data(), 0) == one, "exp2(0) failed");
  const auto negative_one = one | (MgrExt80Bits(1) << 79);
  auto nan = __mgr_ext80_log2(state.data(), negative_one);
  check(__mgr_ext80_class(nan, 3), "log2 negative input did not produce NaN");
  check(state[2736 + 19], "Invalid-operation exception was not recorded");
  auto infinity = __mgr_ext80_log2(state.data(), 0);
  check(__mgr_ext80_class(infinity, 4), "log2(0) did not produce negative infinity");
  check(state[2736 + 15], "Division-by-zero exception was not recorded");
  std::puts("Binary128 bridge extended range, <=4 ulp atan, NaN and exception flags passed");
}
