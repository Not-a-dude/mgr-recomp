// Differential harness for the three leaf functions in the seed catalog.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if !defined(__i386__)
#include "remill/Arch/X86/Runtime/State.h"
#endif

constexpr uint32_t kGlobals = 0x0225a000;
constexpr uint32_t kMaxPools = kGlobals + 0x438;
constexpr uint32_t kNumPools = kGlobals + 0x43c;
constexpr uint32_t kPoolPointer = kGlobals + 0x440;
constexpr uint32_t kPoolArray = kGlobals + 0x800;
constexpr uint32_t kPageSize = 4096;

static void require(bool condition, const char *message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
  }
}

static void seed_globals(uint8_t *data, uint32_t num_pools, uint32_t max_pools,
                         uint32_t block_base) {
  auto put = [data](uint32_t address, uint32_t value) {
    std::memcpy(data + (address - kGlobals), &value, sizeof(value));
  };
  put(kNumPools, num_pools);
  put(kMaxPools, max_pools);
  put(kPoolPointer, kPoolArray);
  for (uint32_t pool = 0; pool < 4; ++pool) {
    put(kPoolArray + 72 * pool + 4, block_base + pool * 13);
  }
}

#if defined(__i386__)

// The oracle linker places this synthetic page at the address in the PE loads.
[[gnu::section(".mgr_globals")]] static uint8_t native_globals[kPageSize];

extern "C" uint32_t native_136ce50(uint32_t pool);
extern "C" uint32_t native_136ce70();
extern "C" uint32_t native_136ce80();

static uint32_t block_size(uint32_t pool) { return native_136ce50(pool); }
static uint32_t num_pools() { return native_136ce70(); }
static uint32_t max_pools() { return native_136ce80(); }

#else

constexpr uint32_t kStack = 0x10000;
constexpr uint32_t kReturn = 0x20000;
constexpr uint32_t kFrame = 0x4d475246;
constexpr uint32_t kStackEntry = kStack + 16;

struct Memory {
  uint8_t globals[kPageSize];
  uint8_t stack[32];
  uint32_t return_pc;

  uint8_t *word(uint32_t address) {
    if (address >= kGlobals && address - kGlobals <= sizeof(globals) - 4) {
      return globals + (address - kGlobals);
    }
    if (address >= kStack && address - kStack <= sizeof(stack) - 4) {
      return stack + (address - kStack);
    }
    std::fprintf(stderr, "Unmapped 32-bit guest memory access at %08x\n", address);
    std::exit(1);
  }
};

extern "C" uint32_t __remill_read_memory_32(Memory *memory, uint32_t address) {
  uint32_t value;
  std::memcpy(&value, memory->word(address), sizeof(value));
  return value;
}

extern "C" Memory *__remill_write_memory_32(Memory *memory, uint32_t address,
                                            uint32_t value) {
  std::memcpy(memory->word(address), &value, sizeof(value));
  return memory;
}

extern "C" Memory *__remill_function_return(State *, uint32_t pc, Memory *memory) {
  memory->return_pc = pc;
  return memory;
}

extern "C" Memory *sub_136ce50(State *, uint32_t, Memory *);
extern "C" Memory *sub_136ce70(State *, uint32_t, Memory *);
extern "C" Memory *sub_136ce80(State *, uint32_t, Memory *);

static Memory memory;

static uint32_t invoke(Memory *(*function)(State *, uint32_t, Memory *),
                       uint32_t entry, uint32_t arg = 0) {
  State state{};
  state.gpr.rsp.dword = kStackEntry;
  state.gpr.rbp.dword = kFrame;
  memory.return_pc = 0;
  __remill_write_memory_32(&memory, kStackEntry, kReturn);
  __remill_write_memory_32(&memory, kStackEntry + 4, arg);
  require(function(&state, entry, &memory) == &memory, "Guest memory pointer changed");
  require(memory.return_pc == kReturn && state.gpr.rip.dword == kReturn,
          "Incorrect guest return PC");
  require(state.gpr.rsp.dword == kStackEntry + 4, "Incorrect guest stack after return");
  require(state.gpr.rbp.dword == kFrame, "Guest frame pointer was clobbered");
  return state.gpr.rax.dword;
}

static uint32_t block_size(uint32_t pool) { return invoke(sub_136ce50, 0x136ce50, pool); }
static uint32_t num_pools() { return invoke(sub_136ce70, 0x136ce70); }
static uint32_t max_pools() { return invoke(sub_136ce80, 0x136ce80); }

#endif

int main() {
#if defined(__i386__)
  auto *globals = native_globals;
  require(reinterpret_cast<uintptr_t>(globals) == kGlobals, "Incorrect oracle globals address");
#else
  auto *globals = memory.globals;
#endif
  constexpr uint32_t cases[][3] = {{0, 0, 0}, {3, 12, 256},
                                   {17, 41, 4096}, {0x80000000, 0xffffffff, 0xfffffff0}};
  for (const auto &values : cases) {
    seed_globals(globals, values[0], values[1], values[2]);
    std::printf("pools=%08x max=%08x", num_pools(), max_pools());
    for (uint32_t pool = 0; pool < 4; ++pool) {
      std::printf(" block[%u]=%08x", pool, block_size(pool));
    }
    std::puts("");
  }
}
