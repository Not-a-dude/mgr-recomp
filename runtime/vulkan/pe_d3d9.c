/* Thin PE32 COM ABI transport to the native AArch64 Vulkan implementation.
 * No D3D/DXVK/WineD3D implementation is imported or delegated to here. */
#define COBJMACROS
#include <d3d9.h>
#include <winternl.h>
#include "game_abi.h"
_Static_assert(sizeof(void *)==4,"PE transport requires 32-bit guest pointers");
_Static_assert(sizeof(MgrGraphicsCall)==152,"Shared graphics packet ABI");
_Static_assert(sizeof(MgrGraphicsObject)==16,"Guest shell ABI");
_Static_assert(sizeof(D3DPRESENT_PARAMETERS)==56,"PE32 presentation ABI");
_Static_assert(sizeof(D3DCAPS9)==304,"D3D9 caps ABI");

__declspec(dllimport) LONG WINAPI __wine_unix_call(uint64_t, unsigned int, void *);
static uint64_t unix_handle;
static volatile LONG init_state;
static HWND device_window;
static uint32_t forced_width,forced_height;
static int pinned_game_dimensions;

static uint32_t word_float(float value) {
  union { float f; uint32_t u; } bits;
  bits.f=value;
  return bits.u;
}
static float float_word(uint32_t value) {
  union { float f; uint32_t u; } bits;
  bits.u=value;
  return bits.f;
}
static int32_t raw_call(MgrGraphicsCall *call) {
  LONG status=__wine_unix_call(unix_handle,0,call);
  if(status<0) call->result=status;
  return call->result;
}
static int32_t register_tables(void);

/* Pinned MGR image only: keep engine resource dimensions consistent with the
 * custom backbuffer. Addresses/formulas are documented in resolution-state.md.
 * This changes process data, never the user's EXE or saved GraphicOption. */
static int sync_game_dimensions(D3DPRESENT_PARAMETERS *pp,uint32_t width,uint32_t height) {
  uintptr_t address=(uintptr_t)pp;
  if(address!=0x01f205e8u && address!=0x01f20620u) return 1;
  unsigned char *base=(unsigned char *)GetModuleHandleA(0);
  if((uintptr_t)base!=0x00400000u) return 0;
  IMAGE_DOS_HEADER *dos=(IMAGE_DOS_HEADER *)base;
  if(dos->e_magic!=IMAGE_DOS_SIGNATURE || dos->e_lfanew<0 || dos->e_lfanew>4096) return 0;
  IMAGE_NT_HEADERS32 *nt=(IMAGE_NT_HEADERS32 *)(base+dos->e_lfanew);
  if(nt->Signature!=IMAGE_NT_SIGNATURE || nt->FileHeader.Machine!=IMAGE_FILE_MACHINE_I386 ||
     nt->FileHeader.TimeDateStamp!=0x52e76f3au || nt->OptionalHeader.SizeOfImage!=0x021df000u ||
     nt->OptionalHeader.AddressOfEntryPoint!=0x00bdeb47u) return 0;
  volatile uint32_t *state=(volatile uint32_t *)(uintptr_t)0x01f20668u;
  uint32_t old_width=state[0x74/4],old_height=state[0x78/4];
  if(!old_width || !old_height || old_width>16384 || old_height>16384 ||
     (pp->BackBufferWidth && pp->BackBufferWidth!=old_width) ||
     (pp->BackBufferHeight && pp->BackBufferHeight!=old_height)) return 0;
  state[0x40/4]=width;state[0x44/4]=height;
  state[0x74/4]=width;state[0x78/4]=height;
  state[0x7c/4]=width;state[0x80/4]=height;
  volatile uint32_t *selected=(volatile uint32_t *)(uintptr_t)0x0189f580u;
  selected[0]=width;selected[1]=height;selected[2]=width;selected[3]=height;
  *(volatile float *)(uintptr_t)0x018da490u=(float)width/1280.0f;
  *(volatile float *)(uintptr_t)0x018da494u=(float)height/720.0f;
  state[0x48/4]=width;state[0x4c/4]=height;
  *(volatile float *)(uintptr_t)0x01f206b8u=(float)height/(float)width;
  uint32_t crop_x=0,crop_y=0;
  if((uint64_t)height*16u<(uint64_t)width*9u)
    crop_x=(width-(uint32_t)((double)height/9.0*16.0))/2;
  else crop_y=(height-(uint32_t)((double)width*0.0625*9.0))/2;
  state[0x58/4]=crop_x;state[0x5c/4]=crop_y;
  state[0x60/4]=width-2*crop_x;state[0x64/4]=height-2*crop_y;
  /* Both windowed/fullscreen PP blocks are engine-owned; preserve all other fields. */
  volatile uint32_t *windowed=(volatile uint32_t *)(uintptr_t)0x01f205e8u;
  volatile uint32_t *fullscreen=(volatile uint32_t *)(uintptr_t)0x01f20620u;
  windowed[0]=fullscreen[0]=width;windowed[1]=fullscreen[1]=height;
  pinned_game_dimensions=1;
  return 1;
}

/* Use Win32 to update Wine's window bookkeeping as well as the X window.
 * No CONTROL3/native WSI reset occurs here: Present only repairs size drift. */
static int32_t maintain_window_size(HWND override) {
  HWND window=override ? override : device_window;
  if(!window || !forced_width || !forced_height) return 0;
  RECT client;
  if(!GetClientRect(window,&client)) return (int32_t)D3DERR_INVALIDCALL;
  if((uint32_t)(client.right-client.left)==forced_width &&
     (uint32_t)(client.bottom-client.top)==forced_height) return 0;
  RECT wanted={0,0,(LONG)forced_width,(LONG)forced_height};
  if(!AdjustWindowRectEx(&wanted,(DWORD)GetWindowLongA(window,GWL_STYLE),FALSE,
                         (DWORD)GetWindowLongA(window,GWL_EXSTYLE)))
    return (int32_t)D3DERR_INVALIDCALL;
  if(pinned_game_dimensions && window==device_window) {
    *(volatile uint32_t *)(uintptr_t)0x018ce9a4u=forced_width;
    *(volatile uint32_t *)(uintptr_t)0x018ce9a8u=forced_height;
  }
  if(!SetWindowPos(window,0,0,0,wanted.right-wanted.left,wanted.bottom-wanted.top,
                   SWP_NOMOVE|SWP_NOZORDER|SWP_NOACTIVATE))
    return (int32_t)D3DERR_INVALIDCALL;
  return 0;
}

int32_t __cdecl mgr_graphics_init(void) {
  LONG old=InterlockedCompareExchange(&init_state,1,0);
  if(old) {
    while(init_state==1) Sleep(0);
    return init_state==2 ? 0 : (int32_t)0xc0000001;
  }
  static WCHAR filename[]={'m','g','r','_','g','a','m','e','_','g','r','a','p','h','i','c','s','.','d','l','l',0};
  UNICODE_STRING name;
  uint64_t result[2]={0,0};
  name.Length=sizeof(filename)-sizeof(filename[0]);
  name.MaximumLength=sizeof(filename);
  name.Buffer=filename;
  LONG status=NtQueryVirtualMemory((HANDLE)(LONG_PTR)-1,&name,(MEMORY_INFORMATION_CLASS)1002,
                                  result,sizeof(result),0);
  if(status>=0 && result[1]) {
    unix_handle=result[1];
    MgrGraphicsCall ping={MGR_GRAPHICS_ABI,MGR_GFX_CONTROL,0,0,{0},0,0};
    status=raw_call(&ping);
    if(status>=0) status=register_tables();
  } else if(status>=0) status=(LONG)0xc0000001;
  InterlockedExchange(&init_state,status<0 ? -1 : 2);
  return status;
}
int32_t __cdecl mgr_graphics_call(MgrGraphicsCall *call) {
  if(!call || call->version!=MGR_GRAPHICS_ABI || call->argc>MGR_GRAPHICS_MAX_ARGS)
    return (int32_t)0x80070057;
  if(init_state!=2) {
    int32_t status=mgr_graphics_init();
    if(status<0) { call->result=status; return status; }
  }
  return raw_call(call);
}
static int32_t prepare_window(D3DPRESENT_PARAMETERS *parameters,HWND focus) {
  if(!parameters) return (int32_t)D3DERR_INVALIDCALL;
  HWND window=parameters->hDeviceWindow ? parameters->hDeviceWindow : focus;
  if(window) device_window=window;
  else window=device_window;
  char text[24];
  uint32_t requested[2]={0,0};
  const char *variables[2]={"MGR_NATIVE_WIDTH","MGR_NATIVE_HEIGHT"};
  for(unsigned i=0;i<2;++i) {
    DWORD n=GetEnvironmentVariableA(variables[i],text,sizeof(text));
    if(n && n<sizeof(text)) {
      uint32_t value=0;
      for(DWORD j=0;j<n && text[j]>='0' && text[j]<='9';++j)value=value*10+(text[j]-'0');
      if(value>0 && value<=16384)requested[i]=value;
    }
  }
  if(requested[0] && requested[1]) {
    if(!sync_game_dimensions(parameters,requested[0],requested[1])) return (int32_t)D3DERR_INVALIDCALL;
    forced_width=requested[0];forced_height=requested[1];
    parameters->BackBufferWidth=requested[0];parameters->BackBufferHeight=requested[1];
    RECT wanted={0,0,(LONG)requested[0],(LONG)requested[1]};
    AdjustWindowRectEx(&wanted,(DWORD)GetWindowLongA(window,GWL_STYLE),FALSE,(DWORD)GetWindowLongA(window,GWL_EXSTYLE));
    SetWindowPos(window,0,0,0,wanted.right-wanted.left,wanted.bottom-wanted.top,SWP_NOMOVE|SWP_NOZORDER|SWP_NOACTIVATE);
  }
  HANDLE xid=GetPropA(window,"__wine_x11_client_window");
  if(!xid) xid=GetPropA(window,"__wine_x11_whole_window");
  RECT client={0,0,0,0};
  GetClientRect(window,&client);
  uint32_t width=parameters->BackBufferWidth ? parameters->BackBufferWidth : (uint32_t)(client.right-client.left);
  uint32_t height=parameters->BackBufferHeight ? parameters->BackBufferHeight : (uint32_t)(client.bottom-client.top);
  MgrGraphicsCall call={MGR_GRAPHICS_ABI,MGR_GFX_CONTROL,3,4,
    {(uint32_t)(uintptr_t)xid,(uint32_t)(uintptr_t)window,width,height},0,0};
  return raw_call(&call);
}

/* Typed signatures and vtables are generated directly from the installed Wine
 * ABI header, not from game code. Each body forwards exact guest stack words. */
#include "pe_d3d9_methods.h"

IDirect3D9 *WINAPI Direct3DCreate9(UINT sdk_version) {
  if(sdk_version!=D3D_SDK_VERSION || mgr_graphics_init()<0) return 0;
  MgrGraphicsCall call={MGR_GRAPHICS_ABI,MGR_GFX_CONTROL,5,1,{MGR_GFX_D3D9},0,0};
  int32_t pointer=raw_call(&call);
  return pointer>0 ? (IDirect3D9 *)(uintptr_t)(uint32_t)pointer : 0;
}
HRESULT WINAPI Direct3DCreate9Ex(UINT sdk_version,IDirect3D9Ex **result) {
  (void)sdk_version;
  if(result) *result=0;
  return D3DERR_NOTAVAILABLE;
}
static int perf_level;
int WINAPI D3DPERF_BeginEvent(D3DCOLOR color,const WCHAR *name) {
  (void)color;(void)name;return perf_level++;
}
int WINAPI D3DPERF_EndEvent(void) { return --perf_level; }
DWORD WINAPI D3DPERF_GetStatus(void) { return 0; }
BOOL WINAPI D3DPERF_QueryRepeatFrame(void) { return FALSE; }
void WINAPI D3DPERF_SetMarker(D3DCOLOR color,const WCHAR *name) {(void)color;(void)name;}
void WINAPI D3DPERF_SetOptions(DWORD options) {(void)options;}
void WINAPI D3DPERF_SetRegion(D3DCOLOR color,const WCHAR *name) {(void)color;(void)name;}
BOOL WINAPI DllMain(HINSTANCE module,DWORD reason,void *reserved) {
  (void)module;(void)reason;(void)reserved;return TRUE;
}
