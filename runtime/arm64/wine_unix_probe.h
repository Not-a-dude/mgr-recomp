#pragma once
#include <stddef.h>
#include <stdint.h>

#define WINE_UNIX_PROBE_ABI 1u
#define WINE_UNIX_PROBE_MAGIC UINT64_C(0x4d4752414f54454c)

/* Fixed-width shared PE/ELF ABI. All pointers are native ARM64 addresses.
 * Changing this layout requires a new ABI version and rebuilding both sides. */
typedef struct {
 uint32_t version;
 uint32_t pc;
 uint32_t teb32;
 uint32_t yielded;
 uint64_t context;
 uint64_t magic;
} WineUnixProbeArgs;
#ifdef __cplusplus
static_assert(sizeof(WineUnixProbeArgs)==32 && offsetof(WineUnixProbeArgs,context)==16 &&
              offsetof(WineUnixProbeArgs,magic)==24,"Unix probe ABI v1");
#else
_Static_assert(sizeof(WineUnixProbeArgs)==32 && offsetof(WineUnixProbeArgs,context)==16 &&
               offsetof(WineUnixProbeArgs,magic)==24,"Unix probe ABI v1");
#endif
