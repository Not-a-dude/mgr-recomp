#pragma once

#include "guest_memory.h"
#include "pe_image.h"
#include "win32_bootstrap.h"
#include "remill/Arch/X86/Runtime/State.h"

#include <csetjmp>
#include <cstdint>
#include <memory>

struct Memory {
  explicit Memory(mgr::arm64::GuestMemory::Mode mode = mgr::arm64::GuestMemory::Mode::Reserved)
      : guest(mode) {}
  mgr::arm64::GuestMemory guest;
  mgr::arm64::PeImage image;
  std::unique_ptr<mgr::arm64::Win32Bootstrap> windows;
  std::jmp_buf escape;
  uint64_t dispatches = 0;
  uint64_t reads = 0;
  uint64_t writes = 0;
  uint64_t max_dispatches = 1000000;
  uint32_t stopped_pc = 0;
  uint32_t exit_code = 0;
  int status = 0;
  char error[512]{};
  State *active_state = nullptr;
  bool yield_external = false;
  uint32_t return_boundary = 0;
  bool (*external_fastpath)(State &, uint32_t, Memory &) = nullptr;
  uint32_t teb32 = 0;
};

using MgrLiftedFunction = Memory *(*)(State *, uint32_t, Memory *);
extern "C" MgrLiftedFunction __mgr_lookup(uint32_t pc);
extern "C" Memory *__mgr_dispatch(State *, uint32_t, Memory *);

namespace mgr::arm64 {

inline constexpr uint32_t kExitPc = 0xfffffff0;
enum class StopReason { Returned = 0, MissingCode = 70, RuntimeError = 71,
                        ExternalBoundary = 72, DispatchLimit = 73,
                        Yielded = 74, ContinuationRequired = 75 };

[[noreturn]] void stop(Memory &, StopReason, uint32_t, const char *);
void initialize_state(Memory &, State &, uint32_t entry);

}  // namespace mgr::arm64
