/* Experimental game AOT transport. Wine/FEX owns APIs, threads and exceptions. */
#include <stdint.h>
#include <stddef.h>
#include "wine_unix_probe.h"
#include "hot_dsp_gate.h"
typedef int32_t Status;
typedef void *Handle;
typedef struct { uint16_t length,maximum; uint16_t *buffer; } Unicode;
typedef struct { uint16_t length,maximum; char *buffer; } Ansi;
typedef struct { uintptr_t status,information; } IoStatus;
typedef struct { uint32_t code,flags; void *record,*address; uint32_t count; uintptr_t info[15]; } Record;
typedef struct { Record *record; void *context; } ExceptionPointers;
typedef struct {
 uint32_t flags,debug[6]; uint8_t fp[112];
 uint32_t gs,fs,es,ds,edi,esi,ebx,edx,ecx,eax,ebp,eip,cs,eflags,esp,ss;
 uint8_t extended[512];
} WowContext;
_Static_assert(sizeof(WowContext)==716,"WOW64 ABI");
#define IMPORT __declspec(dllimport)
IMPORT Status LdrLoadDll(uint16_t*,uint32_t,Unicode*,Handle*);
IMPORT Status LdrGetProcedureAddress(Handle,Ansi*,uint32_t,void**);
IMPORT void *RtlGetCurrentPeb(void);
IMPORT void *RtlAddVectoredExceptionHandler(uint32_t,void*);
IMPORT Status RtlWow64GetThreadContext(Handle,WowContext*);
IMPORT Status RtlWow64SetThreadContext(Handle,WowContext*);
IMPORT Status NtProtectVirtualMemory(Handle,void**,size_t*,uint32_t,uint32_t*);
IMPORT Status NtFlushInstructionCache(Handle,void*,size_t);
IMPORT Status NtQueryVirtualMemory(Handle,void*,uint32_t,void*,size_t,size_t*);
IMPORT Status NtWriteFile(Handle,Handle,void*,void*,IoStatus*,const void*,uint32_t,void*,void*);
IMPORT void RtlAcquireSRWLockExclusive(void*);
IMPORT void RtlReleaseSRWLockExclusive(void*);
IMPORT Status NtTerminateProcess(Handle,Status);
IMPORT Status NtAllocateVirtualMemory(Handle,void**,uintptr_t,size_t*,uint32_t,uint32_t);
IMPORT Status RtlQueryEnvironmentVariable_U(void*,Unicode*,Unicode*);
static void log_event(const char *,uint32_t);
#include "forward_bind.h"
#define PROCESS ((Handle)(intptr_t)-1)
#define THREAD ((Handle)(intptr_t)-2)
typedef struct { void *base,*allocation; uint32_t allocation_protect; uint16_t partition; size_t size; uint32_t state,protect,type; } MemoryInfo;
typedef struct { uint32_t pc; uint8_t original,active; } Trap;
static Trap traps[65536];
static unsigned trap_count;
/* Stable indices survive disabling traps. Zero means unused, not inactive. */
#define TRAP_HASH_CAPACITY 131072u
static uint32_t trap_hash[TRAP_HASH_CAPACITY];
static unsigned trap_hash_slot(uint32_t pc) {
 uint32_t hash=pc;
 hash^=hash>>16; hash*=0x7feb352du;
 hash^=hash>>15; hash*=0x846ca68bu; hash^=hash>>16;
 unsigned slot=hash&(TRAP_HASH_CAPACITY-1);
 for(unsigned probes=0;probes<TRAP_HASH_CAPACITY;++probes) {
  uint32_t entry=trap_hash[slot];
  if(!entry || traps[entry-1].pc==pc) return slot;
  slot=(slot+1)&(TRAP_HASH_CAPACITY-1);
 }
 return TRAP_HASH_CAPACITY;
}
static uintptr_t lock;
static uint32_t image_base,image_size;
static uint64_t unix_handle;
static Status (*unix_dispatch)(uint64_t,uint32_t,void*);
/* Exported native data permits inspecting initialization even if redirected
 * Win32 standard handles are not usable during early WOW64 process startup. */
typedef struct {
 uint32_t abi,stage,last_status,image_base,entry_rva,image_size,trap_count,reserved;
 uint64_t image_address,native_calls,native_yields,native_fallbacks;
} BridgeDiagnostics;
__declspec(dllexport) BridgeDiagnostics mgr_aot_bridge_diagnostics={1,0,0,0,0,0,0,0,0,0,0,0};
typedef struct {
 uint32_t abi,enabled,armed,last_status;
 uint64_t entries,native_hits,fallback_calls,failures,trampoline;
} HotDspDiagnostics;
__declspec(dllexport) HotDspDiagnostics mgr_aot_hot_dsp_diagnostics={1,0,0,0,0,0,0,0,0};
#define native_calls mgr_aot_bridge_diagnostics.native_calls
#define native_yields mgr_aot_bridge_diagnostics.native_yields
#define native_fallbacks mgr_aot_bridge_diagnostics.native_fallbacks
static uint64_t increment(uint64_t *counter) {
 RtlAcquireSRWLockExclusive(&lock);
 uint64_t result=++*counter;
 RtlReleaseSRWLockExclusive(&lock);
 return result;
}

static void log_event(const char *message,uint32_t value) {
 uint8_t *peb=(uint8_t*)RtlGetCurrentPeb();
 if(!peb) return;
 uint8_t *parameters=*(uint8_t**)(peb+0x20);
 if(!parameters) return;
 /* Native RTL_USER_PROCESS_PARAMETERS64: hStdOutput +28, hStdError +30.
  * One write avoids interleaving message and value from different threads. */
 char text[256];
 uint32_t size=0; while(message[size] && size<sizeof(text)-12) { text[size]=message[size]; ++size; }
 text[size++]='0';text[size++]='x';
 for(unsigned i=0;i<8;++i) text[size++]="0123456789abcdef"[(value>>(28-i*4))&15];
 text[size++]='\n';
 Handle error=*(Handle*)(parameters+0x30); IoStatus io;
 Status status=(Status)0xc0000008;
 if(error && error!=(Handle)(intptr_t)-1) status=NtWriteFile(error,0,0,0,&io,text,size,0,0);
 if(status<0) {
  Handle output=*(Handle*)(parameters+0x28);
  if(output && output!=error && output!=(Handle)(intptr_t)-1) NtWriteFile(output,0,0,0,&io,text,size,0,0);
 }
}
static uint32_t get32(const void *pointer) {
 const uint8_t *p=pointer; return p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;
}
static int executable(uint32_t pc) {
 if(pc<image_base || (uint64_t)pc>= (uint64_t)image_base+image_size) return 0;
 MemoryInfo info;
 if(NtQueryVirtualMemory(PROCESS,(void*)(uintptr_t)pc,0,&info,sizeof(info),0)<0) return 0;
 return info.state==0x1000 && (info.protect&0xf0) && !(info.protect&0x100);
}
static int readable(uint32_t pc) {
 MemoryInfo info;
 if(pc>0xfffffffb || NtQueryVirtualMemory(PROCESS,(void*)(uintptr_t)pc,0,&info,sizeof(info),0)<0) return 0;
 return info.state==0x1000 && !(info.protect&0x101) &&
        (uint64_t)pc+4 <= (uintptr_t)info.base+info.size;
}
static int change_byte(uint32_t pc,uint8_t value) {
 void *page=(void*)(uintptr_t)pc; size_t bytes=1; uint32_t old=0;
 if(NtProtectVirtualMemory(PROCESS,&page,&bytes,0x40,&old)<0) return 0;
 *(volatile uint8_t*)(uintptr_t)pc=value;
 NtFlushInstructionCache(PROCESS,(void*)(uintptr_t)pc,1);
 Status status=NtProtectVirtualMemory(PROCESS,&page,&bytes,old,&old);
 ((void (*)(const void*,size_t))ptr_BTCpuFlushInstructionCache2)((void*)(uintptr_t)pc,1);
 return status>=0;
}
static int arm_trap(uint32_t pc) {
 if(!executable(pc)) return 0;
 RtlAcquireSRWLockExclusive(&lock);
 unsigned slot=trap_hash_slot(pc);
 if(slot<TRAP_HASH_CAPACITY && trap_hash[slot]) {
  int active=traps[trap_hash[slot]-1].active; RtlReleaseSRWLockExclusive(&lock); return active;
 }
 if(trap_count==65536 || slot==TRAP_HASH_CAPACITY || *(uint8_t*)(uintptr_t)pc==0xcc) { RtlReleaseSRWLockExclusive(&lock); return 0; }
 Trap *trap=&traps[trap_count++]; trap->pc=pc; trap->original=*(uint8_t*)(uintptr_t)pc;
 mgr_aot_bridge_diagnostics.trap_count=trap_count;
 trap_hash[slot]=trap_count;
 trap->active=change_byte(pc,0xcc);
 int result=trap->active; RtlReleaseSRWLockExclusive(&lock); return result;
}
static int find_trap(uint32_t pc) {
 int result=-1;
 RtlAcquireSRWLockExclusive(&lock);
 unsigned slot=trap_hash_slot(pc);
 if(slot<TRAP_HASH_CAPACITY && trap_hash[slot]) result=(int)trap_hash[slot]-1;
 RtlReleaseSRWLockExclusive(&lock); return result;
}
static void disable_trap(unsigned index) {
 RtlAcquireSRWLockExclusive(&lock);
 if(traps[index].active) {
  if(!change_byte(traps[index].pc,traps[index].original)) {
   log_event("[MGR AOT] cannot restore trapped code ",traps[index].pc);
   NtTerminateProcess(PROCESS,(Status)0xc0000001);
  }
  traps[index].active=0;
 }
 RtlReleaseSRWLockExclusive(&lock);
}
static int writable_span(uint32_t address,uint32_t bytes) {
 MemoryInfo info;
 if(!bytes || (uint64_t)address+bytes>UINT32_MAX ||
    NtQueryVirtualMemory(PROCESS,(void*)(uintptr_t)address,0,&info,sizeof(info),0)<0) return 0;
 return info.state==0x1000 && !(info.protect&0x101) && (info.protect&0xcc) &&
        (uint64_t)address+bytes<=(uintptr_t)info.base+info.size;
}
static int hot_dsp_eligible(const WowContext *context) {
 if(!readable(context->esp) || context->esp>0xfffffff3u || !readable(context->esp+8)) return 0;
 uint32_t length=get32((void*)(uintptr_t)(context->esp+4));
 uint32_t buffer=get32((void*)(uintptr_t)(context->esp+8));
 uint16_t control=(uint16_t)get32(context->extended);
 uint16_t status=(uint16_t)(get32(context->extended)>>16);
 uint32_t mxcsr=get32(context->extended+24);
 if((get32(context->extended+12)&0xffff) || (get32(context->extended+20)&0xffff)) return 0;
 if(!mgr_hot_dsp_context_eligible(length,buffer,context->esp,context->eflags,
                                  control,status,context->extended[4],mxcsr) ||
    !writable_span(context->esp-44,56) || !writable_span(buffer,length*4)) return 0;
 // Exceptional inputs are left to the original FEX route. The validated
 // arithmetic corpus covers finite normal/zero audio samples.
 const uint32_t *samples=(const uint32_t*)(uintptr_t)buffer;
 for(uint32_t i=0;i<length;++i) {
  uint32_t magnitude=samples[i]&0x7fffffffu;
  if(magnitude && (magnitude<0x21800000u || magnitude>0x5d800000u)) return 0;
 }
 return 1;
}
static void arm_hot_dsp(void) {
 uint16_t key_text[]={'M','G','R','_','A','O','T','_','H','O','T','_','D','S','P',0};
 uint16_t value_text[2]={0,0};
 Unicode key={sizeof(key_text)-2,sizeof(key_text),key_text};
 Unicode value={0,sizeof(value_text),value_text};
 if(RtlQueryEnvironmentVariable_U(0,&key,&value)<0 || value.length!=2 || value_text[0]!='1') return;
 mgr_aot_hot_dsp_diagnostics.enabled=1;
 if(!executable(MGR_HOT_DSP_PC)) return;
 const uint8_t *original=(const uint8_t*)(uintptr_t)MGR_HOT_DSP_PC;
 uint64_t fingerprint=UINT64_C(1469598103934665603);
 for(unsigned i=0;i<MGR_HOT_DSP_PROLOGUE;++i) {fingerprint^=original[i];fingerprint*=UINT64_C(1099511628211);}
 if(fingerprint!=MGR_HOT_DSP_PROLOGUE_FNV) {
  mgr_aot_hot_dsp_diagnostics.last_status=0xc00000bbu;
  log_event("[MGR CPU DSP] unsupported original prologue ",MGR_HOT_DSP_PC);return;
 }
 void *page=0;size_t bytes=4096;Status status=(Status)0xc0000018;
 // Exact free-address requests never replace existing guest/native mappings.
 for(unsigned i=0;i<64 && status<0;++i) {
  page=(void*)(uintptr_t)(0x60000000u+i*0x10000u);bytes=4096;
  status=NtAllocateVirtualMemory(PROCESS,&page,0,&bytes,0x3000,4);
 }
 mgr_aot_hot_dsp_diagnostics.last_status=(uint32_t)status;
 if(status<0 || (uintptr_t)page>UINT32_MAX-32) return;
 uint8_t *copy=page;
 for(unsigned i=0;i<MGR_HOT_DSP_PROLOGUE;++i) copy[i]=original[i];
 copy[MGR_HOT_DSP_PROLOGUE]=0xe9;
 uint32_t relative=MGR_HOT_DSP_PC+MGR_HOT_DSP_PROLOGUE-
                   ((uint32_t)(uintptr_t)page+MGR_HOT_DSP_PROLOGUE+5);
 for(unsigned i=0;i<4;++i) copy[MGR_HOT_DSP_PROLOGUE+1+i]=(uint8_t)(relative>>(8*i));
 uint32_t old;void *protection_page=page;size_t protection_bytes=bytes;
 // This allocation is made by native Wine, outside the guest syscall path.
 // FEX also tracks executable intervals: flushing its JIT cache alone does
 // not register a new executable page. Match Wine's pre/post notification
 // contract (the pre-call locks FEX, the post-call publishes and unlocks).
 void (*notify_protect)(void*,size_t,uint32_t,int,Status)=
  (void (*)(void*,size_t,uint32_t,int,Status))ptr_BTCpuNotifyMemoryProtect;
 notify_protect(page,bytes,0x20,0,0);
 status=NtProtectVirtualMemory(PROCESS,&protection_page,&protection_bytes,0x20,&old);
 notify_protect(page,bytes,0x20,1,status);
 mgr_aot_hot_dsp_diagnostics.last_status=(uint32_t)status;
 if(status<0) return;
 NtFlushInstructionCache(PROCESS,page,MGR_HOT_DSP_PROLOGUE+5);
 if(ptr_BTCpuFlushInstructionCache2)
  ((void (*)(const void*,size_t))ptr_BTCpuFlushInstructionCache2)(page,MGR_HOT_DSP_PROLOGUE+5);
 mgr_aot_hot_dsp_diagnostics.trampoline=(uint64_t)(uintptr_t)page;
 if(arm_trap(MGR_HOT_DSP_PC)) {
  mgr_aot_hot_dsp_diagnostics.armed=1;
  log_event("[MGR CPU DSP] opt-in hot entry armed ",MGR_HOT_DSP_PC);
 } else {
  mgr_aot_hot_dsp_diagnostics.last_status=0xc0000001u;
  log_event("[MGR CPU DSP] hot entry activation failed ",MGR_HOT_DSP_PC);
 }
}
static int32_t game_exception(ExceptionPointers *exception) {
 if(exception->record->code==0xc0000005 || exception->record->code==0xc00000fd) {
  WowContext fault; fault.flags=0x1002f;
  if(RtlWow64GetThreadContext(THREAD,&fault)>=0) {
   log_event("[MGR fault] exception ",exception->record->code);
   log_event("[MGR fault] EIP ",fault.eip);
   log_event("[MGR fault] ESP ",fault.esp);
   log_event("[MGR fault] EBP ",fault.ebp);
   uintptr_t fault_teb64; __asm__("mov %0, x18" : "=r"(fault_teb64));
   uint32_t fault_teb32=(uint32_t)(fault_teb64+*(int32_t*)(fault_teb64+0x180c));
   // Offsets are the installed Wine winternl.h TEB32.ProcessEnvironmentBlock
   // (0x30), PEB32.FastPebLock (0x1c), and PEB32.LoaderLock (0xa0).
   if(fault_teb32<=0xffffffcfu && readable(fault_teb32+0x30)) {
    uint32_t peb32=get32((void*)(uintptr_t)(fault_teb32+0x30));
    log_event("[MGR fault] TEB32 ",fault_teb32);
    log_event("[MGR fault] PEB32 ",peb32);
    if(peb32 && peb32<=0xffffff5fu) {
     if(readable(peb32+0x1c)) log_event("[MGR fault] PEB32 FastPebLock ",get32((void*)(uintptr_t)(peb32+0x1c)));
     if(readable(peb32+0xa0)) log_event("[MGR fault] PEB32 LoaderLock ",get32((void*)(uintptr_t)(peb32+0xa0)));
    }
   }
   for(unsigned i=0;i<16;++i) {
    uint64_t address=(uint64_t)fault.esp+4*i;
    if(address>0xffffffffu || !readable((uint32_t)address)) break;
    log_event("[MGR fault] stack address ",(uint32_t)address);
    log_event("[MGR fault] stack value ",get32((void*)(uintptr_t)address));
   }
   uint32_t frame=fault.ebp;
   for(unsigned i=0;i<8;++i) {
    if(frame>0xfffffff7u || !readable(frame) || !readable(frame+4)) break;
    uint32_t next=get32((void*)(uintptr_t)frame);
    log_event("[MGR fault] frame address ",frame);
    log_event("[MGR fault] frame return ",get32((void*)(uintptr_t)(frame+4)));
    if(next<=frame) break;
    frame=next;
   }
  }
  // Observation only: preserve the original exception and Wine's handlers.
  return 0;
 }
 if(exception->record->code!=0x80000003 || !unix_handle) return 0;
 uintptr_t address=(uintptr_t)exception->record->address;
 if(address>0xffffffffu) return 0;
 int index=find_trap((uint32_t)address); if(index<0) return 0;
 WowContext context; context.flags=0x1002f;
 if(RtlWow64GetThreadContext(THREAD,&context)<0) return 0;
 uint32_t current=traps[index].pc;
 if(context.eip!=current && context.eip!=current+1) return 0;
 context.eip=current;
 int active;
 RtlAcquireSRWLockExclusive(&lock); active=traps[index].active; RtlReleaseSRWLockExclusive(&lock);
 if(!active) { return RtlWow64SetThreadContext(THREAD,&context)>=0 ? -1 : 0; }
 if(current==MGR_HOT_DSP_PC && mgr_aot_hot_dsp_diagnostics.armed) {
  increment(&mgr_aot_hot_dsp_diagnostics.entries);
  if(!hot_dsp_eligible(&context)) {
   increment(&mgr_aot_hot_dsp_diagnostics.fallback_calls);
   context.eip=(uint32_t)mgr_aot_hot_dsp_diagnostics.trampoline;
   return RtlWow64SetThreadContext(THREAD,&context)>=0 ? -1 : 0;
  }
 }
 // Capture the actual entry context before the Unix packet replaces its PC.
 // The counter advances only for successful AOT executions below; unsupported
 // continuation fallbacks therefore do not consume the diagnostic allowance.
 RtlAcquireSRWLockExclusive(&lock);
 int trace_context=native_calls<32;
 RtlReleaseSRWLockExclusive(&lock);
 if(trace_context) {
  log_event("[MGR AOT] incoming PC ",current);
  log_event("[MGR AOT] incoming ESP ",context.esp);
  log_event("[MGR AOT] incoming EBP ",context.ebp);
 }
 uintptr_t teb; __asm__("mov %0, x18" : "=r"(teb));
 WineUnixProbeArgs packet={.version=WINE_UNIX_PROBE_ABI,.pc=current,.teb32=(uint32_t)(teb+*(int32_t*)(teb+0x180c)),.context=(uint64_t)(uintptr_t)&context};
 Status status=unix_dispatch(unix_handle,1,&packet);
 if(status==(Status)0xc00000bb) {
  disable_trap((unsigned)index); increment(&native_fallbacks);
  context.eip=current;
  log_event("[MGR AOT] FEX fallback unknown continuation ",current);
 } else if(status<0 || packet.magic!=WINE_UNIX_PROBE_MAGIC) {
  if(current==MGR_HOT_DSP_PC) increment(&mgr_aot_hot_dsp_diagnostics.failures);
  // The ELF may already have changed guest state/memory: do not replay blindly.
  log_event("[MGR AOT] native execution failed status ",(uint32_t)status);
  return 0;
 } else {
  if(current==MGR_HOT_DSP_PC) increment(&mgr_aot_hot_dsp_diagnostics.native_hits);
  uint64_t calls=increment(&native_calls);
  if(calls<=32 || !(calls&255)) log_event("[MGR AOT] native calls ",(uint32_t)calls);
  if(calls<=32) {
   log_event("[MGR AOT] outgoing PC ",context.eip);
   log_event("[MGR AOT] outgoing ESP ",context.esp);
   log_event("[MGR AOT] outgoing EBP ",context.ebp);
  }
  if(packet.yielded) {
   uint64_t yields=increment(&native_yields);
   if(yields<=32 || !(yields&255)) log_event("[MGR AOT] yielded foreign PC ",context.eip);
   // Only an explicit guest return continuation is trapped, never unknown PC.
   if(current!=MGR_HOT_DSP_PC && readable(context.esp))
    arm_trap(get32((void*)(uintptr_t)context.esp));
  } else if(context.eip==current) {
   log_event("[MGR AOT] native execution made no progress ",current); return 0;
  } else if(current!=MGR_HOT_DSP_PC && executable(context.eip)) {
   // A lifted continuation can finish with RET to another game address without
   // yielding. Trap that explicit destination so the next resume uses AOT when
   // present; unknown roots follow the existing restore-and-FEX fallback path.
   arm_trap(context.eip);
  }
  // The opt-in DSP seed covers exactly one oracle-verified function. Return
  // its saved context to real FEX without activating its caller/continuations.
 }
 return RtlWow64SetThreadContext(THREAD,&context)>=0 ? -1 : 0;
}

void BTCpuProcessInit(void) {
 mgr_aot_bridge_diagnostics.stage=1;
 log_event("[MGR AOT] CPU process initialization entered ",1);
 static uint16_t backend_name[]={'l','i','b','w','o','w','6','4','f','e','x','.','d','l','l',0};
 Unicode name={sizeof(backend_name)-2,sizeof(backend_name),backend_name}; Handle backend=0;
 Status status=LdrLoadDll(0,0,&name,&backend);
 mgr_aot_bridge_diagnostics.last_status=(uint32_t)status;
 if(status<0) { log_event("[MGR AOT] FEX backend load failed ",(uint32_t)status);return; }
 mgr_aot_bridge_diagnostics.stage=2;
 status=bind_backend(backend);
 mgr_aot_bridge_diagnostics.last_status=(uint32_t)status;
 if(status<0) return;
 mgr_aot_bridge_diagnostics.stage=3;
 char init_name[]="BTCpuProcessInit"; Ansi init={sizeof(init_name)-1,sizeof(init_name),init_name}; void (*initialize)(void)=0;
 status=LdrGetProcedureAddress(backend,&init,0,(void**)&initialize);
 mgr_aot_bridge_diagnostics.last_status=(uint32_t)status;
 if(status<0 || !initialize) {log_event("[MGR AOT] FEX initializer resolve failed ",(uint32_t)status);return;}
 mgr_aot_bridge_diagnostics.stage=4;
 initialize();
 mgr_aot_bridge_diagnostics.stage=5;
 log_event("[MGR AOT] FEX initializer returned ",0);
 uint8_t *image=*(uint8_t**)((uint8_t*)RtlGetCurrentPeb()+0x10);
 mgr_aot_bridge_diagnostics.image_address=(uint64_t)(uintptr_t)image;
 if(!image) {mgr_aot_bridge_diagnostics.last_status=0xc0000001u;log_event("[MGR AOT] native PEB image is null ",0);return;}
 uint32_t nt=get32(image+0x3c); image_base=(uint32_t)(uintptr_t)image;
 mgr_aot_bridge_diagnostics.image_base=image_base;
 mgr_aot_bridge_diagnostics.entry_rva=get32(image+nt+24+16);
 log_event("[MGR AOT] native PEB image base ",image_base);
 log_event("[MGR AOT] native PEB image entry RVA ",mgr_aot_bridge_diagnostics.entry_rva);
 if(image_base!=0x400000 || get32(image+nt+24+16)!=0xbdeb47) {
  mgr_aot_bridge_diagnostics.last_status=0xc00000bbu;
  log_event("[MGR AOT] unsupported image base or entry ",image_base); return;
 }
 image_size=get32(image+nt+24+56);
 mgr_aot_bridge_diagnostics.image_size=image_size;
 mgr_aot_bridge_diagnostics.stage=6;
 uint16_t ntdll_name[]={'n','t','d','l','l','.','d','l','l',0}; Unicode ntdll_string={18,20,ntdll_name}; Handle ntdll=0;
 status=LdrLoadDll(0,0,&ntdll_string,&ntdll);
 mgr_aot_bridge_diagnostics.last_status=(uint32_t)status;
 if(status<0) {log_event("[MGR AOT] native ntdll load failed ",(uint32_t)status);return;}
 char symbol[]="__wine_unix_call_dispatcher"; Ansi export_name={sizeof(symbol)-1,sizeof(symbol),symbol}; void *address=0;
 status=LdrGetProcedureAddress(ntdll,&export_name,0,&address);
 mgr_aot_bridge_diagnostics.last_status=(uint32_t)status;
 if(status<0 || !address) {log_event("[MGR AOT] native Unix dispatcher resolve failed ",(uint32_t)status);return;}
 unix_dispatch=*(Status (**)(uint64_t,uint32_t,void*))address;
 if(!unix_dispatch) {mgr_aot_bridge_diagnostics.last_status=0xc0000139u;log_event("[MGR AOT] native Unix dispatcher is null ",0);return;}
 mgr_aot_bridge_diagnostics.stage=7;
 uint16_t library[]={'m','g','r','_','w','i','n','e','_','g','a','m','e','.','d','l','l',0};
 Unicode library_name={sizeof(library)-2,sizeof(library),library}; uint64_t result[2]={0,0};
 status=NtQueryVirtualMemory(PROCESS,&library_name,1002,result,sizeof(result),0);
 mgr_aot_bridge_diagnostics.last_status=(uint32_t)status;
 if(status<0) { log_event("[MGR AOT] Unix catalog load failed ",(uint32_t)status); return; }
 mgr_aot_bridge_diagnostics.stage=8;
 unix_handle=result[1]; WineUnixProbeArgs packet={.version=WINE_UNIX_PROBE_ABI};
 status=unix_dispatch(unix_handle,0,&packet);
 mgr_aot_bridge_diagnostics.last_status=(uint32_t)status;
 if(status<0 || packet.magic!=WINE_UNIX_PROBE_MAGIC) { mgr_aot_bridge_diagnostics.last_status=status<0?(uint32_t)status:0xc0000001u;unix_handle=0; log_event("[MGR AOT] Unix ping failed ",(uint32_t)status); return; }
 mgr_aot_bridge_diagnostics.stage=9;
 if(!RtlAddVectoredExceptionHandler(1,(void*)game_exception)) {
  mgr_aot_bridge_diagnostics.last_status=0xc0000001u;unix_handle=0; log_event("[MGR AOT] native VEH installation failed ",0);return;
 }
 mgr_aot_bridge_diagnostics.stage=10;
 if(!arm_trap(0xfdeb47)) {
  mgr_aot_bridge_diagnostics.last_status=0xc0000001u;unix_handle=0; log_event("[MGR AOT] entry hook failed ",0xfdeb47); return;
 }
 mgr_aot_bridge_diagnostics.stage=11;
 log_event("[MGR AOT] ARM64 ELF CPU bridge armed at original entry ",0xfdeb47);
 arm_hot_dsp();
}
int DllMain(void *module,uint32_t reason,void *reserved) {
 (void)module; (void)reserved;
 if(reason==0 && native_calls) {
  log_event("[MGR AOT] final native calls ",(uint32_t)native_calls);
  log_event("[MGR AOT] final native yields ",(uint32_t)native_yields);
  log_event("[MGR AOT] final FEX fallbacks ",(uint32_t)native_fallbacks);
 }
 return 1;
}
