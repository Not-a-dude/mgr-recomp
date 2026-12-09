#include <cfenv>
#include "runtime.h"
#include <cassert>
#include <cstring>
#include <cstdio>
#include <sys/syscall.h>
#include <unistd.h>

extern "C" MgrLiftedFunction __mgr_lookup(uint32_t) { return nullptr; }
extern "C" void mgr_test_undefined_f80(void *);
extern "C" Memory *__remill_compare_exchange_memory_32(Memory *,uint32_t,uint32_t &,uint32_t);
extern "C" Memory *__remill_compare_exchange_memory_128(Memory *,uint32_t,uint128_t &,uint128_t &);
extern "C" Memory *__remill_fetch_and_add_8(Memory *,uint32_t,uint8_t &);
extern "C" Memory *__remill_fetch_and_nand_32(Memory *,uint32_t,uint32_t &);
extern "C" Memory *__remill_sync_hyper_call(State *,Memory *,uint32_t);
extern "C" void __remill_fpu_set_rounding(int32_t);
extern "C" int32_t __remill_fpu_get_rounding();
extern "C" void __remill_fpu_exception_raise(int32_t);
extern "C" int32_t __remill_fpu_exception_test(int32_t);
extern "C" void __remill_fpu_exception_clear(int32_t);

int main() {
  auto memory = std::make_unique<Memory>();
  auto state = std::make_unique<State>();
  mgr::arm64::initialize_state(*memory,*state,0x401000);
  assert(state->x87.fxsave.cwd.flat == 0x027f);
  assert(state->x87.fxsave.mxcsr.flat == 0x1f80);
  assert(state->x87.fxsave.ftw.flat == 0);
  uint8_t indirect_result[12];
  std::memset(indirect_result, 0xa5, sizeof(indirect_result));
  mgr_test_undefined_f80(indirect_result);
  for (unsigned i=0;i<10;++i) assert(indirect_result[i]==0);
  assert(indirect_result[10]==0xa5 && indirect_result[11]==0xa5);
  assert(memory->guest.read<uint32_t>(state->gpr.rsp.dword)==mgr::arm64::kExitPc);
  assert(memory->guest.read<uint32_t>(state->addr.fs_base.dword+0x20)==static_cast<uint32_t>(getpid()));
  assert(memory->guest.read<uint32_t>(state->addr.fs_base.dword+0x24)==static_cast<uint32_t>(syscall(SYS_gettid)));
  auto &guest=memory->guest;
  guest.map_zeroed(0x100000,4096,mgr::arm64::GuestPermission::Read|mgr::arm64::GuestPermission::Write);
  guest.write<uint32_t>(0x100003,42);
  uint32_t expected=41;
  __remill_compare_exchange_memory_32(memory.get(),0x100003,expected,99);
  assert(expected==42 && guest.read<uint32_t>(0x100003)==42);
  __remill_compare_exchange_memory_32(memory.get(),0x100003,expected,99);
  assert(expected==42 && guest.read<uint32_t>(0x100003)==99);
  guest.write<uint8_t>(0x100020,255);
  uint8_t byte=2;
  __remill_fetch_and_add_8(memory.get(),0x100020,byte);
  assert(byte==255 && guest.read<uint8_t>(0x100020)==1);
  guest.write<uint32_t>(0x100024,0xf0);
  uint32_t word=0xff;
  __remill_fetch_and_nand_32(memory.get(),0x100024,word);
  assert(word==0xf0 && guest.read<uint32_t>(0x100024)==0xffffff0f);
  uint128_t wide=(uint128_t{1}<<100)|7, replacement=(uint128_t{1}<<110)|3;
  guest.write(0x100031,wide);
  auto saved=wide;
  __remill_compare_exchange_memory_128(memory.get(),0x100031,wide,replacement);
  assert(wide==saved && guest.read<uint128_t>(0x100031)==replacement);
  for(int mode=0;mode<4;++mode) { __remill_fpu_set_rounding(mode); assert(__remill_fpu_get_rounding()==mode); }
  __remill_fpu_set_rounding(0);
  __remill_fpu_exception_clear(kFPUExceptionAll);
  __remill_fpu_exception_raise(kFPUExceptionInvalid|kFPUExceptionPrecision);
  assert(__remill_fpu_exception_test(kFPUExceptionAll)==(kFPUExceptionInvalid|kFPUExceptionPrecision));
  __remill_fpu_exception_clear(kFPUExceptionAll);
  assert(__remill_fpu_exception_test(kFPUExceptionAll)==0);
  state->gpr.rax.dword=0;
  __remill_sync_hyper_call(state.get(),memory.get(),SyncHyperCall::kX86CPUID);
  assert(state->gpr.rax.dword==2 && state->gpr.rbx.dword==0x756e6547);
  state->gpr.rax.dword=1;
  __remill_sync_hyper_call(state.get(),memory.get(),SyncHyperCall::kX86CPUID);
  assert((state->gpr.rdx.dword & (1u<<26)) && !(state->gpr.rcx.dword & (1u<<28)));
  __remill_sync_hyper_call(state.get(),memory.get(),SyncHyperCall::kX86ReadTSC);
  const uint64_t first=(uint64_t{state->gpr.rdx.dword}<<32)|state->gpr.rax.dword;
  __remill_sync_hyper_call(state.get(),memory.get(),SyncHyperCall::kX86ReadTSCP);
  assert(((uint64_t{state->gpr.rdx.dword}<<32)|state->gpr.rax.dword)>=first && state->gpr.rcx.dword==0);
  if(setjmp(memory->escape)==0) __mgr_dispatch(state.get(),0x12345678,memory.get());
  assert(memory->status==70 && memory->stopped_pc==0x12345678);
  std::puts("runtime state, atomics, FPU control and missing-code side exit passed");
}
