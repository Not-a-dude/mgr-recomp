#pragma once
#include <cstdint>
struct State;
namespace mgr::arm64 {
class GuestMemory;

// Executes only the real pinned game's bound thread accessors against the
// current Wine TEB32. Unknown/unreadable bindings return false without changes.
// FLS is enabled only if its real CRT TLS-cached pointer is verified against
// the containing PE export named FlsGetValue (Wine 11 storage ABI).
bool try_win32_thread_fastpath(State &,GuestMemory &,uint32_t pc,uint32_t teb32) noexcept;
}
