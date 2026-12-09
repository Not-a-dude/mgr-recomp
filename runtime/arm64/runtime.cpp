#include <cfenv>
#include "runtime.h"
#include "x87_tags.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
std::recursive_mutex atomic_memory;

template <typename T> __attribute__((always_inline)) inline T read(Memory *memory, uint32_t address) {
  if (!memory->guest.accessible(address, sizeof(T), mgr::arm64::GuestPermission::Read)) {
    char description[200];
    std::snprintf(description, sizeof(description), "unmapped guest read at %08x (%zu bytes), native caller=%p",
                  address, sizeof(T), __builtin_return_address(0));
    const uint32_t pc = memory->active_state ? memory->active_state->gpr.rip.dword : address;
    mgr::arm64::stop(*memory, mgr::arm64::StopReason::RuntimeError, pc, description);
  }
  ++memory->reads;
  return memory->guest.read<T>(address);
}

template <typename T> __attribute__((always_inline)) inline Memory *write(Memory *memory, uint32_t address, T value) {
  if (!memory->guest.accessible(address, sizeof(T), mgr::arm64::GuestPermission::Write)) {
    char description[200];
    std::snprintf(description, sizeof(description), "unmapped guest write at %08x (%zu bytes), native caller=%p",
                  address, sizeof(T), __builtin_return_address(0));
    const uint32_t pc = memory->active_state ? memory->active_state->gpr.rip.dword : address;
    mgr::arm64::stop(*memory, mgr::arm64::StopReason::RuntimeError, pc, description);
  }
  ++memory->writes;
  memory->guest.write(address, value);
  return memory;
}
}  // namespace

extern "C" void __mgr_x87_instruction_tags(State *state, uint32_t fop) {
  using mgr::arm64::X87TagAction;
  static_assert(__builtin_offsetof(State, x87.fxsave.fop) == 2774);
  static_assert(__builtin_offsetof(State, sw.c1) == 2739);
  if (!state) return;
  const unsigned top = state->x87.fxsave.swd.top;
  const unsigned other = (top + (fop & 7)) & 7;
  auto tags = state->x87.fxsave.ftw.flat;
  auto clear = [&](unsigned physical) { tags &= uint8_t(~(1u << physical)); };
  auto set = [&](unsigned physical) { tags |= uint8_t(1u << physical); };
  switch (mgr::arm64::x87_tag_action(uint16_t(fop))) {
    case X87TagAction::Push: set((top + 7) & 7); break;
    case X87TagAction::Pop: clear(top); break;
    case X87TagAction::Pop2: clear(top); clear((top + 1) & 7); break;
    case X87TagAction::Free: clear(other); break;
    case X87TagAction::FreePop: clear(other); clear(top); break;
    case X87TagAction::Store: set(other); break;
    case X87TagAction::StorePop: set(other); clear(top); break;
    case X87TagAction::Exchange: {
      const bool first = tags & (1u << top), second = tags & (1u << other);
      clear(top); clear(other);
      if (first) set(other);
      if (second) set(top);
      break;
    }
    case X87TagAction::None: break;
  }
  state->x87.fxsave.ftw.flat = tags;
}

namespace mgr::arm64 {

[[noreturn]] void stop(Memory &memory, StopReason status, uint32_t pc, const char *description) {
  memory.status = static_cast<int>(status);
  memory.stopped_pc = pc;
  std::snprintf(memory.error, sizeof(memory.error), "%s", description);
  std::longjmp(memory.escape, 1);
}

void initialize_state(Memory &memory, State &state, uint32_t entry) {
  constexpr uint32_t stack = 0x7fe00000;
  constexpr uint32_t stack_size = 0x100000;
  constexpr uint32_t teb = 0x7ffde000;
  constexpr uint32_t peb = 0x7ffd0000;
  constexpr uint32_t tls = 0x7ffc0000;
  constexpr auto rw = GuestPermission::Read | GuestPermission::Write;
  memory.guest.map_zeroed(stack, stack_size, rw);
  memory.guest.map_zeroed(teb, 4096, rw);
  memory.guest.map_zeroed(peb, 4096, rw);
  memory.guest.map_zeroed(tls, 0x10000, rw);
  memory.guest.write<uint32_t>(teb, 0xffffffff);
  memory.guest.write<uint32_t>(teb + 4, stack + stack_size);
  memory.guest.write<uint32_t>(teb + 8, stack);
  memory.guest.write<uint32_t>(teb + 0x18, teb);
  memory.guest.write<uint32_t>(teb + 0x20, static_cast<uint32_t>(getpid()));
  memory.guest.write<uint32_t>(teb + 0x24, static_cast<uint32_t>(syscall(SYS_gettid)));
  memory.guest.write<uint32_t>(teb + 0x2c, tls);
  memory.guest.write<uint32_t>(teb + 0x30, peb);
  memory.guest.write<uint32_t>(peb + 8, memory.image.image_base());
  memory.guest.write<uint32_t>(peb + 0x18, 0x10000);  // Same process heap as GetProcessHeap.
  const auto &image_tls = memory.image.tls();
  if (image_tls.present) {
    uint32_t block = tls + 4096;
    if (image_tls.template_size + image_tls.zero_fill > 0xf000) {
      throw std::runtime_error("TLS template exceeds the initial guest TLS allocation");
    }
    memory.guest.write<uint32_t>(tls, block);
    if (image_tls.template_size) {
      std::memcpy(memory.guest.translate(block, image_tls.template_size, GuestPermission::Write),
                  memory.guest.translate(image_tls.template_address, image_tls.template_size),
                  image_tls.template_size);
    }
    if (image_tls.index_address) memory.guest.write<uint32_t>(image_tls.index_address, 0);
  }
  // Remill's FPU union has an empty constructor: clear its storage explicitly.
  std::memset(&state, 0, sizeof(state));
  // Windows x86 startup uses masked exceptions and 53-bit x87 precision.
  state.x87.fxsave.cwd.flat = 0x027f;
  state.x87.fxsave.swd.flat = 0;
  state.x87.fxsave.ftw.flat = 0;  // FXSAVE uses one nonempty bit per register.
  state.x87.fxsave.mxcsr.flat = 0x1f80;
  state.x87.fxsave.mxcsr_mask.flat = 0xffbf;  // No advertised DAZ capability.
  std::feclearexcept(FE_ALL_EXCEPT);
  std::fesetround(FE_TONEAREST);
  state.addr.fs_base.dword = teb;
  state.gpr.rsp.dword = stack + stack_size - 16;
  state.gpr.rip.dword = entry;
  state.rflag.flat = 0x202;
  memory.guest.write<uint32_t>(state.gpr.rsp.dword, kExitPc);
}
}  // namespace mgr::arm64

extern "C" Memory *__mgr_dispatch(State *state, uint32_t pc, Memory *memory) {
  memory->active_state = state;
  if (memory->yield_external && (pc==0x00a53360 || pc==0x00a52f10 || pc==0x00930340 ||
      pc==0x00981cb0 || pc==0x00fa0d80 || pc==0x00fde96a || pc==0x00fe8993 || pc==0x00fe8949))
    std::fprintf(stderr,"[MGR AOT milestone] pc=%08x esp=%08x eax=%08x\n",pc,state->gpr.rsp.dword,state->gpr.rax.dword);
  if (++memory->dispatches > memory->max_dispatches) {
    mgr::arm64::stop(*memory, mgr::arm64::StopReason::DispatchLimit, pc, "dispatch limit reached");
  }
  state->gpr.rip.dword = pc;
  if (memory->yield_external && pc == memory->return_boundary)
    mgr::arm64::stop(*memory, mgr::arm64::StopReason::Yielded, pc, "returned to external caller");
  if (memory->external_fastpath && memory->external_fastpath(*state,pc,*memory)) return memory;
  if (pc == mgr::arm64::kExitPc) {
    memory->exit_code = state->gpr.rax.dword;
    mgr::arm64::stop(*memory, mgr::arm64::StopReason::Returned, pc, "guest entry returned");
  }
  if (memory->windows && memory->windows->handles(pc)) {
    bool failed = false;
    try {
      memory->windows->invoke(*state, pc);
    } catch (const std::exception &error) {
      std::snprintf(memory->error, sizeof(memory->error), "%s", error.what());
      failed = true;
    }
    if (failed) {
      char description[sizeof(memory->error)];
      std::memcpy(description, memory->error, sizeof(description));
      mgr::arm64::stop(*memory, mgr::arm64::StopReason::ExternalBoundary, pc, description);
    }
    return memory;
  }
  if (auto function = __mgr_lookup(pc)) return function(state, pc, memory);
  if (memory->yield_external)
    mgr::arm64::stop(*memory, mgr::arm64::StopReason::Yielded, pc, "yield to external CPU backend");
  mgr::arm64::stop(*memory, mgr::arm64::StopReason::MissingCode, pc, "unlifted guest PC");
}

extern "C" Memory *__remill_function_call(State *state, uint32_t pc, Memory *memory) {
  return __mgr_dispatch(state, pc, memory);
}
extern "C" Memory *__remill_jump(State *state, uint32_t pc, Memory *memory) {
  return __mgr_dispatch(state, pc, memory);
}
extern "C" Memory *__remill_function_return(State *, uint32_t, Memory *memory) { return memory; }
extern "C" Memory *__remill_missing_block(State *state, uint32_t pc, Memory *memory) {
  return __mgr_dispatch(state, pc, memory);
}
extern "C" Memory *__remill_error(State *, uint32_t pc, Memory *memory) {
  mgr::arm64::stop(*memory, mgr::arm64::StopReason::RuntimeError, pc,
                  "guest CPU fault or unsupported instruction");
}

#define INTEGER_MEMORY(bits, type) \
  extern "C" type __remill_read_memory_##bits(Memory *m, uint32_t a) { return read<type>(m, a); } \
  extern "C" Memory *__remill_write_memory_##bits(Memory *m, uint32_t a, type v) { return write(m, a, v); } \
  extern "C" type __remill_undefined_##bits() { return 0; }
INTEGER_MEMORY(8, uint8_t)
INTEGER_MEMORY(16, uint16_t)
INTEGER_MEMORY(32, uint32_t)
INTEGER_MEMORY(64, uint64_t)
#undef INTEGER_MEMORY

extern "C" float __remill_read_memory_f32(Memory *m, uint32_t a) { return read<float>(m, a); }
extern "C" double __remill_read_memory_f64(Memory *m, uint32_t a) { return read<double>(m, a); }
extern "C" Memory *__remill_write_memory_f32(Memory *m, uint32_t a, float v) { return write(m, a, v); }
extern "C" Memory *__remill_write_memory_f64(Memory *m, uint32_t a, double v) { return write(m, a, v); }
extern "C" Memory *__remill_read_memory_f80(Memory *m, uint32_t a, float80_t *v) {
  *v = read<float80_t>(m, a);
  return m;
}
extern "C" Memory *__remill_write_memory_f80(Memory *m, uint32_t a, const float80_t *v) {
  return write(m, a, *v);
}

#define COMPARE(name) extern "C" bool __remill_compare_##name(bool result) { return result; }
COMPARE(eq) COMPARE(neq) COMPARE(sle) COMPARE(slt) COMPARE(sge) COMPARE(sgt)
COMPARE(ule) COMPARE(ult) COMPARE(uge) COMPARE(ugt)
#undef COMPARE
#define FLAG(name) extern "C" bool __remill_flag_computation_##name(bool result, ...) { return result; }
FLAG(zero) FLAG(sign) FLAG(carry) FLAG(overflow)
#undef FLAG

extern "C" Memory *__remill_barrier_load_load(Memory *m) { std::atomic_thread_fence(std::memory_order_seq_cst); return m; }
extern "C" Memory *__remill_barrier_load_store(Memory *m) { std::atomic_thread_fence(std::memory_order_seq_cst); return m; }
extern "C" Memory *__remill_barrier_store_load(Memory *m) { std::atomic_thread_fence(std::memory_order_seq_cst); return m; }
extern "C" Memory *__remill_barrier_store_store(Memory *m) { std::atomic_thread_fence(std::memory_order_seq_cst); return m; }
extern "C" Memory *__remill_atomic_begin(Memory *m) { atomic_memory.lock(); return m; }
extern "C" Memory *__remill_atomic_end(Memory *m) { atomic_memory.unlock(); return m; }

namespace {
int host_exceptions(int mask) {
  return ((mask & kFPUExceptionInvalid) ? FE_INVALID : 0) |
         ((mask & kFPUExceptionDivByZero) ? FE_DIVBYZERO : 0) |
         ((mask & kFPUExceptionOverflow) ? FE_OVERFLOW : 0) |
         ((mask & kFPUExceptionUnderflow) ? FE_UNDERFLOW : 0) |
         ((mask & kFPUExceptionPrecision) ? FE_INEXACT : 0);
}
}
extern "C" int32_t __remill_fpu_exception_test(int32_t mask) {
  if (!mask) return 0;
#if defined(__aarch64__)
  uint64_t fpsr = 0;
  __asm__ volatile("mrs %0, fpsr" : "=r"(fpsr));
  return static_cast<int32_t>(fpsr) & mask & 0x1f;
#else
  int raised = std::fetestexcept(host_exceptions(mask));
  return (((raised & FE_INVALID) ? kFPUExceptionInvalid : 0) |
          ((raised & FE_DIVBYZERO) ? kFPUExceptionDivByZero : 0) |
          ((raised & FE_OVERFLOW) ? kFPUExceptionOverflow : 0) |
          ((raised & FE_UNDERFLOW) ? kFPUExceptionUnderflow : 0) |
          ((raised & FE_INEXACT) ? kFPUExceptionPrecision : 0)) & mask;
#endif
}
extern "C" void __remill_fpu_exception_clear(int32_t mask) {
  if (!mask) return;
#if defined(__aarch64__)
  uint64_t fpsr = 0;
  __asm__ volatile("mrs %0, fpsr" : "=r"(fpsr));
  fpsr &= ~static_cast<uint64_t>(mask & 0x1f);
  __asm__ volatile("msr fpsr, %0" :: "r"(fpsr));
#else
  std::feclearexcept(host_exceptions(mask));
#endif
}
extern "C" void __remill_fpu_exception_raise(int32_t mask) { std::feraiseexcept(host_exceptions(mask)); }
extern "C" void __remill_fpu_set_rounding(int32_t mode) {
  constexpr int modes[] = {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO};
  if (mode >= 0 && mode < 4) std::fesetround(modes[mode]);
}
extern "C" int32_t __remill_fpu_get_rounding() {
  switch (std::fegetround()) {
    case FE_DOWNWARD: return 1;
    case FE_UPWARD: return 2;
    case FE_TOWARDZERO: return 3;
    default: return 0;
  }
}

extern "C" Memory *__remill_async_hyper_call(State *state, uint32_t pc, Memory *memory) {
  char description[128];
  std::snprintf(description, sizeof(description), "guest asynchronous hypercall at %08x (vector=%u)",
                pc, state->hyper_call_vector);
  mgr::arm64::stop(*memory, mgr::arm64::StopReason::RuntimeError, pc, description);
}

namespace {
template <typename T> uint8_t *atomic_address(Memory *memory, uint32_t address) {
  using mgr::arm64::GuestPermission;
  if (!memory->guest.accessible(address, sizeof(T), GuestPermission::Read | GuestPermission::Write)) {
    char description[128];
    std::snprintf(description, sizeof(description), "invalid guest atomic address %08x (%zu bytes)", address, sizeof(T));
    mgr::arm64::stop(*memory, mgr::arm64::StopReason::RuntimeError, address, description);
  }
  return memory->guest.translate(address, sizeof(T), GuestPermission::Read | GuestPermission::Write);
}
template <typename T> Memory *compare_exchange(Memory *memory, uint32_t address, T &expected, T desired) {
  auto pointer = atomic_address<T>(memory, address);
  std::lock_guard<std::recursive_mutex> guard(atomic_memory);
  T old;
  std::memcpy(&old, pointer, sizeof(T));
  ++memory->reads;
  if (old == expected) {
    std::memcpy(pointer, &desired, sizeof(T));
    ++memory->writes;
  }
  expected = old;
  return memory;
}
template <typename T, typename Operation> Memory *fetch(Memory *memory, uint32_t address, T &value, Operation op) {
  auto pointer = atomic_address<T>(memory, address);
  std::lock_guard<std::recursive_mutex> guard(atomic_memory);
  T old;
  std::memcpy(&old, pointer, sizeof(T));
  T result = op(old, value);
  std::memcpy(pointer, &result, sizeof(T));
  value = old;
  ++memory->reads;
  ++memory->writes;
  return memory;
}
}
#define ATOMICS(bits, type) \
extern "C" Memory *__remill_compare_exchange_memory_##bits(Memory *m, uint32_t a, type &expected, type desired) { return compare_exchange(m, a, expected, desired); } \
extern "C" Memory *__remill_fetch_and_add_##bits(Memory *m, uint32_t a, type &v) { return fetch(m,a,v,[](type x,type y)->type{return x+y;}); } \
extern "C" Memory *__remill_fetch_and_sub_##bits(Memory *m, uint32_t a, type &v) { return fetch(m,a,v,[](type x,type y)->type{return x-y;}); } \
extern "C" Memory *__remill_fetch_and_and_##bits(Memory *m, uint32_t a, type &v) { return fetch(m,a,v,[](type x,type y)->type{return x&y;}); } \
extern "C" Memory *__remill_fetch_and_or_##bits(Memory *m, uint32_t a, type &v) { return fetch(m,a,v,[](type x,type y)->type{return x|y;}); } \
extern "C" Memory *__remill_fetch_and_xor_##bits(Memory *m, uint32_t a, type &v) { return fetch(m,a,v,[](type x,type y)->type{return x^y;}); } \
extern "C" Memory *__remill_fetch_and_nand_##bits(Memory *m, uint32_t a, type &v) { return fetch(m,a,v,[](type x,type y)->type{return ~(x&y);}); }
ATOMICS(8,uint8_t)
ATOMICS(16,uint16_t)
ATOMICS(32,uint32_t)
ATOMICS(64,uint64_t)
#undef ATOMICS
extern "C" Memory *__remill_compare_exchange_memory_128(Memory *m, uint32_t a, uint128_t &expected, uint128_t &desired) {
  return compare_exchange(m, a, expected, desired);
}
extern "C" float __remill_undefined_f32() { return 0; }
extern "C" double __remill_undefined_f64() { return 0; }
// The original Windows bitcode declares this aggregate return with `sret`.
// A native C++ float80_t return would use registers on both supported hosts.
// Match the LLVM caller's indirect-result ABI, including AAPCS64's x8 register.
extern "C" __attribute__((naked)) void __remill_undefined_f80() {
#if defined(__aarch64__)
  __asm__("str xzr, [x8]\nstrh wzr, [x8, #8]\nret");
#elif defined(__x86_64__)
  __asm__("movq $0, (%rdi)\nmovw $0, 8(%rdi)\nmovq %rdi, %rax\nret");
#else
#error Unsupported runtime host for the extended80 indirect-result ABI
#endif
}
extern "C" Memory *__remill_sync_hyper_call(State *state, Memory *memory, uint32_t call) {
  if (call == SyncHyperCall::kX86CPUID) {
    const uint32_t leaf = state->gpr.rax.dword;
    uint32_t a = 0, b = 0, c = 0, d = 0;
    if (leaf == 0) {
      a = 2;
      std::memcpy(&b, "Genu", 4);
      std::memcpy(&d, "ineI", 4);
      std::memcpy(&c, "ntel", 4);
    } else if (leaf == 1) {
      a = 0x6f0;  // A virtual family-6 x86 guest with the SSE2 baseline.
      b = 1u << 16;  // One guest logical CPU until guest threading is implemented.
      d = (1u << 0) | (1u << 4) | (1u << 8) | (1u << 15) |
          (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26);
    } else if (leaf == 2) {
      a = 1;  // One iteration, no legacy cache descriptors.
    } else if (leaf == 0x80000000) {
      a = 0x80000004;
    } else if (leaf >= 0x80000002 && leaf <= 0x80000004) {
      char brand[48]{};
      std::memcpy(brand, "MGR AArch64 compatibility CPU", 29);
      const auto offset = (leaf - 0x80000002) * 16;
      std::memcpy(&a, brand + offset, 4);
      std::memcpy(&b, brand + offset + 4, 4);
      std::memcpy(&c, brand + offset + 8, 4);
      std::memcpy(&d, brand + offset + 12, 4);
    }
    state->gpr.rax.dword = a;
    state->gpr.rbx.dword = b;
    state->gpr.rcx.dword = c;
    state->gpr.rdx.dword = d;
    return memory;
  }
  if (call == SyncHyperCall::kX86ReadTSC || call == SyncHyperCall::kX86ReadTSCP) {
    // A monotonic virtual 1 GHz counter, shared with no wall-clock assumptions.
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const uint64_t ticks = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
    state->gpr.rax.dword = static_cast<uint32_t>(ticks);
    state->gpr.rdx.dword = static_cast<uint32_t>(ticks >> 32);
    if (call == SyncHyperCall::kX86ReadTSCP) state->gpr.rcx.dword = 0;
    return memory;
  }
  char description[128];
  std::snprintf(description, sizeof(description), "unimplemented synchronous CPU hypercall %u", call);
  mgr::arm64::stop(*memory, mgr::arm64::StopReason::RuntimeError, state->gpr.rip.dword, description);
}
