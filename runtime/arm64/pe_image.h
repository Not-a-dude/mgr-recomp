#pragma once

#include "guest_memory.h"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace mgr::arm64 {

inline constexpr std::string_view kPinnedGameSha256 =
    "7174741f46ab4c222304b0f1b9291a2281d53368016347e65d2ea404ff07ad34";

struct PeSection {
  std::string name;
  uint32_t address;
  uint32_t virtual_size;
  uint32_t raw_size;
  uint32_t characteristics;
};

struct PeImport {
  std::string module;
  std::string name;
  uint16_t ordinal = 0;
  bool by_ordinal = false;
  bool delay_load = false;
  uint32_t iat_address = 0;
};

struct PeTls {
  bool present = false;
  uint32_t template_address = 0;
  uint32_t template_size = 0;
  uint32_t zero_fill = 0;
  uint32_t index_address = 0;
  uint32_t alignment = 0;
  std::vector<uint32_t> callbacks;
};

class PeImage {
 public:
  static PeImage load(const std::filesystem::path &path, GuestMemory &memory,
                       uint32_t requested_base = 0,
                       std::string_view expected_sha256 = kPinnedGameSha256);

  uint32_t image_base() const { return image_base_; }
  uint32_t preferred_base() const { return preferred_base_; }
  uint32_t image_size() const { return image_size_; }
  uint32_t entry_point() const { return entry_point_; }
  uint32_t stack_reserve() const { return stack_reserve_; }
  uint32_t stack_commit() const { return stack_commit_; }
  const std::string &sha256() const { return sha256_; }
  const std::vector<PeSection> &sections() const { return sections_; }
  const std::vector<PeImport> &imports() const { return imports_; }
  const PeTls &tls() const { return tls_; }

 private:
  uint32_t image_base_ = 0;
  uint32_t preferred_base_ = 0;
  uint32_t image_size_ = 0;
  uint32_t entry_point_ = 0;
  uint32_t stack_reserve_ = 0;
  uint32_t stack_commit_ = 0;
  std::string sha256_;
  std::vector<PeSection> sections_;
  std::vector<PeImport> imports_;
  PeTls tls_;
};

}  // namespace mgr::arm64
