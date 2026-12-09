/* Extended80 transcendental bridge through IEEE binary128 libm.
 * Basic arithmetic remains in Berkeley SoftFloat. These transcendental results
 * inherit the platform binary128 libm's accuracy before rounding to extended80.
 */
#include "softfloat_ext80.h"
#include "platform.h"
#include "softfloat.h"
#include <fenv.h>

#if __LDBL_MANT_DIG__ == 113
typedef long double Quad;
#define QUAD_FUNCTION(name) name##l
#else
typedef __float128 Quad;
#define QUAD_FUNCTION(name) name##q
#endif

#define DECLARE_UNARY(name) extern Quad QUAD_FUNCTION(name)(Quad);
#define DECLARE_BINARY(name) extern Quad QUAD_FUNCTION(name)(Quad, Quad);
DECLARE_UNARY(atan)
DECLARE_UNARY(asin)
DECLARE_UNARY(acos)
DECLARE_UNARY(tan)
DECLARE_UNARY(sin)
DECLARE_UNARY(cos)
DECLARE_UNARY(sinh)
DECLARE_UNARY(cosh)
DECLARE_UNARY(tanh)
DECLARE_UNARY(exp)
DECLARE_UNARY(exp2)
DECLARE_UNARY(log)
DECLARE_UNARY(log2)
DECLARE_UNARY(log10)
DECLARE_BINARY(atan2)
DECLARE_BINARY(pow)
DECLARE_BINARY(hypot)

_Static_assert(sizeof(Quad) == 16, "The transcendental bridge requires binary128");

static Quad to_quad(MgrExt80Bits bits) {
  extFloat80_t value;
  value.signif = (uint64_t)bits;
  value.signExp = (uint16_t)(bits >> 64);
  float128_t converted = extF80_to_f128(value);
  Quad result;
  __builtin_memcpy(&result, &converted, 16);
  return result;
}

static MgrExt80Bits from_quad(Quad value) {
  float128_t raw;
  __builtin_memcpy(&raw, &value, 16);
  extFloat80_t converted = f128_to_extF80(raw);
  return ((MgrExt80Bits)converted.signExp << 64) | converted.signif;
}

static void math_flags(int exceptions) {
  uint_fast8_t flags = 0;
  if (exceptions & FE_INVALID) flags |= softfloat_flag_invalid;
  if (exceptions & FE_DIVBYZERO) flags |= softfloat_flag_infinite;
  if (exceptions & FE_OVERFLOW) flags |= softfloat_flag_overflow;
  if (exceptions & FE_UNDERFLOW) flags |= softfloat_flag_underflow;
  if (exceptions & FE_INEXACT) flags |= softfloat_flag_inexact;
  if (flags) softfloat_raiseFlags(flags);
}

#define UNARY_BRIDGE(name) \
  MgrExt80Bits __mgr_ext80_##name(void *state, MgrExt80Bits bits) { \
    __mgr_ext80_begin(state); \
    Quad argument = to_quad(bits); \
    fenv_t environment; \
    feholdexcept(&environment); \
    Quad result = QUAD_FUNCTION(name)(argument); \
    int exceptions = fetestexcept(FE_ALL_EXCEPT); \
    fesetenv(&environment); \
    math_flags(exceptions); \
    MgrExt80Bits output = from_quad(result); \
    __mgr_ext80_finish(state); \
    return output; \
  }

#define BINARY_BRIDGE(name) \
  MgrExt80Bits __mgr_ext80_##name(void *state, MgrExt80Bits a, MgrExt80Bits b) { \
    __mgr_ext80_begin(state); \
    Quad first = to_quad(a), second = to_quad(b); \
    fenv_t environment; \
    feholdexcept(&environment); \
    Quad result = QUAD_FUNCTION(name)(first, second); \
    int exceptions = fetestexcept(FE_ALL_EXCEPT); \
    fesetenv(&environment); \
    math_flags(exceptions); \
    MgrExt80Bits output = from_quad(result); \
    __mgr_ext80_finish(state); \
    return output; \
  }

UNARY_BRIDGE(atan)
UNARY_BRIDGE(asin)
UNARY_BRIDGE(acos)
UNARY_BRIDGE(tan)
UNARY_BRIDGE(sin)
UNARY_BRIDGE(cos)
UNARY_BRIDGE(sinh)
UNARY_BRIDGE(cosh)
UNARY_BRIDGE(tanh)
UNARY_BRIDGE(exp)
UNARY_BRIDGE(exp2)
UNARY_BRIDGE(log)
UNARY_BRIDGE(log2)
UNARY_BRIDGE(log10)
BINARY_BRIDGE(atan2)
BINARY_BRIDGE(pow)
BINARY_BRIDGE(hypot)
