#include "runtime.h"

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <string>

int main(int argc, char **argv) {
  if (argc < 2 || argc > 4) {
    std::fprintf(stderr, "Usage: mgr-aarch64 GAME_EXE [ENTRY_HEX] [MAX_DISPATCHES]\n");
    return 64;
  }
  try {
    const auto executable = std::filesystem::absolute(argv[1]);
    auto memory = std::make_unique<Memory>();
    memory->image = mgr::arm64::PeImage::load(executable.string(), memory->guest);
    memory->windows = std::make_unique<mgr::arm64::Win32Bootstrap>(memory->guest, memory->image);
    memory->windows->set_executable_path(executable.string());
    memory->windows->install_imports();
    std::filesystem::current_path(executable.parent_path());
    uint32_t entry = argc >= 3 ? std::stoul(argv[2], nullptr, 16) : memory->image.entry_point();
    if (argc == 4) memory->max_dispatches = std::stoull(argv[3]);
    auto owned_state = std::make_unique<State>();
    State &state = *owned_state;
    mgr::arm64::initialize_state(*memory, state, entry);
    std::fprintf(stderr, "CPU port PE entry=%08x image=%08x imports=%zu state_bytes=%zu\n",
                 entry, memory->image.image_base(), memory->image.imports().size(), sizeof(State));
    if (setjmp(memory->escape) == 0) {
      const uint32_t entry_stack = state.gpr.rsp.dword;
      for (auto callback : memory->image.tls().callbacks) {
        state.gpr.rsp.dword = entry_stack;
        memory->guest.write<uint32_t>(entry_stack, mgr::arm64::kExitPc);
        memory->guest.write<uint32_t>(state.gpr.rsp.dword + 4, memory->image.image_base());
        memory->guest.write<uint32_t>(state.gpr.rsp.dword + 8, 1);
        memory->guest.write<uint32_t>(state.gpr.rsp.dword + 12, 0);
        __mgr_dispatch(&state, callback, memory.get());
      }
      state.gpr.rsp.dword = entry_stack;
      memory->guest.write<uint32_t>(entry_stack, mgr::arm64::kExitPc);
      __mgr_dispatch(&state, entry, memory.get());
      memory->status = 0;
      memory->exit_code = state.gpr.rax.dword;
    }
    std::fprintf(stderr, "STOP status=%d pc=%08x eax=%08x esp=%08x dispatches=%llu reads=%llu writes=%llu reason=%s\n",
                 memory->status, memory->stopped_pc, state.gpr.rax.dword, state.gpr.rsp.dword,
                 static_cast<unsigned long long>(memory->dispatches),
                 static_cast<unsigned long long>(memory->reads),
                 static_cast<unsigned long long>(memory->writes), memory->error);
    return memory->status;
  } catch (const std::exception &error) {
    std::fprintf(stderr, "aarch64 loader error: %s\n", error.what());
    return 65;
  }
}
