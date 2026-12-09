#pragma once

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <map>
#include <stdexcept>
#include <sys/mman.h>
#include <utility>
#include <vector>

namespace mgr::vulkan {

// Guest-visible graphics allocations must remain representable as PE32 pointers.
// Host owns this allocator for the process lifetime; mappings are not relocated.
struct LowMemory {
  uintptr_t cursor = 0x30000000;
  uint8_t *block = nullptr;
  size_t available = 0;
  uint64_t epoch = 0;
  std::vector<std::pair<void *, size_t>> blocks;
  std::map<uint32_t, size_t> live, free_ranges;

  // A smaller arena is useful for deterministic exhaustion/reuse tests.
  explicit LowMemory(uintptr_t begin = 0x30000000,
                     uintptr_t end = 0x70000000)
      : cursor(begin), limit(end) {
    if (!begin || begin >= end || end > uint64_t(UINT32_MAX) + 1)
      throw std::invalid_argument("Invalid Low32 graphics arena");
  }

  uint32_t allocate(size_t bytes) {
    if (bytes > 0x20000000)
      throw std::runtime_error("Native guest allocation too large");
    if (!bytes)
      bytes = 16;
    bytes = (bytes + 15) & ~size_t(15);
    if (uint32_t p = take_free(bytes))
      return p;
    if (bytes > available) {
      // The former bump block is still mapped. Keep its unused tail available
      // for later allocations, including coalescing with released neighbours.
      if (available) {
        add_free(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(block)),
                 available);
        reclaimed_tail_bytes += available;
      }
      block = nullptr;
      available = 0;
      if (uint32_t p = take_free(bytes))
        return p;

      size_t size =
          std::max(size_t(1024 * 1024), (bytes + 65535) & ~size_t(65535));
      void *mapping = MAP_FAILED;
      // Retain the original strict arena bound and never replace another map.
      while (cursor < limit && size < limit - cursor) {
        const uintptr_t candidate = cursor;
        ++mapping_attempts;
        mapping =
            mmap(reinterpret_cast<void *>(candidate), size,
                 PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        cursor += size;
        if (mapping == MAP_FAILED) {
          last_mapping_errno = errno;
          if (errno == EEXIST)
            ++mapping_collisions;
          else
            ++mapping_errors;
          continue;
        }
        // Older kernels can ignore an unknown NOREPLACE flag and return a hint
        // elsewhere. Never expose such a mapping as an unchecked guest pointer.
        if (reinterpret_cast<uintptr_t>(mapping) != candidate) {
          munmap(mapping, size);
          mapping = MAP_FAILED;
          last_mapping_errno = EOPNOTSUPP;
          ++mapping_errors;
          continue;
        }
        break;
      }
      if (mapping == MAP_FAILED)
        exhausted(bytes);
      try {
        blocks.emplace_back(mapping, size);
      } catch (...) {
        munmap(mapping, size);
        throw;
      }
      block = static_cast<uint8_t *>(mapping);
      available = size;
      ++epoch;
    }
    auto result = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(block));
    live[result] = bytes;
    block += bytes;
    available -= bytes;
    return result;
  }

  void release(uint32_t p) {
    auto allocation = live.find(p);
    if (allocation == live.end())
      return;
    size_t size = allocation->second;
    live.erase(allocation);
    add_free(p, size);
  }

  uintptr_t limit;
  uint64_t reclaimed_tail_bytes = 0;
  uint64_t mapping_attempts = 0, mapping_collisions = 0, mapping_errors = 0;
  int last_mapping_errno = 0;

private:
  uint32_t take_free(size_t bytes) {
    for (auto it = free_ranges.begin(); it != free_ranges.end(); ++it)
      if (it->second >= bytes) {
        uint32_t p = it->first;
        size_t left = it->second - bytes;
        live[p] = bytes;
        free_ranges.erase(it);
        if (left)
          free_ranges[p + bytes] = left;
        return p;
      }
    return 0;
  }

  void add_free(uint32_t p, size_t size) {
    auto next = free_ranges.lower_bound(p);
    if (next != free_ranges.begin()) {
      auto previous = std::prev(next);
      if (uint64_t(previous->first) + previous->second == p) {
        p = previous->first;
        size += previous->second;
        free_ranges.erase(previous);
      }
    }
    next = free_ranges.lower_bound(p);
    if (next != free_ranges.end() && uint64_t(p) + size == next->first) {
      size += next->second;
      free_ranges.erase(next);
    }
    free_ranges[p] = size;
  }

  [[noreturn]] void exhausted(size_t bytes) const {
    uint64_t mapped = 0, live_bytes = 0, free_bytes = available;
    size_t largest = available;
    for (const auto &[address, size] : blocks) {
      (void)address;
      mapped += size;
    }
    for (const auto &[address, size] : live) {
      (void)address;
      live_bytes += size;
    }
    for (const auto &[address, size] : free_ranges) {
      (void)address;
      free_bytes += size;
      largest = std::max(largest, size);
    }
    char message[640];
    std::snprintf(
        message, sizeof(message),
        "Low32 graphics allocation exhausted req=0x%zx mapped=0x%llx "
        "live=0x%llx free=0x%llx largest=0x%zx cursor=0x%llx limit=0x%llx "
        "tail=0x%zx reclaimed_tail=0x%llx discarded_tail=0x%llx "
        "attempts=%llu collisions=%llu map_errors=%llu last_errno=%d "
        "allocations=%zu blocks=%zu",
        bytes, static_cast<unsigned long long>(mapped),
        static_cast<unsigned long long>(live_bytes),
        static_cast<unsigned long long>(free_bytes), largest,
        static_cast<unsigned long long>(cursor),
        static_cast<unsigned long long>(limit), available,
        static_cast<unsigned long long>(reclaimed_tail_bytes),
        static_cast<unsigned long long>(mapped - live_bytes - free_bytes),
        static_cast<unsigned long long>(mapping_attempts),
        static_cast<unsigned long long>(mapping_collisions),
        static_cast<unsigned long long>(mapping_errors), last_mapping_errno,
        live.size(), blocks.size());
    throw std::runtime_error(message);
  }
};

} // namespace mgr::vulkan
