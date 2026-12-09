/* Native-transport/COM capability fixture, not the game or a frame-rate test. */
#define COBJMACROS
#include <initguid.h>
#include <d3d9.h>

static void output(const char *text) {
  DWORD length=0,written;
  while(text[length]) ++length;
  WriteFile(GetStdHandle(STD_OUTPUT_HANDLE),text,length,&written,0);
}
void WINAPI mainCRTStartup(void) {
  IDirect3D9 *root=Direct3DCreate9(D3D_SDK_VERSION),*second=0;
  if(!root) { output("custom d3d9 create: FAIL\n");ExitProcess(1); }
  if(IDirect3D9_GetAdapterCount(root)!=1) { output("custom d3d9 adapter count: FAIL\n");ExitProcess(2); }
  if(IDirect3D9_QueryInterface(root,&IID_IDirect3D9,(void **)&second)<0 || second!=root) {
    output("custom d3d9 QueryInterface: FAIL\n");ExitProcess(3);
  }
  IDirect3D9_Release(second);
  D3DCAPS9 caps;
  if(IDirect3D9_GetDeviceCaps(root,0,D3DDEVTYPE_HAL,&caps)<0 ||
     caps.VertexShaderVersion<0xfffe0300u || caps.PixelShaderVersion<0xffff0300u) {
    output("custom d3d9 shader capabilities: FAIL\n");ExitProcess(4);
  }
  D3DDISPLAYMODE mode;
  if(IDirect3D9_GetAdapterDisplayMode(root,0,&mode)<0 || !mode.Width || !mode.Height) {
    output("custom d3d9 display mode: FAIL\n");ExitProcess(5);
  }
  IDirect3D9_Release(root);
  output("custom d3d9 PE32->native Unix transport, COM and caps: PASS\n");
  ExitProcess(0);
}
