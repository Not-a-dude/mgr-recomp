#pragma once

#include <cstddef>
#include <cstdint>

struct State;

namespace mgr::arm64 {

// Fixed-width Wine/Windows I386_CONTEXT ABI; no host Windows headers needed.
struct Wow64FloatingSaveArea {
  uint32_t ControlWord, StatusWord, TagWord, ErrorOffset, ErrorSelector;
  uint32_t DataOffset, DataSelector;
  uint8_t RegisterArea[80];
  uint32_t Cr0NpxState;
};
struct Wow64Context {
  uint32_t ContextFlags;
  uint32_t Dr0, Dr1, Dr2, Dr3, Dr6, Dr7;
  Wow64FloatingSaveArea FloatSave;
  uint32_t SegGs, SegFs, SegEs, SegDs;
  uint32_t Edi, Esi, Ebx, Edx, Ecx, Eax;
  uint32_t Ebp, Eip, SegCs, EFlags, Esp, SegSs;
  uint8_t ExtendedRegisters[512];
};
static_assert(sizeof(Wow64FloatingSaveArea) == 112);
static_assert(sizeof(Wow64Context) == 716);
static_assert(alignof(Wow64Context) == 4);
static_assert(offsetof(Wow64Context, FloatSave) == 0x1c);
static_assert(offsetof(Wow64Context, SegGs) == 0x8c);
static_assert(offsetof(Wow64Context, Edi) == 0x9c);
static_assert(offsetof(Wow64Context, Ebp) == 0xb4);
static_assert(offsetof(Wow64Context, ExtendedRegisters) == 0xcc);

constexpr uint32_t kWow64I386 = 0x10000;
constexpr uint32_t kWow64Control = kWow64I386 | 1;
constexpr uint32_t kWow64Integer = kWow64I386 | 2;
constexpr uint32_t kWow64Segments = kWow64I386 | 4;
constexpr uint32_t kWow64FloatingPoint = kWow64I386 | 8;
constexpr uint32_t kWow64ExtendedRegisters = kWow64I386 | 0x20;

// ExtendedRegisters takes precedence over FloatSave when both are selected.
// Only selected fields are modified; unrepresented/reserved bytes are retained.
// Debug registers and XSTATE are unsupported and rejected before mutation.
// FTW follows Remill's physical abridged representation; full nonempty tag
// classes are reconstructed from exact80 values. Remill's current x87 push/pop
// semantics do not maintain FTW, so this bridge cannot fix stale runtime tags.
void load_wow64_context(State &, const Wow64Context &, uint32_t teb32);
void store_wow64_context(const State &, Wow64Context &);
uint32_t compose_wow64_eflags(const State &);

}  // namespace mgr::arm64
