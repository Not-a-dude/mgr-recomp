#include "guest_memory.h"

#include <cerrno>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <fcntl.h>
#include <algorithm>
#include <limits>

namespace mgr::arm64 {
namespace {

constexpr uint8_t kMapped = 8;

int host_protection(GuestPermission permissions) {
  const auto bits = static_cast<uint8_t>(permissions);
  if (bits & ~uint8_t{7}) throw std::invalid_argument("Unsupported guest memory permissions");
  int result = PROT_NONE;
  if (bits & (static_cast<uint8_t>(GuestPermission::Read) |
              static_cast<uint8_t>(GuestPermission::Execute))) result |= PROT_READ;
  if (bits & static_cast<uint8_t>(GuestPermission::Write)) result |= PROT_WRITE;
  return result;
}

std::runtime_error system_error(const char *operation) {
  return std::runtime_error(std::string(operation) + ": " + std::strerror(errno));
}

}  // namespace

GuestMemory::GuestMemory(Mode mode) : mode_(mode) {
  static_assert(sizeof(size_t) >= 8, "Guest memory requires a 64-bit host");
#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "The x86 guest memory runtime requires a little-endian host"
#endif
  const long host_page = sysconf(_SC_PAGESIZE);
  if (host_page <= 0 || (host_page & (host_page - 1)) != 0 ||
      kAddressSpaceSize % static_cast<uint64_t>(host_page) != 0) {
    throw std::runtime_error("Unsupported host page size");
  }
  page_size_ = static_cast<size_t>(host_page);
  pages_.resize(kAddressSpaceSize / page_size_);
  if (mode_ == Mode::DirectView) return;
  void *mapping = mmap(nullptr, kAddressSpaceSize, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (mapping == MAP_FAILED) throw system_error("Reserve guest address space");
  base_ = static_cast<uint8_t *>(mapping);
}

GuestMemory::~GuestMemory() {
  if (mode_ == Mode::Reserved && base_) munmap(base_, kAddressSpaceSize);
}

void GuestMemory::require_mode(Mode expected) const {
  if (mode_ != expected) throw std::logic_error("Guest memory ownership mode does not permit this operation");
}

size_t GuestMemory::checked_region(uint32_t address, size_t length) const {
  if (address % page_size_ != 0 || length == 0 ||
      length > kAddressSpaceSize - address) {
    throw std::invalid_argument("Invalid guest memory region");
  }
  const uint64_t rounded = (static_cast<uint64_t>(length) + page_size_ - 1) &
                           ~(static_cast<uint64_t>(page_size_) - 1);
  if (rounded > kAddressSpaceSize - address) {
    throw std::invalid_argument("Guest memory region wraps the address space");
  }
  return static_cast<size_t>(rounded);
}

void GuestMemory::map_zeroed(uint32_t address, size_t length,
                             GuestPermission permissions) {
  proc_maps_snapshot_.clear();
  require_mode(Mode::Reserved);
  const size_t rounded = checked_region(address, length);
  const size_t first = address / page_size_;
  const size_t count = rounded / page_size_;
  for (size_t page = first; page < first + count; ++page) {
    if (pages_[page] & kMapped) throw std::runtime_error("Guest memory region overlaps a mapping");
  }
  if (mprotect(base_ + address, rounded, host_protection(permissions)) != 0) {
    throw system_error("Commit guest memory");
  }
  for (size_t page = first; page < first + count; ++page) {
    pages_[page] = kMapped | static_cast<uint8_t>(permissions);
  }
}

void GuestMemory::protect(uint32_t address, size_t length,
                          GuestPermission permissions) {
  proc_maps_snapshot_.clear();
  require_mode(Mode::Reserved);
  const size_t rounded = checked_region(address, length);
  const size_t first = address / page_size_;
  const size_t count = rounded / page_size_;
  for (size_t page = first; page < first + count; ++page) {
    if (!(pages_[page] & kMapped)) throw std::runtime_error("Protecting unmapped guest memory");
  }
  if (mprotect(base_ + address, rounded, host_protection(permissions)) != 0) {
    throw system_error("Protect guest memory");
  }
  for (size_t page = first; page < first + count; ++page) {
    pages_[page] = kMapped | static_cast<uint8_t>(permissions);
  }
}

void GuestMemory::unmap(uint32_t address, size_t length) {
  proc_maps_snapshot_.clear();
  require_mode(Mode::Reserved);
  const size_t rounded = checked_region(address, length);
  if (mprotect(base_ + address, rounded, PROT_NONE) != 0) {
    throw system_error("Release guest memory protection");
  }
  const size_t first = address / page_size_;
  for (size_t page = first; page < first + rounded / page_size_; ++page) pages_[page] = kMapped;
  if (madvise(base_ + address, rounded, MADV_DONTNEED) != 0) {
    throw system_error("Discard guest memory");
  }
  for (size_t page = first; page < first + rounded / page_size_; ++page) pages_[page] = 0;
}

void GuestMemory::observe_mapping(uint32_t address, size_t length,
                                   GuestPermission permissions) {
  proc_maps_snapshot_.clear();
  require_mode(Mode::DirectView);
  const size_t rounded = checked_region(address, length);
  host_protection(permissions);  // Validate the same permission bits as owned mappings.
  const size_t first = address / page_size_;
  const size_t end = first + rounded / page_size_;
  for (size_t page = first; page < end; ++page) {
    if (pages_[page] & kMapped) throw std::runtime_error("Guest memory region overlaps a mapping");
  }
  for (size_t page = first; page < end; ++page) pages_[page] = kMapped | static_cast<uint8_t>(permissions);
}

void GuestMemory::observe_protection(uint32_t address, size_t length,
                                      GuestPermission permissions) {
  proc_maps_snapshot_.clear();
  require_mode(Mode::DirectView);
  const size_t rounded = checked_region(address, length);
  host_protection(permissions);
  const size_t first = address / page_size_;
  const size_t end = first + rounded / page_size_;
  for (size_t page = first; page < end; ++page) {
    if (!(pages_[page] & kMapped)) throw std::runtime_error("Protecting unmapped guest memory");
  }
  for (size_t page = first; page < end; ++page) pages_[page] = kMapped | static_cast<uint8_t>(permissions);
}

void GuestMemory::observe_unmapping(uint32_t address, size_t length) {
  proc_maps_snapshot_.clear();
  require_mode(Mode::DirectView);
  const size_t rounded = checked_region(address, length);
  const size_t first = address / page_size_;
  for (size_t page = first; page < first + rounded / page_size_; ++page) pages_[page] = 0;
}

void GuestMemory::clear_observed_mappings() {
  proc_maps_snapshot_.clear();
  require_mode(Mode::DirectView);
  std::fill(pages_.begin(), pages_.end(), uint8_t{0});
}

void GuestMemory::refresh_direct_view_from_proc_maps() {
  require_mode(Mode::DirectView);
  // Keep the previous parsed bytes per object, with one reusable input buffer
  // per calling thread. This retains GuestMemory's existing object layout.
  thread_local std::vector<char> incoming;
  const int fd=open("/proc/self/maps",O_RDONLY|O_CLOEXEC);
  if(fd<0) { clear_observed_mappings(); throw system_error("Open host mappings"); }
  size_t used=0;
  try {
    if(incoming.empty()) incoming.resize(65536);
    for(;;) {
      if(used==incoming.size()) {
        if(used>=64*1024*1024) throw std::runtime_error("Host mapping snapshot too large");
        incoming.resize(used*2);
      }
      const ssize_t count=::read(fd,incoming.data()+used,incoming.size()-used);
      if(count<0) { if(errno==EINTR) continue; throw system_error("Read host mappings"); }
      if(!count) break;
      used+=static_cast<size_t>(count);
    }
  } catch(...) { close(fd); clear_observed_mappings(); throw; }
  if(close(fd)<0) { clear_observed_mappings(); throw system_error("Close host mappings"); }
  // Read on every entry even after a cache hit: external mmap/mprotect/munmap
  // notifications are not assumed complete. Equality is exact, not hash-based.
  if(!proc_maps_snapshot_.empty() && proc_maps_snapshot_.size()==used &&
     !std::memcmp(proc_maps_snapshot_.data(),incoming.data(),used)) return;
  clear_observed_mappings();
  const char *cursor=incoming.data(), *end=cursor+used;
  auto hex=[](const char *&p,const char *limit,uint64_t &value) {
    value=0; bool any=false;
    while(p<limit) {
      const unsigned char ch=static_cast<unsigned char>(*p);
      unsigned digit;
      if(ch>='0' && ch<='9') digit=ch-'0';
      else if(ch>='a' && ch<='f') digit=ch-'a'+10;
      else if(ch>='A' && ch<='F') digit=ch-'A'+10;
      else break;
      if(value>(std::numeric_limits<uint64_t>::max()-digit)/16) return false;
      value=value*16+digit; ++p; any=true;
    }
    return any;
  };
  try {
    while(cursor<end) {
      const char *line=cursor;
      while(cursor<end && *cursor!='\n') ++cursor;
      const char *limit=cursor;
      if(cursor<end) ++cursor;
      uint64_t first,last;
      if(!hex(line,limit,first) || line==limit || *line++!='-' ||
         !hex(line,limit,last) || line==limit || *line++!=' ' || limit-line<4 || first>=last ||
         (line[0]!='r' && line[0]!='-') || (line[1]!='w' && line[1]!='-') ||
         (line[2]!='x' && line[2]!='-') || (line[3]!='p' && line[3]!='s'))
        throw std::runtime_error("Malformed host mapping snapshot");
      if(first>=kAddressSpaceSize) continue;
      last=std::min(last,kAddressSpaceSize);
      if(first%page_size_ || last%page_size_) throw std::runtime_error("Unaligned host mapping snapshot");
      uint8_t bits=kMapped;
      if(line[0]=='r') bits|=static_cast<uint8_t>(GuestPermission::Read);
      if(line[1]=='w') bits|=static_cast<uint8_t>(GuestPermission::Write);
      if(line[2]=='x') bits|=static_cast<uint8_t>(GuestPermission::Execute);
      // procfs can reflect concurrent splits/merges across read chunks. Last
      // recorded interval wins; unlike adopt(), snapshots permit overlap.
      std::fill(pages_.begin()+first/page_size_,pages_.begin()+last/page_size_,bits);
    }
    proc_maps_snapshot_.assign(incoming.begin(),incoming.begin()+used);
  } catch(...) { clear_observed_mappings(); throw; }
}

bool GuestMemory::accessible(uint32_t address, size_t length,
                              GuestPermission required) const {
  if (length > kAddressSpaceSize - address) return false;
  if (length == 0) return true;
  const uint8_t needed = kMapped | static_cast<uint8_t>(required);
  const size_t first = address / page_size_;
  const size_t last = (static_cast<uint64_t>(address) + length - 1) / page_size_;
  for (size_t page = first; page <= last; ++page) {
    if ((pages_[page] & needed) != needed) return false;
  }
  return true;
}

uint8_t *GuestMemory::translate(uint32_t address, size_t length,
                                GuestPermission required) const {
  if (!accessible(address, length, required)) {
    char message[96];
    std::snprintf(message, sizeof(message), "Invalid guest memory access at 0x%08x (%zu bytes)",
                   address, length);
    throw std::runtime_error(message);
  }
  if (mode_ == Mode::DirectView) return reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(address));
  return base_ + address;
}

}  // namespace mgr::arm64
