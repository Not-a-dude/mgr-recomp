#include "middleware_windows.h"

__declspec(dllimport) int __cdecl mw_register(MwWord, unsigned char *, MwWord);
extern unsigned char mw_code[];

extern void *__safe_se_handler_table[];
extern unsigned char __safe_se_handler_count;

typedef struct {
  MwWord size, timestamp;
  uint16_t major, minor;
  MwWord clear_flags, set_flags, critical_section_timeout;
  MwWord decommit_free, decommit_total, lock_prefix, allocation_limit;
  MwWord virtual_threshold, heap_flags, affinity;
  uint16_t csd, dependent_flags;
  MwWord edit_list, cookie;
  void **handlers;
  void *handler_count;
} MwLoadConfig;

// LLD fills the SafeSEH symbols from the original PE's handler RVAs, exported
// as assembler labels in this module's mirrored code section.
const MwLoadConfig _load_config_used = {
  .size = sizeof(MwLoadConfig),
  .handlers = __safe_se_handler_table,
  .handler_count = &__safe_se_handler_count,
};

// A named import makes the OS initialize every generated module before the
// game's TLS callbacks and original PE entry point.
void __cdecl mw_present(void) {}

int __stdcall DllMain(void *module, MwWord reason, void *reserved) {
  (void)module;
  (void)reserved;
  return reason != 1 || mw_register(MW_OWNER, mw_code, MW_TEXT_SIZE);
}
