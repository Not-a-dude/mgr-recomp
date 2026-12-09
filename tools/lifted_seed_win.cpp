// Windows export adapters for the three lifted x86 MemoryMgr queries.
#include "remill/Arch/X86/Runtime/State.h"

constexpr uint32_t kPreferredBase = 0x00400000;
constexpr uint32_t kMaxPools = 0x0225a438;
constexpr uint32_t kNumPools = 0x0225a43c;
constexpr uint32_t kPoolPointer = 0x0225a440;

struct Memory {
  uint32_t image_base;
};

extern "C" uint32_t __remill_read_memory_32(Memory *memory, uint32_t address) {
  // Only the three references encoded in the lifted instructions need a
  // relocation. Stack addresses and the loaded pool pointer are live VAs.
  if (address == kMaxPools || address == kNumPools || address == kPoolPointer) {
    address = memory->image_base + (address - kPreferredBase);
  }
  uint32_t value;
  __builtin_memcpy(&value, reinterpret_cast<const void *>(address), sizeof(value));
  return value;
}

extern "C" Memory *__remill_write_memory_32(Memory *memory, uint32_t address,
                                            uint32_t value) {
  __builtin_memcpy(reinterpret_cast<void *>(address), &value, sizeof(value));
  return memory;
}

extern "C" Memory *__remill_function_return(State *, uint32_t, Memory *memory) {
  return memory;
}

extern "C" Memory *sub_136ce50(State *, uint32_t, Memory *);
extern "C" Memory *sub_136ce70(State *, uint32_t, Memory *);
extern "C" Memory *sub_136ce80(State *, uint32_t, Memory *);

static uint64_t invoke(Memory *(*function)(State *, uint32_t, Memory *),
                       uint32_t entry, uint32_t argument = 0) {
  uint32_t image_base;
  asm("movl %%fs:0x30, %0\n\tmovl 8(%0), %0" : "=r"(image_base));

  Memory memory{image_base};
  uint32_t stack[3] = {0, 0, argument};
  State state;
  state.addr.ds_base.dword = 0;
  state.addr.ss_base.dword = 0;
  state.gpr.rcx.dword = 0;
  state.gpr.rbp.dword = 0;
  state.gpr.rsp.dword = reinterpret_cast<uint32_t>(&stack[1]);
  function(&state, entry, &memory);
  return (static_cast<uint64_t>(state.gpr.rcx.dword) << 32) | state.gpr.rax.dword;
}

extern "C" uint64_t lift_GetBlockSize(uint32_t pool) {
  return invoke(sub_136ce50, 0x0136ce50, pool);
}

extern "C" uint32_t lift_GetNumPools() {
  return invoke(sub_136ce70, 0x0136ce70);
}

extern "C" uint32_t lift_GetMaxPools() {
  return invoke(sub_136ce80, 0x0136ce80);
}
