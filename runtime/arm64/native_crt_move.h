#pragma once
#include "runtime.h"
#include <cstring>

namespace mgr::arm64 {

// Exact forward REP subset of the hash-pinned PE routine at 00FDBD90. This is
// intentionally narrower than memmove's public C contract: machine flags,
// scratch stack writes and untouched XMM/x87 state are observable too.
inline bool try_native_crt_move(State &cpu, uint32_t pc, Memory &runtime) {
  if (pc != 0x00fdbd90 || cpu.aflag.df || (cpu.rflag.flat & 0x40100u))
    return false; // Direction, single-step and alignment-check exceptions.
  using P = GuestPermission;
  auto &memory = runtime.guest;
  const uint32_t stack = cpu.gpr.rsp.dword;
  if (stack < 20 || uint64_t(stack) + 16 > UINT32_MAX ||
      !memory.accessible(stack, 16, P::Read)) return false;
  const uint32_t destination = memory.read<uint32_t>(stack + 4);
  const uint32_t source = memory.read<uint32_t>(stack + 8);
  const uint32_t bytes = memory.read<uint32_t>(stack + 12);
  if (bytes < 32 || destination % 4) return false;
  const uint64_t source_end = uint64_t(source) + bytes;
  const uint64_t destination_end = uint64_t(destination) + bytes;
  if (source_end > UINT32_MAX || destination_end > UINT32_MAX ||
      (destination > source && destination < source_end)) return false;
  uint32_t sse = 0;
  if (bytes >= 128) {
    if (!memory.accessible(0x0225d0a8, 4, P::Read)) return false;
    sse = memory.read<uint32_t>(0x0225d0a8);
    if (sse && !((destination ^ source) & 15)) return false;
  }
  auto overlaps = [](uint64_t first, uint64_t end, uint64_t other,
                      uint64_t other_end) { return first < other_end && other < end; };
  if (overlaps(source, source_end, stack - 20, uint64_t(stack) + 16) ||
      overlaps(destination, destination_end, stack - 20, uint64_t(stack) + 16) ||
      overlaps(destination, destination_end, 0x00fdbd90, 0x00fdc0f1) ||
      overlaps(destination, destination_end, 0x00fe8ca9, 0x00fe8dac) ||
      !memory.accessible(stack - 20, 20, P::Write) ||
      !memory.accessible(source, bytes, P::Read) ||
      !memory.accessible(destination, bytes, P::Write)) return false;
  const uint32_t returned = memory.read<uint32_t>(stack);
  auto *from = memory.translate(source, bytes, P::Read);
  auto *to = memory.translate(destination, bytes, P::Write);
  // Every guard precedes the first externally visible write.
  memory.write<uint32_t>(stack - 4, cpu.gpr.rbp.dword);
  memory.write<uint32_t>(stack - 8, cpu.gpr.rdi.dword);
  memory.write<uint32_t>(stack - 12, cpu.gpr.rsi.dword);
  if (bytes >= 128 && sse) {
    memory.write<uint32_t>(stack - 16, destination);
    memory.write<uint32_t>(stack - 20, source);
  }
  std::memmove(to, from, bytes);
  const uint32_t words = bytes >> 2, result = words - 8;
  cpu.aflag.cf = words < 8;
  cpu.aflag.pf = !__builtin_parity(unsigned(result & 255));
  cpu.aflag.af = bool((words ^ 8 ^ result) & 0x10);
  cpu.aflag.zf = result == 0;
  cpu.aflag.sf = result >> 31;
  cpu.aflag.of = bool(((words ^ 8) & (words ^ result)) >> 31);
  cpu.gpr.rax.dword = destination;
  cpu.gpr.rcx.dword = 0;
  cpu.gpr.rdx.dword = bytes & 3;
  cpu.gpr.rsp.dword = stack + 4;
  cpu.gpr.rip.dword = returned;
  return true;
}

} // namespace mgr::arm64
