#pragma once

#include "guest_memory.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace mgr::arm64 {

class Win32Files {
 public:
  Win32Files(GuestMemory &, std::function<void(uint32_t)> set_last_error);
  ~Win32Files();
  Win32Files(const Win32Files &) = delete;
  Win32Files &operator=(const Win32Files &) = delete;

  void set_executable_path(const std::string &path);
  void setACP(uint32_t codepage);
  static std::optional<unsigned> argument_count(const std::string &name);
  std::optional<uint32_t> invoke(const std::string &name, const std::vector<uint32_t> &arguments);

 private:
  struct File {
    int descriptor;
    uint32_t access;
    uint32_t sharing;
    std::filesystem::path path;
  };
  struct Search {
    std::vector<std::filesystem::path> matches;
    size_t next;
  };

  std::string string(uint32_t address, bool wide = false) const;
  std::filesystem::path path(uint32_t address, bool wide = false) const;
  std::string ansi(const std::string &utf8) const;
  uint32_t handle();
  uint32_t create_file(const std::vector<uint32_t> &, bool wide);
  void write_find_data(uint32_t address, const std::filesystem::path &) const;
  void check_sharing(const std::filesystem::path &, uint32_t access, uint32_t sharing) const;
  void check_delete_sharing(const std::filesystem::path &) const;
  uint32_t execute(const std::string &, const std::vector<uint32_t> &);

  GuestMemory &memory_;
  std::function<void(uint32_t)> error_;
  std::filesystem::path current_directory_;
  uint32_t codepage_ = 1252;
  uint32_t next_handle_ = 0xe0000000;
  std::map<uint32_t, File> files_;
  std::map<uint32_t, Search> searches_;
  std::mutex mutex_;
};

}  // namespace mgr::arm64
