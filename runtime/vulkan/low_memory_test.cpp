#include "low_memory.h"
#include <cstring>
#include <iostream>
#include <limits>
#include <string>

using mgr::vulkan::LowMemory;
namespace {
constexpr size_t mib = 1024 * 1024;

void require(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}

// Find an unused low arena without ever replacing an existing mapping. Release
// the probe so the allocator exercises its own real NOREPLACE mapping path.
uintptr_t unused_arena(size_t bytes) {
  for (uintptr_t p = 0x10000000; p < 0x68000000; p += 16 * mib) {
    void *probe = mmap(reinterpret_cast<void *>(p), bytes,
                       PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (probe == MAP_FAILED)
      continue;
    const bool exact = reinterpret_cast<uintptr_t>(probe) == p;
    munmap(probe, bytes);
    if (exact)
      return p;
  }
  throw std::runtime_error("No unused low address range for test");
}

// The process owns production mappings until exit. Tests release only mappings
// actually returned to this allocator, including when an assertion throws.
struct Arena : LowMemory {
  explicit Arena(size_t mappings)
      : LowMemory(unused_arena(mappings * mib + 4096)) {
    limit = cursor + mappings * mib + 4096;
  }
  ~Arena() {
    for (const auto &[p, size] : blocks)
      munmap(p, size);
  }
};

void account(const LowMemory &a) {
  uint64_t mapped = 0, used = a.available;
  for (const auto &[p, size] : a.blocks) {
    (void)p;
    mapped += size;
  }
  for (const auto &[p, size] : a.live) {
    (void)p;
    used += size;
  }
  for (const auto &[p, size] : a.free_ranges) {
    (void)p;
    used += size;
  }
  require(mapped == used, "Mapped memory disappeared from allocator accounting");
}

void tail_coalescing() {
  Arena a(1);
  const uint32_t first = a.allocate(16);
  a.release(first);
  require(a.allocate(mib) == first,
          "Released prefix and bump tail did not coalesce before mapping");
  require(a.blocks.size() == 1 && a.mapping_attempts == 1,
          "Coalesced allocation unnecessarily attempted another mapping");
  require(a.reclaimed_tail_bytes == mib - 16, "Wrong reclaimed tail size");
  account(a);
}

// Historical control: the old algorithm replaced the active bump tail without
// making it a free range. Model that single old transition with the same mapping
// and free-range operations, so the bounded churn can distinguish the defect.
uint32_t historical_allocate(Arena &a, size_t bytes) {
  bool reusable = false;
  for (const auto &[p, size] : a.free_ranges) {
    (void)p;
    reusable |= size >= bytes;
  }
  if (!reusable && bytes > a.available) {
    a.block = nullptr;
    a.available = 0;
  }
  return a.allocate(bytes);
}

void bounded_churn() {
  {
    Arena old(2);
    historical_allocate(old, 16);
    const auto large = historical_allocate(old, mib);
    old.release(large);
    historical_allocate(old, 16);
    bool exhausted = false;
    try {
      historical_allocate(old, mib);
    } catch (const std::runtime_error &e) {
      exhausted = std::string(e.what()).starts_with(
          "Low32 graphics allocation exhausted");
    }
    require(exhausted, "Historical abandoned-tail control unexpectedly survived");
  }
  Arena a(2);
  for (unsigned iteration = 0; iteration < 4096; ++iteration) {
    const auto small = a.allocate(16);
    std::memset(reinterpret_cast<void *>(uintptr_t(small)), 0x6a, 16);
    const auto large = a.allocate(mib);
    std::memset(reinterpret_cast<void *>(uintptr_t(large)), 0xc3, mib);
    a.release(large);
    account(a);
  }
  require(a.blocks.size() == 2 && a.mapping_attempts == 2,
          "Churn consumed more than two mappings");
  for (const auto &[p, size] : a.live) {
    require(size == 16, "Unexpected retained allocation size");
    for (size_t i = 0; i < size; ++i)
      require(reinterpret_cast<const uint8_t *>(uintptr_t(p))[i] == 0x6a,
              "Large allocation overwrote a live small object");
  }
}

void collisions_and_live_exhaustion() {
  Arena a(2);
  void *occupied = mmap(reinterpret_cast<void *>(a.cursor), mib,
                        PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  require(occupied != MAP_FAILED &&
              reinterpret_cast<uintptr_t>(occupied) == a.cursor,
          "Could not create collision fixture");
  struct Cleanup {
    void *p;
    ~Cleanup() { munmap(p, mib); }
  } cleanup{occupied};
  std::memset(occupied, 0x5b, mib);
  const uint32_t live = a.allocate(mib);
  require(uintptr_t(live) == reinterpret_cast<uintptr_t>(occupied) + mib,
          "Allocator failed to skip occupied candidate");
  require(a.mapping_attempts == 2 && a.mapping_collisions == 1 &&
              a.mapping_errors == 0,
          "Mapping collision accounting is wrong");
  std::string failure;
  try {
    a.allocate(17);
  } catch (const std::runtime_error &e) {
    failure = e.what();
  }
  for (const char *field : {
           "req=0x20", "mapped=0x100000", "live=0x100000", "free=0x0",
           "largest=0x0", "discarded_tail=0x0", "attempts=2", "collisions=1",
           "allocations=1 blocks=1"})
    require(failure.find(field) != std::string::npos,
            "Exhaustion diagnostic lacks expected pressure/collision statistics");
  std::cout << failure << '\n';
  for (size_t i = 0; i < mib; ++i)
    require(static_cast<const uint8_t *>(occupied)[i] == 0x5b,
            "NOREPLACE collision damaged an existing mapping");
  a.release(live);
  require(a.allocate(mib) == live,
          "Free block not reusable after mapping cursor exhaustion");
  account(a);
}

void allocation_sizes() {
  Arena a(1);
  const auto zero = a.allocate(0), one = a.allocate(1), odd = a.allocate(17);
  require(a.live.at(zero) == 16 && a.live.at(one) == 16 &&
              a.live.at(odd) == 32,
          "Guest allocation alignment or zero-size contract changed");
  for (const size_t bytes : {size_t(0x20000001),
                             std::numeric_limits<size_t>::max()}) {
    bool rejected = false;
    try {
      a.allocate(bytes);
    } catch (const std::runtime_error &e) {
      rejected = std::string(e.what()) == "Native guest allocation too large";
    }
    require(rejected, "Oversized allocation wrapped into a small allocation");
  }
  account(a);
}
} // namespace

int main() {
  try {
    tail_coalescing();
    bounded_churn();
    collisions_and_live_exhaustion();
    allocation_sizes();
    std::cout << "Low32: tail coalescing/retry, historical failure control, "
                 "4096-iteration bounded churn, collision preservation, "
                 "live-exhaustion diagnostics and release/reuse: PASS\n";
  } catch (const std::exception &e) {
    std::cerr << "Low32 test: " << e.what() << '\n';
    return 1;
  }
}
