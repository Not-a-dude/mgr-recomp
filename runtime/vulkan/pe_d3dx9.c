/* Our PE32 D3DX facade. Only transports the installed game's calls to native
 * AArch64 code; no D3DX/WineD3D/DXVK implementation is loaded or forwarded. */
#include "game_abi.h"
#define IMPORT __declspec(dllimport)
#define WINAPI __attribute__((stdcall))
IMPORT int32_t mgr_graphics_init(void);
IMPORT int32_t mgr_graphics_call(MgrGraphicsCall *);

static uint32_t invoke(uint32_t kind, uint32_t method, uint32_t argc,
                       const uint32_t *args) {
  MgrGraphicsCall call = {0};
  call.version = MGR_GRAPHICS_ABI;
  call.kind = kind;
  call.method = method;
  call.argc = argc;
  for (uint32_t i = 0; i < argc; ++i)
    call.args[i] = args[i];
  return (uint32_t)mgr_graphics_call(&call);
}
#include "pe_d3dx9_stubs.h"

int WINAPI DllMain(void *module, uint32_t reason, void *reserved) {
  (void)module;
  (void)reserved;
  if (reason == 1) {
    if (mgr_graphics_init() < 0)
      return 0;
    uint32_t table[] = {MGR_GFX_CONSTANTTABLE,
                        (uint32_t)(uintptr_t)constant_vtable};
    if ((int32_t)invoke(MGR_GFX_CONTROL, 6, 2, table) < 0)
      return 0;
    uint32_t register_args[] = {(uint32_t)(uintptr_t)gates,
                                sizeof(gates) / sizeof(gates[0])};
    if ((int32_t)invoke(MGR_GFX_CONTROL, 1, 2, register_args) < 0)
      return 0;
  }
  return 1;
}
