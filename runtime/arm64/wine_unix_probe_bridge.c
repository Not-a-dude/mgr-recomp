/* Native PE CPU wrapper hosting ELF AOT through Wine's real unixlib bridge. */
#include <stdint.h>
#include <stddef.h>
#include "config.h"
#include "wine_unix_probe.h"

typedef int32_t Status;
typedef void *Handle;
typedef struct { uint16_t length, maximum; uint16_t *buffer; } Unicode;
typedef struct { uint16_t length, maximum; char *buffer; } Ansi;
typedef struct { uintptr_t status, information; } IoStatus;
typedef struct {
 uint32_t code,flags; void *record,*address; uint32_t count;
 uintptr_t information[15];
} ExceptionRecord;
typedef struct { ExceptionRecord *record; void *context; } ExceptionPointers;
typedef struct {
 uint32_t flags,debug[6]; uint8_t fp[112];
 uint32_t gs,fs,es,ds,edi,esi,ebx,edx,ecx,eax,ebp,eip,cs,eflags,esp,ss;
 uint8_t extended[512];
} WowContext;
_Static_assert(sizeof(WowContext)==716,"WOW64 context ABI");
_Static_assert(sizeof(WineUnixProbeArgs)==32,"Unix call packet ABI");
#define IMPORT __declspec(dllimport)
IMPORT Status LdrLoadDll(uint16_t*,uint32_t,Unicode*,Handle*);
IMPORT Status LdrGetProcedureAddress(Handle,Ansi*,uint32_t,void**);
IMPORT void *RtlGetCurrentPeb(void);
IMPORT void *RtlAddVectoredExceptionHandler(uint32_t,void*);
IMPORT Status RtlWow64GetThreadContext(Handle,WowContext*);
IMPORT Status RtlWow64SetThreadContext(Handle,WowContext*);
IMPORT Status NtProtectVirtualMemory(Handle,void**,size_t*,uint32_t,uint32_t*);
IMPORT Status NtFlushInstructionCache(Handle,void*,size_t);
IMPORT Status NtWriteFile(Handle,Handle,void*,void*,IoStatus*,const void*,uint32_t,void*,void*);
IMPORT Status NtQueryVirtualMemory(Handle,void*,uint32_t,void*,size_t,size_t*);
IMPORT Status NtAllocateVirtualMemory(Handle,void**,uintptr_t,size_t*,uint32_t,uint32_t);
IMPORT Status NtFreeVirtualMemory(Handle,void**,size_t*,uint32_t);
#include "forward_bind.h"
#define PROCESS ((Handle)(intptr_t)-1)
#define THREAD ((Handle)(intptr_t)-2)

static uint64_t unix_handle;
static Status (*unix_dispatch)(uint64_t,uint32_t,void*);
static uint32_t entry,import_entry,continuation,hits_address,yields_address;

static void log_text(const char *message) {
 uint8_t *parameters=*(uint8_t**)((uint8_t*)RtlGetCurrentPeb()+0x20);
 Handle error=*(Handle*)(parameters+0x30);
 IoStatus io; uint32_t size=0;
 while(message[size]) ++size;
 NtWriteFile(error,0,0,0,&io,message,size,0,0);
}

static void log_status(const char *message,Status status) {
 log_text(message);
 char buffer[12]="0x00000000\n";
 for(unsigned i=0;i<8;++i) buffer[2+i]="0123456789abcdef"[((uint32_t)status>>(28-i*4))&15];
 log_text(buffer);
}

static uint32_t get32(const void *pointer) {
 const uint8_t *p=pointer;
 return p[0] | (uint32_t)p[1]<<8 | (uint32_t)p[2]<<16 | (uint32_t)p[3]<<24;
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

static int initialize_unix(void) {
 uint16_t ntdll_name[]={'n','t','d','l','l','.','d','l','l',0};
 Unicode name={18,20,ntdll_name}; Handle ntdll=0;
 if(LdrLoadDll(0,0,&name,&ntdll)<0) return 0;
 char symbol[]="__wine_unix_call_dispatcher";
 Ansi export_name={sizeof(symbol)-1,sizeof(symbol),symbol}; void *address=0;
 if(LdrGetProcedureAddress(ntdll,&export_name,0,&address)<0) return 0;
 unix_dispatch=*(Status (**)(uint64_t,uint32_t,void*))address;
#ifdef GAME_LIBRARY_PROBE
 static uint16_t library[]={'m','g','r','_','w','i','n','e','_','g','a','m','e','_','p','r','o','b','e','.','d','l','l',0};
#else
 static uint16_t library[]={'m','g','r','_','w','i','n','e','_','u','n','i','x','_','a','o','t','.','d','l','l',0};
#endif
 Unicode library_name={sizeof(library)-2,sizeof(library),library}; uint64_t result[2]={0,0};
 Status status=NtQueryVirtualMemory(PROCESS,&library_name,1002,result,sizeof(result),0);
 if(status<0) { log_status("ELF AOT: by-name load failed ",status); return 0; }
 unix_handle=result[1];
 WineUnixProbeArgs packet={WINE_UNIX_PROBE_ABI,0,0,0,0,0};
 status=unix_dispatch(unix_handle,0,&packet);
 if(status<0 || packet.magic!=WINE_UNIX_PROBE_MAGIC) {
  log_status("ELF AOT: genuine unix dispatcher ping failed ",status); return 0;
 }
 log_text("ELF AOT: genuine Wine unixlib dispatcher ping passed\n");
 return 1;
}

#ifdef GAME_LIBRARY_PROBE
static int game_fixtures(void) {
 const uint32_t addresses[3]={0x2250000,0x30000000,0x70000000};
 void *mappings[3]={0,0,0}; unsigned mapped=0; int success=0;
 for(unsigned i=0;i<3;++i) {
  void *address=(void*)(uintptr_t)addresses[i]; size_t bytes=65536;
  Status status=NtAllocateVirtualMemory(PROCESS,&address,0,&bytes,0x3000,4);
  if(status<0) { log_status("ELF game fixture allocation failed ",status); goto cleanup; }
  mappings[mapped++]=address;
  if((uintptr_t)address!=addresses[i]) { log_text("ELF game fixture mapping moved\n"); goto cleanup; }
 }
 *(uint32_t*)(uintptr_t)0x225a438=37;
 *(uint32_t*)(uintptr_t)0x225a43c=0xdecafbad;
 *(uint32_t*)(uintptr_t)0x225a440=0x30000000;
 *(uint32_t*)(uintptr_t)(0x30000000+3*72+4)=0x12345678;
 const uint32_t pcs[3]={0x136ce50,0x136ce70,0x136ce80};
 const uint32_t expected[3]={0x12345678,0xdecafbad,37};
 for(unsigned i=0;i<3;++i) {
  WowContext context;
  uint8_t *bytes=(uint8_t*)&context;
  for(unsigned j=0;j<sizeof(context);++j) bytes[j]=0;
  context.flags=0x1002f; context.esp=0x70008000; context.eip=pcs[i]; context.eflags=0x202;
  context.extended[0]=0x7f; context.extended[1]=2;
  *(uint32_t*)(uintptr_t)context.esp=0x41414141;
  *(uint32_t*)(uintptr_t)(context.esp+4)=3;
  WineUnixProbeArgs packet={WINE_UNIX_PROBE_ABI,pcs[i],0,0,(uint64_t)(uintptr_t)&context,0};
  Status status=unix_dispatch(unix_handle,1,&packet);
  if(status<0 || packet.magic!=WINE_UNIX_PROBE_MAGIC || packet.yielded ||
     context.eax!=expected[i] || context.eip!=0x41414141 || context.esp!=0x70008004) {
   log_status("ELF real-game lifted function fixture failed ",status); goto cleanup;
  }
  log_text("ELF real-game lifted function fixture passed\n");
 }
 success=1;
cleanup:
 for(unsigned i=0;i<mapped;++i) { size_t size=0; NtFreeVirtualMemory(PROCESS,&mappings[i],&size,0x8000); }
 return success;
}
#endif

static int32_t probe_exception(ExceptionPointers *exception) {
 if(exception->record->code!=0x80000003 || !entry || !unix_handle) return 0;
 uintptr_t address=(uintptr_t)exception->record->address; uint32_t current=0;
 const uint32_t roots[3]={entry,import_entry,continuation};
 for(unsigned i=0;i<3;++i) if(address==roots[i]) current=roots[i];
 if(!current) return 0;
 WowContext context; context.flags=0x1002f;
 if(RtlWow64GetThreadContext(THREAD,&context)<0) return 0;
 if(context.eip!=current && context.eip!=current+1) return 0;
 uintptr_t teb; __asm__("mov %0, x18" : "=r"(teb));
 uint32_t teb32=(uint32_t)(teb+*(int32_t*)(teb+0x180c));
 WineUnixProbeArgs packet={WINE_UNIX_PROBE_ABI,current,teb32,0,(uint64_t)(uintptr_t)&context,0};
 Status status=unix_dispatch(unix_handle,1,&packet);
 if(status<0 || packet.magic!=WINE_UNIX_PROBE_MAGIC) {
  log_status("ELF AOT: execution failed ",status); return 0;
 }
 if(RtlWow64SetThreadContext(THREAD,&context)<0) return 0;
 ++*(volatile uint32_t*)(uintptr_t)hits_address;
 if(packet.yielded) {
  ++*(volatile uint32_t*)(uintptr_t)yields_address;
  log_text("AOT probe: actual Remill ARM64 ELF trace yielded to FEX\n");
 } else log_text("AOT probe: actual Remill ARM64 ELF trace returned\n");
 return -1;
}

void BTCpuProcessInit(void) {
 static uint16_t backend_name[]={'l','i','b','w','o','w','6','4','f','e','x','.','d','l','l',0};
 Unicode name={30,32,backend_name}; Handle backend=0;
 if(LdrLoadDll(0,0,&name,&backend)<0) return;
 char init_name[]="BTCpuProcessInit"; Ansi procedure={15,16,init_name};
 void (*initialize)(void)=0;
 if(LdrGetProcedureAddress(backend,&procedure,0,(void**)&initialize)<0 || !bind_backend(backend)) return;
 initialize();
 if(!initialize_unix()) return;
 uint8_t *image=*(uint8_t**)((uint8_t*)RtlGetCurrentPeb()+0x10);
#ifdef GAME_LIBRARY_PROBE
 uint32_t status_address=find_export(image,"game_fixture_status");
 if(status_address && game_fixtures()) {
  *(volatile uint32_t*)(uintptr_t)status_address=0;
  log_text("ELF full-game catalog through genuine Wine dispatcher passed\n");
 }
 return;
#endif
 entry=find_export(image,"aot_candidate"); hits_address=find_export(image,"native_hits");
 import_entry=find_export(image,"aot_import_candidate"); yields_address=find_export(image,"native_yields");
 continuation=CONTINUATION_VA;
 if(entry!=CANDIDATE_VA || hits_address!=HITS_VA || import_entry!=IMPORT_VA || yields_address!=YIELDS_VA) { entry=0; return; }
 if(!RtlAddVectoredExceptionHandler(1,(void*)probe_exception)) { entry=0; return; }
 const uint32_t roots[3]={entry,import_entry,continuation};
 for(unsigned i=0;i<3;++i) {
  void *page=(void*)(uintptr_t)roots[i]; size_t size=1; uint32_t old=0;
  if(NtProtectVirtualMemory(PROCESS,&page,&size,0x40,&old)<0) { entry=0; return; }
  *(volatile uint8_t*)(uintptr_t)roots[i]=0xcc;
  NtFlushInstructionCache(PROCESS,(void*)(uintptr_t)roots[i],1);
  NtProtectVirtualMemory(PROCESS,&page,&size,old,&old);
 }
 log_text("ELF AOT: wrapper initialized and synthetic roots trapped\n");
}

int DllMain(void *module,uint32_t reason,void *reserved) {
 (void)module; (void)reason; (void)reserved; return 1;
}
