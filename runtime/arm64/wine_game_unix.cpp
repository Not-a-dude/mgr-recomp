/* Experimental Unix-library host for the locally generated game AOT code. */
#include "runtime.h"
#include "wine_unix_probe.h"
#include "wow64_context.h"
#include "wine_thread_fastpath.h"
#include "../vulkan/game_abi.h"
#include "native_crt_move.h"
#include "hot_dsp_neon.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <dlfcn.h>
#include <atomic>

extern "C" {
struct MgrCpuBulkDiagnostics {
  uint32_t abi = 1, reserved = 0;
  std::atomic<uint64_t> calls{0}, bytes{0}, declined{0};
};
__attribute__((visibility("default"))) MgrCpuBulkDiagnostics mgr_cpu_bulk_copy_diagnostics;
}

namespace {

// Lifted SSE arithmetic uses ordinary host scalar/vector FP instructions.
// Keep its rounding and sticky flags local to this Unix entry instead of
// borrowing the Wine/FEX caller's host FP environment. Initially selected only
// for the separately oracle-verified coarse DSP kernel.
class DspFloatingEnvironment {
 public:
  explicit DspFloatingEnvironment(State &state, uint32_t pc) : state_(state) {
    if (pc != 0x0141ad60) return;
    active_ = true;
    // The actual FEX CPUID model advertises FDP_EXCPTN_ONLY and deprecated
    // CS/DS fields. Original Intel execution with nonzero incoming FOP/FDP
    // confirms this masked, nonexceptional kernel preserves those fields.
    // Remill still needs its per-instruction FOP internally for SoftFloat;
    // restore the incoming visible metadata only after the kernel completes.
    preserve_x87_metadata_ = (state.x87.fxsave.cwd.flat & 0x3f) == 0x3f &&
                             !(state.x87.fxsave.swd.flat & 0x80);
    fop_ = state.x87.fxsave.fop;
    data_pointer_ = state.x87.fxsave.dp;
    code_selector_ = state.x87.fxsave.cs.flat;
    data_selector_ = state.x87.fxsave.ds.flat;
    __asm__ volatile("mrs %0, fpcr" : "=r"(fpcr_));
    __asm__ volatile("mrs %0, fpsr" : "=r"(fpsr_));
    const unsigned rounding = (state.x87.fxsave.mxcsr.flat >> 13) & 3;
    constexpr unsigned arm_rounding[] = {0, 2, 1, 3};
    uint64_t control = fpcr_ & ~((UINT64_C(3) << 22) | (UINT64_C(1) << 24) |
                                (UINT64_C(1) << 25) | UINT64_C(0x9f00));
    control |= uint64_t(arm_rounding[rounding]) << 22;
    __asm__ volatile("msr fpcr, %0\n\tmsr fpsr, xzr\n\tisb" :: "r"(control) : "memory");
  }
  ~DspFloatingEnvironment() {
    if (!active_) return;
    if (preserve_x87_metadata_) {
      state_.x87.fxsave.fop = fop_;
      state_.x87.fxsave.dp = data_pointer_;
      state_.x87.fxsave.cs.flat = code_selector_;
      state_.x87.fxsave.ds.flat = data_selector_;
    }
    uint64_t status;
    __asm__ volatile("mrs %0, fpsr" : "=r"(status));
    state_.x87.fxsave.mxcsr.flat |= uint32_t(status & 1) |
        uint32_t((status >> 6) & 2) | uint32_t((status << 1) & 0x3c);
    __asm__ volatile("msr fpcr, %0\n\tmsr fpsr, %1\n\tisb" ::
                     "r"(fpcr_), "r"(fpsr_) : "memory");
  }
 private:
  State &state_;
  uint64_t fpcr_ = 0, fpsr_ = 0;
  bool active_ = false;
  bool preserve_x87_metadata_ = false;
  uint32_t data_pointer_ = 0;
  uint16_t fop_ = 0, code_selector_ = 0, data_selector_ = 0;
};

bool native_crt_fastpath(State &cpu, uint32_t pc, Memory &runtime) {
  static const bool enabled = [] {
    const char *value = std::getenv("MGR_AOT_BULK_COPY");
    return !(value && std::strcmp(value, "0") == 0);
  }();
  if (!enabled || pc != 0x00fdbd90) return false;
  const uint32_t entry_stack = cpu.gpr.rsp.dword;
  if (!mgr::arm64::try_native_crt_move(cpu, pc, runtime)) {
    mgr_cpu_bulk_copy_diagnostics.declined.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  mgr_cpu_bulk_copy_diagnostics.calls.fetch_add(1, std::memory_order_relaxed);
  mgr_cpu_bulk_copy_diagnostics.bytes.fetch_add(
      runtime.guest.read<uint32_t>(entry_stack + 12), std::memory_order_relaxed);
  return true;
}

bool graphics_fastpath(State &cpu,uint32_t pc,Memory &runtime) {
  if(pc>=0x400000 && pc<0x25df000)return false;
  using Find=int(*)(uint32_t,MgrGraphicsGate*);
  using Call=int32_t(*)(MgrGraphicsCall*);
  struct Plugin { Find find=nullptr;Call call=nullptr; };
  static Plugin plugin=[] {
    Plugin result;const char *path=std::getenv("MGR_NATIVE_GRAPHICS_LIBRARY");
    if(!path||!*path)return result;
    void *library=dlopen(path,RTLD_NOW|RTLD_LOCAL);
    if(!library){std::fprintf(stderr,"[MGR native gate ERROR] %s\n",dlerror());return result;}
    result.find=reinterpret_cast<Find>(dlsym(library,"mgr_graphics_find_gate"));
    result.call=reinterpret_cast<Call>(dlsym(library,"mgr_graphics_native_call"));
    return result;
  }();
  if(!plugin.find||!plugin.call)return false;
  MgrGraphicsGate gate{};if(!plugin.find(pc,&gate))return false;
  if(gate.argc>MGR_GRAPHICS_MAX_ARGS)return false;
  uint32_t esp=cpu.gpr.rsp.dword;
  MgrGraphicsCall packet{};packet.version=MGR_GRAPHICS_ABI;
  packet.kind=gate.kind;packet.method=gate.method;packet.argc=gate.argc;
  for(uint32_t i=0;i<gate.argc;++i)packet.args[i]=runtime.guest.read<uint32_t>(esp+4+i*4);
  uint32_t next=runtime.guest.read<uint32_t>(esp);
  plugin.call(&packet);
  if(packet.flags&MGR_GFX_MAPPING_CHANGED)runtime.guest.refresh_direct_view_from_proc_maps();
  cpu.gpr.rax.dword=static_cast<uint32_t>(packet.result);
  cpu.gpr.rsp.dword=esp+4+gate.argc*4;
  cpu.gpr.rip.dword=next;
  return true;
}

int32_t ping(void *pointer) {
  auto *args=static_cast<WineUnixProbeArgs *>(pointer);
  if (!args || args->version!=WINE_UNIX_PROBE_ABI) return static_cast<int32_t>(0xc000000d);
  args->magic=WINE_UNIX_PROBE_MAGIC;
  std::fprintf(stderr,"[MGR Unix AOT] PE activation ping ABI=%u\n",args->version);
  return 0;
}

int32_t execute(void *pointer) {
  auto *args=static_cast<WineUnixProbeArgs *>(pointer);
  if (!args || args->version!=WINE_UNIX_PROBE_ABI || !args->context)
    return static_cast<int32_t>(0xc000000d);
  try {
    const uint32_t incoming_pc=args->pc;
    static bool reported=false;
    if(!reported){reported=true;std::fprintf(stderr,"[MGR Unix AOT] first execute pc=%08x\n",incoming_pc);}
    // Allocation and context conversion happen outside all lifted frames.
    // Reuse the thread's page table and State storage across ordinary yields.
    // Nested Unix entries get their own frame; the host mapping view is always
    // refreshed before executing, so this does not cache stale OS permissions.
    struct Frame {
      Memory memory{mgr::arm64::GuestMemory::Mode::DirectView};
      State state;
      bool busy=false;
    };
    thread_local std::unique_ptr<Frame> retained;
    if (!retained) retained=std::make_unique<Frame>();
    std::unique_ptr<Frame> nested;
    Frame *frame=retained.get();
    if (frame->busy) { nested=std::make_unique<Frame>(); frame=nested.get(); }
    frame->busy=true;
    struct Release { Frame *frame; ~Release(){frame->busy=false;} } release{frame};
    Memory *memory=&frame->memory;
    State *state=&frame->state;
    memory->dispatches=memory->reads=memory->writes=0;
    memory->status=0; memory->stopped_pc=0; memory->error[0]=0;
    std::memset(state,0,sizeof(State));
    static std::atomic<uint64_t> total_entries{0}, total_yields{0}, total_fallbacks{0}, total_dispatches{0};
    if (!__mgr_lookup(args->pc)) {
      total_fallbacks.fetch_add(1, std::memory_order_relaxed);
      static std::atomic<uint32_t> logged_missing{0};
      if (logged_missing.fetch_add(1, std::memory_order_relaxed) < 64)
        std::fprintf(stderr, "[MGR Unix AOT] missing pc=%08x\n", incoming_pc);
      return static_cast<int32_t>(0xc00000bb);
    }
    auto *context=reinterpret_cast<mgr::arm64::Wow64Context *>(static_cast<uintptr_t>(args->context));
    mgr::arm64::load_wow64_context(*state,*context,args->teb32);
    // Wine/FEX may revoke permissions during a yield. A cache-hit access cannot
    // detect that change, so refresh even when the previous snapshot exists.
    memory->guest.refresh_direct_view_from_proc_maps();
    memory->yield_external=true;
    memory->teb32=args->teb32;
    memory->external_fastpath=[](State &cpu,uint32_t pc,Memory &runtime) {
      return mgr::arm64::try_hot_dsp_neon(cpu,pc,runtime) ||
             native_crt_fastpath(cpu,pc,runtime) ||
             mgr::arm64::try_win32_thread_fastpath(cpu,runtime.guest,pc,runtime.teb32) || graphics_fastpath(cpu,pc,runtime);
    };
    memory->active_state=state;
    memory->return_boundary=memory->guest.read<uint32_t>(state->gpr.rsp.dword);
    memory->max_dispatches=1000000;
    args->yielded=0;
    {
      DspFloatingEnvironment floating_environment(*state, incoming_pc);
      if (setjmp(memory->escape)==0) {
        __mgr_dispatch(state,args->pc,memory);
        // A separately lifted return continuation can finish at its caller's
        // guest PC. Continue locally while a translated body exists there.
        while (state->gpr.rip.dword!=memory->return_boundary && __mgr_lookup(state->gpr.rip.dword))
          __mgr_dispatch(state,state->gpr.rip.dword,memory);
      }
    }
    if (memory->status!=0 && memory->status!=static_cast<int>(mgr::arm64::StopReason::Yielded)) {
      std::fprintf(stderr,"[MGR Unix AOT] stop=%d pc=%08x reason=%s\n",memory->status,memory->stopped_pc,memory->error);
      return static_cast<int32_t>(0xc0000001);
    }
    // Caller resumes the real Wine/FEX backend using this saved context.
    mgr::arm64::store_wow64_context(*state,*context);
    args->pc=state->gpr.rip.dword;
    args->yielded=memory->status==static_cast<int>(mgr::arm64::StopReason::Yielded);
    const uint64_t e = total_entries.fetch_add(1, std::memory_order_relaxed) + 1;
    if (args->yielded) total_yields.fetch_add(1, std::memory_order_relaxed);
    const uint64_t d = total_dispatches.fetch_add(memory->dispatches, std::memory_order_relaxed) + memory->dispatches;
    if (e <= 10 || (e % 10000) == 0) {
      std::fprintf(stderr,
                   "[MGR Unix AOT STATS] entries=%llu yields=%llu fallbacks=%llu dispatches=%llu last_pc=%08x next=%08x yielded=%u\n",
                   static_cast<unsigned long long>(e),
                   static_cast<unsigned long long>(total_yields.load(std::memory_order_relaxed)),
                   static_cast<unsigned long long>(total_fallbacks.load(std::memory_order_relaxed)),
                   static_cast<unsigned long long>(d),
                   incoming_pc, args->pc, args->yielded);
    }
    const char *trace=std::getenv("MGR_TRACE_AOT");
    if (trace && *trace) {
      std::fprintf(stderr,"[MGR Unix AOT] entry=%08x next=%08x esp=%08x eax=%08x ebx=%08x ecx=%08x esi=%08x dispatches=%llu status=%d top=%08x\n",
                   incoming_pc,context->Eip,context->Esp,context->Eax,context->Ebx,context->Ecx,context->Esi,
                   static_cast<unsigned long long>(memory->dispatches),memory->status,
                   memory->guest.accessible(context->Esp,4,mgr::arm64::GuestPermission::Read)?memory->guest.read<uint32_t>(context->Esp):0);
    }
    args->magic=WINE_UNIX_PROBE_MAGIC;
    return 0;
  } catch (const std::exception &error) {
    std::fprintf(stderr,"[MGR Unix AOT] adapter error: %s\n",error.what());
    return static_cast<int32_t>(0xc0000001);
  }
}
}
extern "C" {
using UnixEntry=int32_t (*)(void *);
__attribute__((visibility("default"))) UnixEntry __wine_unix_call_funcs[]={ping,execute};
}
