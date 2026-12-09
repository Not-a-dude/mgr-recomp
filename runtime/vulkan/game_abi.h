#pragma once
#include <stdint.h>
#define MGR_GRAPHICS_ABI 1u
#define MGR_GRAPHICS_MAX_ARGS 32u
enum MgrGraphicsKind {
 MGR_GFX_CONTROL=0, MGR_GFX_D3D9=1, MGR_GFX_DEVICE=2,
 MGR_GFX_TEXTURE=3, MGR_GFX_CUBE=4, MGR_GFX_SURFACE=5,
 MGR_GFX_VERTEXBUFFER=6, MGR_GFX_INDEXBUFFER=7, MGR_GFX_VERTEXSHADER=8,
 MGR_GFX_PIXELSHADER=9, MGR_GFX_DECLARATION=10, MGR_GFX_QUERY=11,
 MGR_GFX_STATEBLOCK=12, MGR_GFX_SWAPCHAIN=13, MGR_GFX_CONSTANTTABLE=14,
 MGR_GFX_D3DX=15
};
/* All args are original 32-bit guest words, including This for COM calls.
 * Return values use raw HRESULT/pointer/ULONG bits. Native pointers never enter
 * guest shells. kind/method are interface identity and actual vtable slot. */
typedef struct MgrGraphicsCall {
 uint32_t version,kind,method,argc;
 uint32_t args[MGR_GRAPHICS_MAX_ARGS];
 int32_t result;
 uint32_t flags;
} MgrGraphicsCall;
typedef struct MgrGraphicsObject {
 uint32_t vtable,refs,kind,id;
} MgrGraphicsObject;
typedef struct MgrGraphicsGate {
 uint32_t pc,kind,method,argc;
} MgrGraphicsGate;
/* CONTROL methods:
 * 0 ping; 1 register gates args[0]=arrayPtr args[1]=count;
 * 2 create object: args[0]=kind,args[1]=shellPtr,args[2]=parentId,
 *                 args[3..]=creation words, returns native id in result;
 * 3 set native X11 window args[0]=XID,args[1]=HWND,args[2]=width,args[3]=height;
 * 4 release native object args[0]=kind,args[1]=id;
 * 5 CPU/resource object allocate low32 shell: args[0]=kind, result=guest pointer;
 * 6 register vtable args[0]=kind,args[1]=vtableGuestPtr.
 * D3DX methods: original import IAT offset index (IAT-0x015fd368)/4.
 * Objects returned by native handlers use registered guest vtables and low32
 * shells. Both PE thunks and AOT fast paths share this exact packet ABI.
 */
#define MGR_GFX_MAPPING_CHANGED 1u
