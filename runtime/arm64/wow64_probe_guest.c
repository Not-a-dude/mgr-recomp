#include <stdint.h>
typedef void *Handle;
__declspec(dllimport) uint32_t __stdcall GetCurrentThreadId(void);
__declspec(dllimport) uint32_t __stdcall GetTickCount(void);
__declspec(dllimport) Handle __stdcall CreateThread(void *,uint32_t,uint32_t (__stdcall *)(void *),void *,uint32_t,uint32_t *);
__declspec(dllimport) uint32_t __stdcall WaitForSingleObject(Handle,uint32_t);
__declspec(dllimport) int __stdcall GetExitCodeThread(Handle,uint32_t *);
__declspec(dllimport) int __stdcall CloseHandle(Handle);
__declspec(dllimport) Handle __stdcall GetStdHandle(uint32_t);
__declspec(dllimport) int __stdcall WriteFile(Handle,const void *,uint32_t,uint32_t *,void *);
__declspec(dllimport) void __stdcall ExitProcess(uint32_t);

volatile uint32_t native_hits;
volatile uint32_t native_yields;
volatile uint32_t tick_value;
__declspec(noinline) int aot_candidate(int a,int b) {
 /* The native trap changes guest counters: prevent caller purity inference. */
 __asm__ __volatile__("" ::: "memory");
 return a*7+b*11;
}
__declspec(noinline) int aot_import_candidate(int value) {
 tick_value=GetTickCount();
 return value*9+17;
}
static uint32_t __stdcall worker(void *arg) { return GetCurrentThreadId() ? (uint32_t)(uintptr_t)arg : 0; }
void mainCRTStartup(void) {
 uint32_t id=0,exit=0,written=0;
 Handle thread=CreateThread(0,0,worker,(void *)0x1234,0,&id);
 uint32_t result=(!thread || WaitForSingleObject(thread,10000)!=0 || !GetExitCodeThread(thread,&exit) || exit!=0x1234);
 if(thread) CloseHandle(thread);
 if(aot_candidate(3,4)!=65) result|=2;
 if(aot_candidate(-9,13)!=80) result|=4;
 if(aot_import_candidate(7)!=80) result|=8;
 if(!tick_value) result|=16;
 if(native_hits!=4) result|=32;
 if(native_yields!=1) result|=64;
 const char ok[]="ARM64 Wine/FEX Remill AOT bridge passed (native_hits=4, native_yields=1, Win32 tick observed)\r\n";
 const char fail[]="ARM64 Wine/FEX Remill AOT bridge FAILED\r\n";
 WriteFile(GetStdHandle((uint32_t)-11),result?fail:ok,result?sizeof(fail)-1:sizeof(ok)-1,&written,0);
 ExitProcess(result);
}
