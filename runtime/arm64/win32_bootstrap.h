#pragma once

#include "guest_memory.h"
#include "pe_image.h"
#include "win32_files.h"
#include "win32_sync.h"

#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

struct State;

namespace mgr::arm64 {

class Win32Bootstrap {
 public:
  Win32Bootstrap(GuestMemory &memory, const PeImage &image);
  void install_imports();
  bool handles(uint32_t pc) const;
  void invoke(State &state, uint32_t pc);
  void set_executable_path(std::string path);

 private:
  struct Import {
    std::string module;
    std::string name;
  };
  struct Allocation {
    uint32_t region;
    uint32_t mapped_size;
    uint32_t requested_size;
    uint32_t heap;
    uint32_t protection;
  };
  uint32_t import_thunk(const std::string &module, const std::string &name);
  std::string guest_string(uint32_t address, bool wide = false) const;
  uint32_t allocate(uint32_t size, uint32_t heap, bool zero);
  uint32_t execute(const Import &import, const std::vector<uint32_t> &args);
  uint32_t argument_count(const Import &import) const;
  void set_last_error(uint32_t value);
  void initialize_process_strings();

  GuestMemory &memory_;
  const PeImage &image_;
  Win32Files files_;
  Win32Sync sync_;
  std::unordered_map<uint32_t, Import> imports_;
  std::unordered_map<std::string, uint32_t> names_;
  std::map<uint32_t, Allocation> allocations_;
  std::unordered_map<uint32_t, bool> heaps_;
  std::unordered_map<uint32_t, uint32_t> tls_;
  std::unordered_map<uint32_t, uint32_t> fls_;
  std::unordered_map<uint32_t, uint32_t> fls_callbacks_;
  uint32_t next_thunk_ = 0xff000000;
  uint32_t next_heap_ = 0x30000000;
  uint32_t next_virtual_ = 0x40000000;
  uint32_t next_heap_handle_ = 0x10000;
  uint32_t last_error_ = 0;
  uint32_t unhandled_filter_ = 0;
  uint32_t command_line_ = 0;
  uint32_t command_line_wide_ = 0;
  uint32_t environment_wide_ = 0;
  uint32_t ansi_codepage_ = 1252;
  uint32_t oem_codepage_ = 437;
  std::string executable_path_;
  std::vector<std::string> profile_environment_;
  bool installed_ = false;
};

}  // namespace mgr::arm64
