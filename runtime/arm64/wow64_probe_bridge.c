/* Synthetic-only Remill/Wine CPU boundary probe. Not a production CPU backend. */
#include <stdint.h>
#include <stddef.h>
#include "config.h"

typedef int32_t Status;
typedef void *Handle;
typedef struct { uint16_t length, maximum; uint16_t *buffer; } Unicode;
typedef struct { uint16_t length, maximum; char *buffer; } Ansi;
typedef struct { uintptr_t status, information; } IoStatus;
typedef struct {
 uint32_t code, flags; void *record, *address; uint32_t count;
 uintptr_t information[15];
} ExceptionRecord;
typedef struct { ExceptionRecord *record; void *context; } ExceptionPointers;
typedef struct {
 uint32_t flags, debug[6]; uint8_t fp[112];
 uint32_t gs,fs,es,ds,edi,esi,ebx,edx,ecx,eax,ebp,eip,cs,eflags,esp,ss;
 uint8_t extended[512];
} WowContext;
_Static_assert(offsetof(WowContext,eax)==0xb0,"WOW64 EAX ABI");
_Static_assert(offsetof(WowContext,eip)==0xb8,"WOW64 EIP ABI");
_Static_assert(sizeof(WowContext)==716,"WOW64 context ABI");
#define IMPORT __declspec(dllimport)
IMPORT Status LdrLoadDll(uint16_t*,uint32_t,Unicode*,Handle*);
IMPORT Status LdrGetProcedureAddress(Handle,Ansi*,uint32_t,void**);
IMPORT void *RtlGetCurrentPeb(void);
IMPORT void *RtlAddVectoredExceptionHandler(uint32_t,void*);
IMPORT Status RtlWow64GetThreadContext(Handle,WowContext*);
IMPORT Status RtlWow64SetThreadContext(Handle,WowContext*);
IMPORT Status NtAllocateVirtualMemory(Handle,void**,uintptr_t,size_t*,uint32_t,uint32_t);
IMPORT Status NtFreeVirtualMemory(Handle,void**,size_t*,uint32_t);
IMPORT Status NtProtectVirtualMemory(Handle,void**,size_t*,uint32_t,uint32_t*);
IMPORT Status NtFlushInstructionCache(Handle,void*,size_t);
IMPORT Status NtWriteFile(Handle,Handle,void*,void*,IoStatus*,const void*,uint32_t,void*,void*);
#include "forward_bind.h"
#define PROCESS ((Handle)(intptr_t)-1)
#define THREAD ((Handle)(intptr_t)-2)

extern void *LIFTED_NAME(void*,uint32_t,void*);
extern void *LIFTED_IMPORT_NAME(void*,uint32_t,void*);
extern void *LIFTED_CONTINUATION_NAME(void*,uint32_t,void*);
extern int probe_setjmp(void*) __attribute__((returns_twice));
extern void probe_longjmp(void*,int) __attribute__((noreturn));
typedef struct {
 __declspec(align(16)) uint64_t jump[24];
 volatile uint32_t yielded;
} YieldFrame;
static uint32_t entry, import_entry, continuation, hits_address, yields_address;

static void log_text(const char *message) {
 uint8_t *peb=RtlGetCurrentPeb();
 uint8_t *parameters=*(uint8_t**)(peb+0x20);
 Handle error=*(Handle*)(parameters+0x30);
 IoStatus io; uint32_t size=0;
 while(message[size]) ++size;
 NtWriteFile(error,0,0,0,&io,message,size,0,0);
}

static uint32_t get32(const void *pointer) {
 const uint8_t *p=pointer;
 return p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
}
static void put32(void *pointer,uint32_t value) {
 uint8_t *p=pointer;
 p[0]=(uint8_t)value; p[1]=(uint8_t)(value>>8);
 p[2]=(uint8_t)(value>>16); p[3]=(uint8_t)(value>>24);
}

/* These intrinsics access the host-owned low32 Wine mappings directly. */
uint32_t __remill_read_memory_32(void *memory,uint32_t address) {
 (void)memory; return get32((void*)(uintptr_t)address);
}
void *__remill_write_memory_32(void *memory,uint32_t address,uint32_t value) {
 put32((void*)(uintptr_t)address,value); return memory;
}
void *__remill_function_return(void *state,uint32_t pc,void *memory) {
 (void)state; (void)pc; return memory;
}
static void *yield_to_fex(void *state,uint32_t pc,void *memory) {
 YieldFrame *frame=memory;
 put32((uint8_t*)state+REG_EIP,pc);
 frame->yielded=1;
 probe_longjmp(frame->jump,1);
}
void *__remill_function_call(void *state,uint32_t pc,void *memory) {
 return yield_to_fex(state,pc,memory);
}
void *__remill_jump(void *state,uint32_t pc,void *memory) {
 return yield_to_fex(state,pc,memory);
}
void *__mgr_dispatch(void *state,uint32_t pc,void *memory) {
 return yield_to_fex(state,pc,memory);
}
#define FLAG(name) _Bool __remill_flag_computation_##name(_Bool result,...) { return result; }
FLAG(carry) FLAG(overflow) FLAG(sign) FLAG(zero)

static const uint32_t register_offsets[9]={REG_EAX,REG_EBX,REG_ECX,REG_EDX,REG_ESI,REG_EDI,REG_ESP,REG_EBP,REG_EIP};
static const uint32_t flag_offsets[7]={REG_CF,REG_PF,REG_AF,REG_ZF,REG_SF,REG_DF,REG_OF};
static const uint32_t flag_bits[7]={0,2,4,6,7,10,11};

static int32_t probe_exception(ExceptionPointers *exception) {
 if(exception->record->code!=0x80000003 || !entry) return 0;
 const uintptr_t address=(uintptr_t)exception->record->address;
 uint32_t current=0;
 const uint32_t roots[3]={entry,import_entry,continuation};
 for(unsigned i=0;i<3;++i) if(address==roots[i]) current=roots[i];
 if(!current) return 0;
 WowContext context;
 context.flags=0x10007;
 if(RtlWow64GetThreadContext(THREAD,&context)<0) { log_text("AOT probe: get context failed\n"); return 0; }
 if(context.eip!=current && context.eip!=current+1) { log_text("AOT probe: unexpected EIP\n"); return 0; }
 uint8_t *state=0; size_t allocation=3504;
 if(NtAllocateVirtualMemory(PROCESS,(void**)&state,0,&allocation,0x3000,4)<0) return 0;
 uint32_t registers[9]={context.eax,context.ebx,context.ecx,context.edx,context.esi,context.edi,context.esp,context.ebp,current};
 for(unsigned i=0;i<9;++i) put32(state+register_offsets[i],registers[i]);
 for(unsigned i=0;i<7;++i) state[flag_offsets[i]]=(uint8_t)((context.eflags>>flag_bits[i])&1);
 /* Candidate uses flat DS/SS, integer registers and flags only. */
 YieldFrame frame;
 frame.yielded=0;
 if(!probe_setjmp(frame.jump)) {
  if(current==entry) LIFTED_NAME(state,current,&frame);
  else if(current==import_entry) LIFTED_IMPORT_NAME(state,current,&frame);
  else LIFTED_CONTINUATION_NAME(state,current,&frame);
 }
 for(unsigned i=0;i<9;++i) registers[i]=get32(state+register_offsets[i]);
 context.eax=registers[0]; context.ebx=registers[1]; context.ecx=registers[2]; context.edx=registers[3];
 context.esi=registers[4]; context.edi=registers[5]; context.esp=registers[6]; context.ebp=registers[7]; context.eip=registers[8];
 for(unsigned i=0;i<7;++i) context.eflags=(context.eflags&~(1u<<flag_bits[i])) | ((uint32_t)(state[flag_offsets[i]]!=0)<<flag_bits[i]);
 size_t release=0; NtFreeVirtualMemory(PROCESS,(void**)&state,&release,0x8000);
 if(RtlWow64SetThreadContext(THREAD,&context)<0) { log_text("AOT probe: set context failed\n"); return 0; }
 ++*(volatile uint32_t*)(uintptr_t)hits_address;
 if(frame.yielded) {
  ++*(volatile uint32_t*)(uintptr_t)yields_address;
  log_text("AOT probe: actual Remill ARM64 trace yielded to FEX\n");
 } else {
  log_text("AOT probe: actual Remill ARM64 trace returned\n");
 }
 return -1;
}

static uint32_t find_export(uint8_t *image,const char *wanted) {
 if(image[0]!='M' || image[1]!='Z') return 0;
 uint32_t nt=get32(image+0x3c);
 if(get32(image+nt)!=0x4550 || image[nt+24]!=0x0b || image[nt+25]!=1) return 0;
 uint32_t rva=get32(image+nt+24+96);
 if(!rva) return 0;
 uint8_t *directory=image+rva;
 uint32_t count=get32(directory+24);
 uint32_t *functions=(uint32_t*)(image+get32(directory+28));
 uint32_t *names=(uint32_t*)(image+get32(directory+32));
 uint16_t *ordinals=(uint16_t*)(image+get32(directory+36));
 for(uint32_t i=0;i<count;++i) {
  const char *name=(char*)image+names[i]; unsigned j=0;
  while(name[j] && name[j]==wanted[j]) ++j;
  if(!name[j] && !wanted[j]) return (uint32_t)(uintptr_t)(image+functions[ordinals[i]]);
 }
 return 0;
}

void BTCpuProcessInit(void) {
 static uint16_t backend_name[]={'l','i','b','w','o','w','6','4','f','e','x','.','d','l','l',0};
 Unicode name={30,32,backend_name}; Handle backend=0;
 if(LdrLoadDll(0,0,&name,&backend)<0) { log_text("AOT probe: backend load failed\n"); return; }
 char init_name[]="BTCpuProcessInit"; Ansi procedure={15,16,init_name};
 void (*initialize)(void)=0;
 if(LdrGetProcedureAddress(backend,&procedure,0,(void**)&initialize)<0) { log_text("AOT probe: backend export failed\n"); return; }
 if(!bind_backend(backend)) { log_text("AOT probe: backend binding failed\n"); return; }
 initialize();
 uint8_t *peb=RtlGetCurrentPeb(); uint8_t *image=*(uint8_t**)(peb+0x10);
 entry=find_export(image,"aot_candidate"); hits_address=find_export(image,"native_hits");
 import_entry=find_export(image,"aot_import_candidate"); yields_address=find_export(image,"native_yields");
 continuation=CONTINUATION_VA;
 if(!entry || !hits_address || !import_entry || !yields_address) { entry=0; return; }
 if(entry!=CANDIDATE_VA || hits_address!=HITS_VA || import_entry!=IMPORT_VA || yields_address!=YIELDS_VA) { entry=0; log_text("AOT probe: guest image rebased; refusing fixed-VA trace\n"); return; }
 if(!RtlAddVectoredExceptionHandler(1,(void*)probe_exception)) { entry=0; return; }
 const uint32_t roots[3]={entry,import_entry,continuation};
 for(unsigned i=0;i<3;++i) {
  void *page=(void*)(uintptr_t)roots[i]; size_t size=1; uint32_t old=0;
  if(NtProtectVirtualMemory(PROCESS,&page,&size,0x40,&old)<0) { entry=0; return; }
  *(volatile uint8_t*)(uintptr_t)roots[i]=0xcc;
  NtFlushInstructionCache(PROCESS,(void*)(uintptr_t)roots[i],1);
  NtProtectVirtualMemory(PROCESS,&page,&size,old,&old);
 }
 log_text("AOT probe: wrapper initialized and synthetic entry trapped\n");
}

int DllMain(void *module,uint32_t reason,void *reserved) {
 (void)module; (void)reason; (void)reserved; return 1;
}
