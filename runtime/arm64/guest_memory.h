#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

namespace mgr::arm64 {

enum class GuestPermission : uint8_t {
  None = 0,
  Read = 1,
  Write = 2,
  Execute = 4,
};

constexpr GuestPermission operator|(GuestPermission left, GuestPermission right) {
  return static_cast<GuestPermission>(static_cast<uint8_t>(left) |
                                      static_cast<uint8_t>(right));
}

class GuestMemory {
 public:
  static constexpr uint64_t kAddressSpaceSize = uint64_t{1} << 32;
  // Reserved owns a private 4GiB arena. DirectView only observes mappings
  // owned by Wine (or another host); their lifetime and OS rights stay external.
  enum class Mode { Reserved, DirectView };

  explicit GuestMemory(Mode mode = Mode::Reserved);
  ~GuestMemory();
  GuestMemory(const GuestMemory &) = delete;
  GuestMemory &operator=(const GuestMemory &) = delete;

  size_t page_size() const { return page_size_; }
  uint8_t *base() const { return base_; }
  Mode mode() const { return mode_; }

  // Region starts must be page-aligned. Lengths are rounded up to host pages.
  void map_zeroed(uint32_t address, size_t length, GuestPermission permissions);
  void protect(uint32_t address, size_t length, GuestPermission permissions);
  void unmap(uint32_t address, size_t length);

  // DirectView notifications after successful host mapping/protection/unmap.
  // These update access-check metadata only and never change OS mappings.
  void observe_mapping(uint32_t address, size_t length, GuestPermission permissions);
  void observe_protection(uint32_t address, size_t length, GuestPermission permissions);
  void observe_unmapping(uint32_t address, size_t length);
  void clear_observed_mappings();
  // Refresh on every external entry unless host mapping changes are tracked.
  // Always reads fresh procfs bytes; an exact unchanged snapshot can reuse the
  // parsed table until a metadata notification or refresh failure invalidates it.
  // Metadata snapshot only: does not synchronize concurrent mmap/unmap owners.
  void refresh_direct_view_from_proc_maps();

  uint8_t *translate(uint32_t address, size_t length,
                     GuestPermission required = GuestPermission::Read) const;
  bool accessible(uint32_t address, size_t length, GuestPermission required) const;

  template <typename T> T read(uint32_t address) const {
    static_assert(std::is_trivially_copyable_v<T>, "Guest values must be byte-copyable");
    T value;
    std::memcpy(&value, translate(address, sizeof(T)), sizeof(T));
    return value;
  }

  template <typename T> void write(uint32_t address, const T &value) {
    static_assert(std::is_trivially_copyable_v<T>, "Guest values must be byte-copyable");
    std::memcpy(translate(address, sizeof(T), GuestPermission::Write), &value,
                sizeof(T));
  }

 private:
  size_t checked_region(uint32_t address, size_t length) const;
  void require_mode(Mode expected) const;
  Mode mode_;
  uint8_t *base_ = nullptr;
  size_t page_size_ = 0;
  std::vector<uint8_t> pages_;
  // Nonempty only while pages_ matches these exact parsed procfs bytes.
  std::vector<char> proc_maps_snapshot_;
};

}  // namespace mgr::arm64
