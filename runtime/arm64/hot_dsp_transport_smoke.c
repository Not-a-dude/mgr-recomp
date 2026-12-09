// Exercise the actual PE VEH handler with controlled Wine/FEX service stubs.
// This does not run the game or claim actual Wine integration coverage.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include "wine_game_bridge.c"
#include "hot_dsp_fixture_prologue.h"
static WowContext fixture;
static unsigned dispatch_calls,set_calls,flush_calls,yield_mode;
static unsigned notify_pending,notify_pre,notify_post,backend_executable,protect_fail;
static uint8_t fake_teb[8192];
static void check(int value,const char *name){if(!value){fprintf(stderr,"FAIL %s\n",name);exit(1);}}
static void set_teb(void){__asm__ volatile("mov x18, %0"::"r"((uintptr_t)fake_teb));}
static void flush(const void *p,size_t n){(void)p;(void)n;++flush_calls;}
void *ptr_BTCpuFlushInstructionCache2=(void*)flush;
static void notify(void *p,size_t bytes,uint32_t protection,int post,Status status) {
 check(p==(void*)0x60000000 && bytes==4096 && protection==0x20,"trampoline notification range");
 if(!post) {check(!notify_pending,"notification pre lock");notify_pending=1;++notify_pre;}
 else {check(notify_pending,"notification post unlock");notify_pending=0;++notify_post;backend_executable=status>=0;}
}
void *ptr_BTCpuNotifyMemoryProtect=(void*)notify;
Status NtAllocateVirtualMemory(Handle process,void **p,uintptr_t zero,size_t *bytes,uint32_t kind,uint32_t protection) {
 (void)process;(void)zero;(void)kind;(void)protection;
 check(*p==(void*)0x60000000 && *bytes==4096,"exact trampoline allocation");return 0;
}
Status RtlQueryEnvironmentVariable_U(void *environment,Unicode *key,Unicode *value) {
 (void)environment;(void)key;value->buffer[0]='1';value->length=2;return 0;
}
void RtlAcquireSRWLockExclusive(void *p){(void)p;set_teb();}
void RtlReleaseSRWLockExclusive(void *p){(void)p;set_teb();}
void *RtlGetCurrentPeb(void){return 0;}
Status RtlWow64GetThreadContext(Handle thread,WowContext *context){(void)thread;*context=fixture;set_teb();return 0;}
Status RtlWow64SetThreadContext(Handle thread,WowContext *context){(void)thread;fixture=*context;++set_calls;return 0;}
Status NtQueryVirtualMemory(Handle process,void *address,uint32_t kind,void *output,size_t size,size_t *returned){
 (void)process;(void)kind;(void)size;(void)returned;MemoryInfo *m=output;
 *m=(MemoryInfo){.base=(void*)((uintptr_t)address&~4095ULL),.size=4096,.state=0x1000,.protect=0x40};return 0;
}
Status NtProtectVirtualMemory(Handle process,void **address,size_t *size,uint32_t protection,uint32_t *old){(void)process;(void)address;(void)size;*old=0x40;
 if(protection==0x20) {check(notify_pending,"FEX pre notification before native protect");if(protect_fail)return (Status)0xc0000001;}
 return 0;}
Status NtFlushInstructionCache(Handle process,void *address,size_t size){(void)process;(void)address;(void)size;return 0;}
Status NtWriteFile(Handle a,Handle b,void*c,void*d,IoStatus*e,const void*f,uint32_t g,void*h,void*i){(void)a;(void)b;(void)c;(void)d;(void)e;(void)f;(void)g;(void)h;(void)i;return 0;}
Status NtTerminateProcess(Handle process,Status code){(void)process;exit((int)code);}
static Status dispatch(uint64_t handle,uint32_t call,void *pointer){
 (void)handle;(void)call;++dispatch_calls;WineUnixProbeArgs *p=pointer;WowContext *c=(void*)(uintptr_t)p->context;
 c->eip=yield_mode?0x70000000:0x01200000;c->esp+=yield_mode?0:4;
 p->magic=WINE_UNIX_PROBE_MAGIC;p->yielded=yield_mode;return 0;
}
static void reset(uint32_t current){
 memset(&fixture,0,sizeof(fixture));fixture.flags=0x1002f;fixture.eip=current;
 fixture.esp=0x31000800;fixture.eflags=0x202;fixture.extended[0]=0x7f;fixture.extended[1]=3;
 uint32_t mxcsr=0x1f80;memcpy(fixture.extended+24,&mxcsr,4);
 uint32_t args[]={0x01200000,64,0x30000000};memcpy((void*)(uintptr_t)fixture.esp,args,sizeof(args));
 memset((void*)0x01200000,0x90,4096);memset((void*)0x30000000,0,4096);
 memset(traps,0,sizeof(traps));memset(trap_hash,0,sizeof(trap_hash));trap_count=1;
 traps[0]=(Trap){.pc=current,.original=0x55,.active=1};trap_hash[trap_hash_slot(current)]=1;
 native_calls=1000;
 mgr_aot_hot_dsp_diagnostics=(HotDspDiagnostics){.abi=1,.enabled=1,.armed=1,.trampoline=0x60000000};
 dispatch_calls=set_calls=flush_calls=0;yield_mode=0;
}
static void invoke(uint32_t current){Record record={.code=0x80000003,.address=(void*)(uintptr_t)current};ExceptionPointers e={&record,0};check(game_exception(&e)==-1,"handled context");}
int main(void){
 for(uint32_t p=0x30000000;p<=0x31000000;p+=0x01000000)
  check(mmap((void*)(uintptr_t)p,4096,3,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0)==(void*)(uintptr_t)p,"guest buffers");
 check(mmap((void*)0x01200000,4096,7,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0)==(void*)0x01200000,"caller code");
 image_base=0x400000;image_size=0x2200000;unix_handle=1;unix_dispatch=dispatch;
 reset(MGR_HOT_DSP_PC);invoke(MGR_HOT_DSP_PC);
 check(dispatch_calls==1 && set_calls==1 && fixture.eip==0x01200000,"DSP return to FEX");
 check(trap_count==1 && !flush_calls && *(uint8_t*)0x01200000==0x90,"DSP must not seed caller");
 check(mgr_aot_hot_dsp_diagnostics.entries==1 && mgr_aot_hot_dsp_diagnostics.native_hits==1,"DSP counters");
 reset(MGR_HOT_DSP_PC);yield_mode=1;invoke(MGR_HOT_DSP_PC);
 check(dispatch_calls==1 && fixture.eip==0x70000000 && trap_count==1 && !flush_calls,"DSP yield must not seed continuation");
 reset(MGR_HOT_DSP_PC);fixture.extended[25]|=0x80;invoke(MGR_HOT_DSP_PC);
 check(!dispatch_calls && fixture.eip==0x60000000 && traps[0].active && trap_count==1,"unsupported FTZ real FEX trampoline");
 check(mgr_aot_hot_dsp_diagnostics.fallback_calls==1 && !mgr_aot_hot_dsp_diagnostics.native_hits,"decline counters");
 reset(0x0141d080);invoke(0x0141d080);
 check(dispatch_calls==1 && trap_count==2 && flush_calls==1 && *(uint8_t*)0x01200000==0xcc,"ordinary continuation behavior");
 check(mmap((void*)0x60000000,4096,3,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0)==(void*)0x60000000,"trampoline fixture");
 check(mmap((void*)0x0141a000,8192,7,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0)==(void*)0x0141a000,"hot code fixture");
 for(unsigned attempt=0;attempt<2;++attempt) {
  memcpy((void*)(uintptr_t)MGR_HOT_DSP_PC,fixture_prologue,MGR_HOT_DSP_PROLOGUE);
  memset(traps,0,sizeof(traps));memset(trap_hash,0,sizeof(trap_hash));trap_count=0;
  mgr_aot_hot_dsp_diagnostics=(HotDspDiagnostics){.abi=1};
  notify_pending=notify_pre=notify_post=backend_executable=0;protect_fail=attempt;
  arm_hot_dsp();
  check(notify_pre==1 && notify_post==1 && !notify_pending,"balanced pre/post on success and failure");
  check(backend_executable==!attempt,"backend executable interval publication");
  check(mgr_aot_hot_dsp_diagnostics.armed==!attempt,"only arm executable trampoline");
 }
 puts("Actual VEH: DSP return/yield/FTZ fallback/counters/narrow caller activation and FEX executable registration passed");return 0;
}
