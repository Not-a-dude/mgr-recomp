#include "wine_unix_probe.h"
#include "wow64_context.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <sys/mman.h>
#include <unistd.h>
#include <stdexcept>
#include <utility>
#include <initializer_list>

static void map(uintptr_t address,size_t bytes) {
 void *result=mmap(reinterpret_cast<void *>(address),bytes,PROT_READ|PROT_WRITE,
                   MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
 if(result==MAP_FAILED || reinterpret_cast<uintptr_t>(result)!=address)
  throw std::runtime_error("Could not reserve low guest fixture memory");
}
int main(int argc,char **argv) {
 if(argc!=2)return 64;
 void *library=dlopen(argv[1],RTLD_NOW|RTLD_LOCAL);
 if(!library){std::fprintf(stderr,"dlopen: %s\n",dlerror());return 1;}
 using Entry=int32_t (*)(void *);
 auto *entries=static_cast<Entry *>(dlsym(library,"__wine_unix_call_funcs"));
 assert(entries);
 WineUnixProbeArgs args{};args.version=WINE_UNIX_PROBE_ABI;
 assert(entries[0](&args)==0 && args.magic==WINE_UNIX_PROBE_MAGIC);
 map(0x225a000,4096);map(0x30000000,4096);map(0x70000000,65536);
 auto put=[](uintptr_t address,uint32_t value){std::memcpy(reinterpret_cast<void *>(address),&value,4);};
 put(0x225a438,37);put(0x225a43c,0xdecafbad);put(0x225a440,0x30000000);
 put(0x30000000+3*72+4,0x12345678);
 for(auto test: {std::pair<uint32_t,uint32_t>{0x136ce50,0x12345678}, {0x136ce70,0xdecafbad}, {0x136ce80,37}}) {
  mgr::arm64::Wow64Context context{};
  context.ContextFlags=0x1002f;context.Esp=0x70008000;context.Eip=test.first;context.EFlags=0x202;
  uint16_t cw=0x27f;std::memcpy(context.ExtendedRegisters,&cw,2);
  put(context.Esp,0x41414141);put(context.Esp+4,3);
  args.pc=context.Eip;args.context=reinterpret_cast<uintptr_t>(&context);args.teb32=0;args.yielded=0;
  auto result=entries[1](&args);
  assert(result==0 && context.Eax==test.second && context.Eip==0x41414141 && context.Esp==0x70008004);
 }
 // Wine can change mappings while a retained Unix frame is yielded to FEX.
 // A previously readable page must be revalidated before the next lifted read.
 assert(mprotect(reinterpret_cast<void *>(0x225a000),4096,PROT_NONE)==0);
 mgr::arm64::Wow64Context protected_context{};
 protected_context.ContextFlags=0x1002f;protected_context.Esp=0x70008000;
 protected_context.Eip=0x136ce80;protected_context.EFlags=0x202;
 uint16_t cw=0x27f;std::memcpy(protected_context.ExtendedRegisters,&cw,2);
 put(protected_context.Esp,0x41414141);
 args.pc=protected_context.Eip;args.context=reinterpret_cast<uintptr_t>(&protected_context);
 assert(entries[1](&args)==int32_t(0xc0000001));
 assert(mprotect(reinterpret_cast<void *>(0x225a000),4096,PROT_READ|PROT_WRITE)==0);
 args.pc=protected_context.Eip;
 assert(entries[1](&args)==0 && protected_context.Eax==37);
 munmap(reinterpret_cast<void *>(0x225a000),4096);munmap(reinterpret_cast<void *>(0x30000000),4096);
 munmap(reinterpret_cast<void *>(0x70000000),65536);dlclose(library);
 std::puts("Full game AArch64 Unix library: loader, dispatch, real lifted functions and low guest memory passed");
}
