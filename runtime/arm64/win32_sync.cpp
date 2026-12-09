#include "win32_sync.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <set>
#include <stdexcept>

namespace mgr::arm64 {
namespace {

constexpr uint32_t kWaitFailed = 0xffffffff;
constexpr uint32_t kWaitTimeout = 258;
constexpr uint32_t kInfinite = 0xffffffff;

struct ApiError : std::runtime_error {
  uint32_t code;
  explicit ApiError(uint32_t value) : std::runtime_error("Win32 synchronization error"), code(value) {}
};

// The remaining CP1251 and CP1252 bytes map arithmetically. These entries
// match the bootstrap's single-byte Windows code-page tables.
constexpr uint16_t kCodepage1251[] = {
    0x0402, 0x0403, 0x201a, 0x0453, 0x201e, 0x2026, 0x2020, 0x2021,
    0x20ac, 0x2030, 0x0409, 0x2039, 0x040a, 0x040c, 0x040b, 0x040f,
    0x0452, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014,
    0x0098, 0x2122, 0x0459, 0x203a, 0x045a, 0x045c, 0x045b, 0x045f,
    0x00a0, 0x040e, 0x045e, 0x0408, 0x00a4, 0x0490, 0x00a6, 0x00a7,
    0x0401, 0x00a9, 0x0404, 0x00ab, 0x00ac, 0x00ad, 0x00ae, 0x0407,
    0x00b0, 0x00b1, 0x0406, 0x0456, 0x0491, 0x00b5, 0x00b6, 0x00b7,
    0x0451, 0x2116, 0x0454, 0x00bb, 0x0458, 0x0405, 0x0455, 0x0457,
};
constexpr uint16_t kCodepage1252[] = {
    0x20ac, 0x0081, 0x201a, 0x0192, 0x201e, 0x2026, 0x2020, 0x2021,
    0x02c6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008d, 0x017d, 0x008f,
    0x0090, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014,
    0x02dc, 0x2122, 0x0161, 0x203a, 0x0153, 0x009d, 0x017e, 0x0178,
};

int64_t signed_long(uint32_t value) {
  return value <= 0x7fffffff ? value : static_cast<int64_t>(value) - 0x100000000LL;
}

}  // namespace

Win32Sync::Win32Sync(GuestMemory &memory, std::function<void(uint32_t)> set_last_error)
    : memory_(memory), error_(std::move(set_last_error)) {}

void Win32Sync::setACP(uint32_t codepage) {
  if (codepage != 1251 && codepage != 1252 && codepage != 65001) {
    throw std::invalid_argument("Unsupported synchronization object ANSI code page");
  }
  std::lock_guard<std::mutex> lock(mutex_);
  codepage_ = codepage;
}

std::optional<unsigned> Win32Sync::argument_count(const std::string &name) {
  if (name == "CreateEventA" || name == "CreateEventW" ||
      name == "CreateSemaphoreA" || name == "CreateSemaphoreW") return 4;
  if (name == "SetEvent" || name == "ResetEvent" || name == "CloseHandle") return 1;
  if (name == "ReleaseSemaphore") return 3;
  if (name == "WaitForSingleObject") return 2;
  if (name == "WaitForMultipleObjectsEx") return 5;
  return std::nullopt;
}

uint32_t Win32Sync::guest_word(uint64_t address) const {
  if (address + 4 > GuestMemory::kAddressSpaceSize ||
      !memory_.accessible(static_cast<uint32_t>(address), 4, GuestPermission::Read)) {
    throw ApiError(998);
  }
  return memory_.read<uint32_t>(static_cast<uint32_t>(address));
}

std::u16string Win32Sync::object_name(uint32_t address, bool wide) const {
  if (!address) return {};
  uint64_t cursor = address;
  const auto byte = [&]() -> uint8_t {
    if (cursor >= GuestMemory::kAddressSpaceSize ||
        !memory_.accessible(static_cast<uint32_t>(cursor), 1, GuestPermission::Read)) {
      throw ApiError(998);
    }
    return memory_.read<uint8_t>(static_cast<uint32_t>(cursor++));
  };
  const auto word = [&]() -> uint16_t {
    const uint16_t low = byte();
    return low | static_cast<uint16_t>(byte()) << 8;
  };
  std::u16string result;
  for (;;) {
    uint32_t character = wide ? word() : byte();
    if (!character) return result;
    if (wide) {
      if (character >= 0xdc00 && character <= 0xdfff) throw ApiError(1113);
      if (character >= 0xd800 && character <= 0xdbff) {
        const uint16_t low = word();
        if (low < 0xdc00 || low > 0xdfff) throw ApiError(1113);
        result.push_back(static_cast<char16_t>(character));
        character = low;
      }
    } else if (character >= 128 && codepage_ == 65001) {
      unsigned remaining = 0;
      uint32_t minimum = 0;
      if ((character & 0xe0) == 0xc0) { character &= 31; remaining = 1; minimum = 0x80; }
      else if ((character & 0xf0) == 0xe0) { character &= 15; remaining = 2; minimum = 0x800; }
      else if ((character & 0xf8) == 0xf0) { character &= 7; remaining = 3; minimum = 0x10000; }
      else throw ApiError(1113);
      for (unsigned i = 0; i < remaining; ++i) {
        const uint8_t next = byte();
        if ((next & 0xc0) != 0x80) throw ApiError(1113);
        character = (character << 6) | (next & 63);
      }
      if (character < minimum || character > 0x10ffff ||
          (character >= 0xd800 && character <= 0xdfff)) throw ApiError(1113);
      if (character > 0xffff) {
        character -= 0x10000;
        result.push_back(static_cast<char16_t>(0xd800 + (character >> 10)));
        character = 0xdc00 + (character & 1023);
      }
    } else if (character >= 128 && codepage_ == 1251) {
      character = character < 192 ? kCodepage1251[character - 128] : character + 0x350;
    } else if (character >= 128 && character < 160 && codepage_ == 1252) {
      character = kCodepage1252[character - 128];
    }
    result.push_back(static_cast<char16_t>(character));
    if (result.size() > 260) throw ApiError(206);
  }
}

bool Win32Sync::own_handle(uint32_t handle) {
  return handle >= 0xd0000000 && handle < 0xe0000000;
}

uint32_t Win32Sync::new_handle(const std::shared_ptr<Object> &object) {
  if (next_handle_ == 0xe0000000) throw ApiError(8);
  const uint32_t handle = next_handle_;
  handles_.emplace(handle, object);
  ++next_handle_;
  return handle;
}

void Win32Sync::erase_unused_name(const std::shared_ptr<Object> &object) {
  if (!object->name.empty() && object.use_count() == 1) names_.erase(object->name);
}

uint32_t Win32Sync::create(Kind kind, const std::vector<uint32_t> &args, bool wide) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (args[0]) {
    if (guest_word(args[0]) != 12) throw ApiError(87);
    if (guest_word(static_cast<uint64_t>(args[0]) + 4)) {
      throw std::runtime_error("Synchronization object security descriptors are not implemented");
    }
    (void)guest_word(static_cast<uint64_t>(args[0]) + 8);
  }
  const auto name = object_name(args[3], wide);
  if (!name.empty()) {
    const auto found = names_.find(name);
    if (found != names_.end()) {
      if (auto object = found->second.lock()) {
        if (object->kind != kind) throw ApiError(6);
        const uint32_t handle = new_handle(object);
        error_(183);
        return handle;
      }
      names_.erase(found);
    }
  }
  const int64_t initial = signed_long(args[1]);
  const int64_t maximum = signed_long(args[2]);
  if (kind == Kind::Semaphore && (initial < 0 || maximum <= 0 || initial > maximum)) {
    throw ApiError(87);
  }
  auto object = std::make_shared<Object>();
  object->kind = kind;
  object->name = name;
  object->manual_reset = kind == Kind::Event && args[1] != 0;
  object->signaled = kind == Kind::Event && args[2] != 0;
  object->count = kind == Kind::Semaphore ? static_cast<int32_t>(initial) : 0;
  object->maximum = kind == Kind::Semaphore ? static_cast<int32_t>(maximum) : 0;
  const uint32_t handle = new_handle(object);
  try {
    if (!name.empty()) names_[name] = object;
  } catch (...) {
    handles_.erase(handle);
    throw;
  }
  error_(0);
  return handle;
}

bool Win32Sync::signaled(const Object &object) {
  return object.kind == Kind::Event ? object.signaled : object.count > 0;
}

void Win32Sync::consume(Object &object) {
  if (object.kind == Kind::Semaphore) --object.count;
  else if (!object.manual_reset) object.signaled = false;
}

std::optional<uint32_t> Win32Sync::wait(const std::vector<uint32_t> &handles,
                                        bool all, uint32_t timeout) {
  std::unique_lock<std::mutex> lock(mutex_);
  std::vector<std::shared_ptr<Object>> objects;
  std::set<uint32_t> unique_handles;
  std::set<const Object *> unique_objects;
  for (uint32_t handle : handles) {
    if (!unique_handles.insert(handle).second) throw ApiError(87);
    const auto found = handles_.find(handle);
    if (found == handles_.end()) {
      if (!own_handle(handle)) return std::nullopt;
      throw ApiError(6);
    }
    if (all && !unique_objects.insert(found->second.get()).second) throw ApiError(87);
    objects.push_back(found->second);
  }
  const auto acquire = [&]() -> std::optional<uint32_t> {
    if (all) {
      if (std::all_of(objects.begin(), objects.end(), [](const auto &object) { return signaled(*object); })) {
        for (auto &object : objects) consume(*object);
        return 0;
      }
    } else {
      for (size_t i = 0; i < objects.size(); ++i) {
        if (signaled(*objects[i])) {
          consume(*objects[i]);
          return static_cast<uint32_t>(i);
        }
      }
    }
    return std::nullopt;
  };
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
  bool timed_out = false;
  for (;;) {
    if (auto result = acquire()) return result;
    if (timeout == 0 || timed_out) return kWaitTimeout;
    if (timeout == kInfinite) changed_.wait(lock);
    else timed_out = changed_.wait_until(lock, deadline) == std::cv_status::timeout;
  }
}

std::optional<uint32_t> Win32Sync::invoke(const std::string &name,
                                          const std::vector<uint32_t> &args) {
  const auto count = argument_count(name);
  if (!count) return std::nullopt;
  if (args.size() != *count) throw std::invalid_argument("Invalid Win32 synchronization argument count");
  const bool is_wait = name == "WaitForSingleObject" || name == "WaitForMultipleObjectsEx";
  try {
    if (name == "CreateEventA" || name == "CreateEventW") {
      return create(Kind::Event, args, name.back() == 'W');
    }
    if (name == "CreateSemaphoreA" || name == "CreateSemaphoreW") {
      return create(Kind::Semaphore, args, name.back() == 'W');
    }
    if (name == "WaitForSingleObject") return wait({args[0]}, false, args[1]);
    if (name == "WaitForMultipleObjectsEx") {
      if (args[4]) throw std::runtime_error("Alertable Win32 waits require guest APC delivery");
      if (args[0] == 0 || args[0] > 64) throw ApiError(87);
      std::vector<uint32_t> handles;
      for (uint32_t i = 0; i < args[0]; ++i) handles.push_back(guest_word(uint64_t{args[1]} + i * 4));
      return wait(handles, args[2] != 0, args[3]);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = handles_.find(args[0]);
    if (found == handles_.end()) {
      if (name == "CloseHandle" && !own_handle(args[0])) return std::nullopt;
      throw ApiError(6);
    }
    auto object = found->second;
    if (name == "CloseHandle") {
      handles_.erase(found);
      erase_unused_name(object);
      return 1;
    }
    if (name == "ReleaseSemaphore") {
      if (object->kind != Kind::Semaphore) throw ApiError(6);
      const int64_t release = signed_long(args[1]);
      if (release <= 0) throw ApiError(87);
      if (release > object->maximum - object->count) throw ApiError(298);
      if (args[2]) {
        if (!memory_.accessible(args[2], 4, GuestPermission::Write)) throw ApiError(998);
        memory_.write<uint32_t>(args[2], static_cast<uint32_t>(object->count));
      }
      object->count += static_cast<int32_t>(release);
    } else {
      if (object->kind != Kind::Event) throw ApiError(6);
      object->signaled = name == "SetEvent";
    }
    changed_.notify_all();
    return 1;
  } catch (const ApiError &error) {
    error_(error.code);
    return is_wait ? kWaitFailed : 0;
  } catch (const std::bad_alloc &) {
    error_(8);
    return is_wait ? kWaitFailed : 0;
  }
}

}  // namespace mgr::arm64
