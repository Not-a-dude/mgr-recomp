/* Actual AArch64 ELF unixlib; no native Windows APIs or nested FEX execution. */
#include "wine_unix_probe.h"
#include "wow64_context.h"
#include "remill/Arch/X86/Runtime/State.h"
#include "config.h"

#include <csetjmp>
#include <cstring>

extern "C" void *LIFTED_NAME(State *, uint32_t, void *);
extern "C" void *LIFTED_IMPORT_NAME(State *, uint32_t, void *);
extern "C" void *LIFTED_CONTINUATION_NAME(State *, uint32_t, void *);

namespace {
struct YieldFrame {
 sigjmp_buf jump;
 volatile uint32_t yielded;
};

void *yield(State *state, uint32_t pc, void *memory) {
 auto *frame=static_cast<YieldFrame *>(memory);
 state->gpr.rip.dword=pc;
 frame->yielded=1;
 siglongjmp(frame->jump,1);
}

int32_t ping(void *pointer) {
 auto *args=static_cast<WineUnixProbeArgs *>(pointer);
 if(args->version!=WINE_UNIX_PROBE_ABI) return int32_t(0xc000000d);
 args->magic=WINE_UNIX_PROBE_MAGIC;
 return 0;
}

int32_t execute(void *pointer) {
 auto *args=static_cast<WineUnixProbeArgs *>(pointer);
 if(args->version!=WINE_UNIX_PROBE_ABI) return int32_t(0xc000000d);
 auto *context=reinterpret_cast<mgr::arm64::Wow64Context *>(uintptr_t(args->context));
 State *state=nullptr;
 try {
  // State lives on the heap: non-volatile automatic objects modified after
  // sigsetjmp would otherwise have indeterminate values after siglongjmp.
  state=new State{};
  mgr::arm64::load_wow64_context(*state,*context,args->teb32);
  state->gpr.rip.dword=args->pc;
  YieldFrame frame;
  frame.yielded=0;
  if(!sigsetjmp(frame.jump,1)) {
   if(args->pc==CANDIDATE_VA) LIFTED_NAME(state,args->pc,&frame);
   else if(args->pc==IMPORT_VA) LIFTED_IMPORT_NAME(state,args->pc,&frame);
   else if(args->pc==CONTINUATION_VA) LIFTED_CONTINUATION_NAME(state,args->pc,&frame);
   else { delete state; return int32_t(0xc000000d); }
  }
  mgr::arm64::store_wow64_context(*state,*context);
  delete state;
  args->yielded=frame.yielded;
  args->magic=WINE_UNIX_PROBE_MAGIC;
  return 0;
 } catch(...) {
  delete state;
  return int32_t(0xc0000001);
 }
}
}  // namespace

extern "C" uint32_t __remill_read_memory_32(void *, uint32_t address) {
 uint32_t result;
 std::memcpy(&result,reinterpret_cast<void *>(uintptr_t(address)),sizeof(result));
 return result;
}
extern "C" void *__remill_write_memory_32(void *memory,uint32_t address,uint32_t value) {
 std::memcpy(reinterpret_cast<void *>(uintptr_t(address)),&value,sizeof(value));
 return memory;
}
extern "C" void *__remill_function_return(State *,uint32_t,void *memory) { return memory; }
extern "C" void *__remill_function_call(State *state,uint32_t pc,void *memory) { return yield(state,pc,memory); }
extern "C" void *__remill_jump(State *state,uint32_t pc,void *memory) { return yield(state,pc,memory); }
extern "C" void *__mgr_dispatch(State *state,uint32_t pc,void *memory) { return yield(state,pc,memory); }
#define FLAG(name) extern "C" bool __remill_flag_computation_##name(bool result,...) { return result; }
FLAG(carry) FLAG(overflow) FLAG(sign) FLAG(zero)

using UnixEntry=int32_t (*)(void *);
extern "C" {
__attribute__((visibility("default"))) int32_t __wine_unix_lib_init(void) { return 0; }
__attribute__((visibility("default"))) extern const UnixEntry __wine_unix_call_funcs[]={ping,execute};
}
