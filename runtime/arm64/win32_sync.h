#pragma once

#include "guest_memory.h"

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace mgr::arm64 {

class Win32Sync {
 public:
  Win32Sync(GuestMemory &, std::function<void(uint32_t)> set_last_error);
  Win32Sync(const Win32Sync &) = delete;
  Win32Sync &operator=(const Win32Sync &) = delete;

  void setACP(uint32_t codepage);
  static std::optional<unsigned> argument_count(const std::string &name);
  std::optional<uint32_t> invoke(const std::string &name, const std::vector<uint32_t> &arguments);

 private:
  enum class Kind { Event, Semaphore };
  struct Object {
    Kind kind;
    std::u16string name;
    bool manual_reset = false;
    bool signaled = false;
    int32_t count = 0;
    int32_t maximum = 0;
  };

  std::u16string object_name(uint32_t address, bool wide) const;
  uint32_t guest_word(uint64_t address) const;
  uint32_t create(Kind kind, const std::vector<uint32_t> &, bool wide);
  uint32_t new_handle(const std::shared_ptr<Object> &);
  void erase_unused_name(const std::shared_ptr<Object> &);
  std::optional<uint32_t> wait(const std::vector<uint32_t> &, bool all, uint32_t timeout);
  static bool signaled(const Object &);
  static void consume(Object &);
  static bool own_handle(uint32_t);

  GuestMemory &memory_;
  std::function<void(uint32_t)> error_;
  uint32_t codepage_ = 1252;
  uint32_t next_handle_ = 0xd0000000;
  std::map<uint32_t, std::shared_ptr<Object>> handles_;
  std::map<std::u16string, std::weak_ptr<Object>> names_;
  std::mutex mutex_;
  std::condition_variable changed_;
};

}  // namespace mgr::arm64
