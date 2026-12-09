#include <stdint.h>

__declspec(dllimport) void *__stdcall GetModuleHandleA(const char *);
__declspec(dllimport) void *__stdcall GetCurrentProcess(void);
__declspec(dllimport) int __stdcall VirtualProtect(void *, uint32_t, uint32_t, uint32_t *);
__declspec(dllimport) int __stdcall FlushInstructionCache(void *, const void *, uint32_t);

struct Fixup {
  uint32_t offset;
  uint32_t target_rva;
};

#include "havok_fixups.h"

extern unsigned char havok_code[];

static void write32(unsigned char *place, uint32_t value) {
  __builtin_memcpy(place, &value, sizeof(value));
}

int __stdcall DllMain(void *module, unsigned long reason, void *reserved) {
  (void)module;
  (void)reserved;
  if (reason != 1) return 1;

  uintptr_t image = (uintptr_t)GetModuleHandleA(0);
  uint32_t previous;
  if (!image || !VirtualProtect(havok_code, code_size, 4, &previous)) return 0;
  for (unsigned i = 0; i < sizeof(absolute_fixups) / sizeof(*absolute_fixups); ++i) {
    const struct Fixup *fixup = &absolute_fixups[i];
    write32(havok_code + fixup->offset, image + fixup->target_rva);
  }
  for (unsigned i = 0; i < sizeof(relative_fixups) / sizeof(*relative_fixups); ++i) {
    const struct Fixup *fixup = &relative_fixups[i];
    unsigned char *place = havok_code + fixup->offset;
    write32(place, image + fixup->target_rva - (uintptr_t)(place + 4));
  }
  for (unsigned i = 0; i < sizeof(internal_fixups) / sizeof(*internal_fixups); ++i) {
    const struct Fixup *fixup = &internal_fixups[i];
    write32(havok_code + fixup->offset, fixup->target_rva - (fixup->offset + 4));
  }
  uint32_t ignored;
  if (!VirtualProtect(havok_code, code_size, previous, &ignored)) return 0;
  return FlushInstructionCache(GetCurrentProcess(), havok_code, code_size) != 0;
}
