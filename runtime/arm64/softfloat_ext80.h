#pragma once

#include <stdint.h>

typedef unsigned __int128 MgrExt80Bits;

#ifdef __cplusplus
extern "C" {
#endif

/* The carrier's low 80 bits contain the original x87 encoding. */
MgrExt80Bits __mgr_ext80_add(void *, MgrExt80Bits, MgrExt80Bits);
MgrExt80Bits __mgr_ext80_sub(void *, MgrExt80Bits, MgrExt80Bits);
MgrExt80Bits __mgr_ext80_mul(void *, MgrExt80Bits, MgrExt80Bits);
MgrExt80Bits __mgr_ext80_div(void *, MgrExt80Bits, MgrExt80Bits);
MgrExt80Bits __mgr_ext80_rem(void *, MgrExt80Bits, MgrExt80Bits);
MgrExt80Bits __mgr_ext80_remainder(void *, MgrExt80Bits, MgrExt80Bits);
MgrExt80Bits __mgr_ext80_sqrt(void *, MgrExt80Bits);
MgrExt80Bits __mgr_ext80_round(void *, MgrExt80Bits, uint32_t);
uint32_t __mgr_ext80_cmp(void *, MgrExt80Bits, MgrExt80Bits, uint32_t);
float __mgr_ext80_to_f32(void *, MgrExt80Bits);
double __mgr_ext80_to_f64(void *, MgrExt80Bits);
MgrExt80Bits __mgr_f32_to_ext80(void *, float);
MgrExt80Bits __mgr_f64_to_ext80(void *, double);
int64_t __mgr_ext80_to_i64(void *, MgrExt80Bits);
uint64_t __mgr_ext80_to_u64(void *, MgrExt80Bits);
MgrExt80Bits __mgr_i64_to_ext80(void *, int64_t);
MgrExt80Bits __mgr_u64_to_ext80(void *, uint64_t);
uint32_t __mgr_ext80_class(MgrExt80Bits, uint32_t);
void __mgr_ext80_begin(void *);
void __mgr_ext80_finish(void *);

#ifdef __cplusplus
}
#endif
