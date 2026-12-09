#include "guest_memory.h"

#include <cerrno>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <sys/mman.h>
#include <unistd.h>

using mgr::arm64::GuestMemory;
using mgr::arm64::GuestPermission;

static void check(bool result, const char* message) {
  if (!result) throw std::runtime_error(message);
}

template <typename F> static void rejects(F operation) {
  bool rejected = false;
  try { operation(); } catch (const std::exception&) { rejected = true; }
  check(rejected, "Expected rejected memory operation");
}

int main() {
  try {
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    const size_t length = page * 2;
    void* host = MAP_FAILED;
    uint32_t address = 0;
    for (uintptr_t candidate = 0x20000000; candidate < 0x30000000; candidate += 0x1000000) {
      host = mmap(reinterpret_cast<void*>(candidate), length, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
      if (host == MAP_FAILED) continue;
      if (reinterpret_cast<uintptr_t>(host) != candidate) {
        munmap(host, length);
        throw std::runtime_error("MAP_FIXED_NOREPLACE unsupported");
      }
      address = static_cast<uint32_t>(candidate);
      break;
    }
    check(host != MAP_FAILED, "Cannot allocate low-address host fixture");
    auto* words = static_cast<uint32_t*>(host);
    const auto rw = GuestPermission::Read | GuestPermission::Write;
    {
      GuestMemory memory(GuestMemory::Mode::DirectView);
      check(memory.base() == nullptr && memory.mode() == GuestMemory::Mode::DirectView,
            "Direct view must not reserve an arena");
      rejects([&] { memory.map_zeroed(address, length, rw); });
      rejects([&] { memory.protect(address, length, rw); });
      rejects([&] { memory.unmap(address, length); });
      rejects([&] { memory.observe_mapping(address + 1, length, rw); });
      rejects([&] { memory.observe_mapping(address, 0, rw); });
      rejects([&] { memory.observe_mapping(0xfffff000, 8192, rw); });
      rejects([&] { memory.observe_mapping(address, length, static_cast<GuestPermission>(8)); });
      memory.observe_mapping(address, length, rw);
      rejects([&] { memory.observe_mapping(address + page, page, rw); });
      check(memory.translate(address, length, rw) == host, "Direct address was offset");
      words[0] = 0x12345678;
      check(memory.read<uint32_t>(address) == words[0], "Host write not visible");
      memory.write<uint32_t>(address + 4, 0xdeadbeef);
      check(words[1] == 0xdeadbeef, "Guest write not visible to owner");
      // Metadata notifications must not mprotect the owner's writable pages.
      memory.observe_protection(address, page, GuestPermission::Read);
      rejects([&] { memory.write<uint32_t>(address, 0); });
      words[0] = 0x24681357;
      check(memory.read<uint32_t>(address) == words[0], "Observer altered host rights");
      check(!memory.accessible(address + page - 2, 4, GuestPermission::Write),
            "Cross-page access ignored first page rights");
      memory.observe_protection(address, page, GuestPermission::None);
      rejects([&] { memory.read<uint32_t>(address); });
      memory.observe_unmapping(address, page);
      rejects([&] { memory.observe_protection(address, length, rw); });
      check(memory.accessible(address + page, page, rw), "Failed protection changed other pages");
      rejects([&] { memory.translate(address, 4); });
      words[0] = 0xabcdef01;  // Metadata unmap cannot discard or protect owner bytes.
      memory.observe_mapping(address, page, rw);
      check(memory.read<uint32_t>(address) == 0xabcdef01, "Observer discarded owner data");
      memory.observe_unmapping(address + page, page);
      check(!memory.accessible(address + page - 2, 4, GuestPermission::Read),
            "Cross-page access ignored unmapped page");
    }
    // A view destructor must leave both observed and unobserved host pages alive.
    check(words[0] == 0xabcdef01 && words[1] == 0xdeadbeef, "View destructor damaged owner mapping");
    words[page / sizeof(uint32_t)] = 0xfeedbeef;
    check(munmap(host, length) == 0, "Host owner cannot release fixture");
    {
      GuestMemory owned;
      rejects([&] { owned.observe_mapping(address, page, rw); });
      rejects([&] { owned.observe_protection(address, page, rw); });
      rejects([&] { owned.observe_unmapping(address, page); });
    }
    std::cout << "Direct-address guest memory: host ownership, access checks, notifications and lifetime passed\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
