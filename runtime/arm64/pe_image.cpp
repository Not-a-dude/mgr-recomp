#include "pe_image.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace mgr::arm64 {
namespace {

using Bytes = std::vector<uint8_t>;

void check_span(uint64_t offset, uint64_t length, uint64_t size, const char *what) {
  if (offset > size || length > size - offset) {
    throw std::runtime_error(std::string("Invalid PE ") + what);
  }
}

uint16_t read16(const uint8_t *data) {
  return static_cast<uint16_t>(data[0]) | static_cast<uint16_t>(data[1]) << 8;
}

uint32_t read32(const uint8_t *data) {
  return static_cast<uint32_t>(data[0]) | static_cast<uint32_t>(data[1]) << 8 |
         static_cast<uint32_t>(data[2]) << 16 | static_cast<uint32_t>(data[3]) << 24;
}

void write32(uint8_t *data, uint32_t value) {
  for (unsigned i = 0; i < 4; ++i) data[i] = static_cast<uint8_t>(value >> (i * 8));
}

uint32_t rotate(uint32_t value, unsigned amount) {
  return value >> amount | value << (32 - amount);
}

std::string sha256(const Bytes &bytes) {
  constexpr uint32_t constants[] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
      0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
      0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
      0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
      0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  std::array<uint32_t, 8> hash = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                  0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  const uint64_t bit_length = static_cast<uint64_t>(bytes.size()) * 8;
  const size_t padded_size = (bytes.size() + 9 + 63) & ~size_t{63};
  for (size_t block = 0; block < padded_size; block += 64) {
    uint8_t chunk[64]{};
    for (size_t i = 0; i < 64; ++i) {
      const size_t offset = block + i;
      if (offset < bytes.size()) chunk[i] = bytes[offset];
      else if (offset == bytes.size()) chunk[i] = 0x80;
      else if (offset >= padded_size - 8) {
        chunk[i] = static_cast<uint8_t>(bit_length >> ((padded_size - 1 - offset) * 8));
      }
    }
    uint32_t words[64];
    for (unsigned i = 0; i < 16; ++i) {
      words[i] = static_cast<uint32_t>(chunk[i * 4]) << 24 |
                 static_cast<uint32_t>(chunk[i * 4 + 1]) << 16 |
                 static_cast<uint32_t>(chunk[i * 4 + 2]) << 8 | chunk[i * 4 + 3];
    }
    for (unsigned i = 16; i < 64; ++i) {
      const uint32_t first = rotate(words[i - 15], 7) ^ rotate(words[i - 15], 18) ^ (words[i - 15] >> 3);
      const uint32_t second = rotate(words[i - 2], 17) ^ rotate(words[i - 2], 19) ^ (words[i - 2] >> 10);
      words[i] = words[i - 16] + first + words[i - 7] + second;
    }
    auto state = hash;
    for (unsigned i = 0; i < 64; ++i) {
      const uint32_t sum = rotate(state[4], 6) ^ rotate(state[4], 11) ^ rotate(state[4], 25);
      const uint32_t choose = (state[4] & state[5]) ^ (~state[4] & state[6]);
      const uint32_t temp = state[7] + sum + choose + constants[i] + words[i];
      const uint32_t upper = rotate(state[0], 2) ^ rotate(state[0], 13) ^ rotate(state[0], 22);
      const uint32_t majority = (state[0] & state[1]) ^ (state[0] & state[2]) ^ (state[1] & state[2]);
      for (unsigned j = 7; j > 0; --j) state[j] = state[j - 1];
      state[4] += temp;
      state[0] = temp + upper + majority;
    }
    for (unsigned i = 0; i < 8; ++i) hash[i] += state[i];
  }
  std::ostringstream result;
  result << std::hex << std::setfill('0');
  for (uint32_t word : hash) result << std::setw(8) << word;
  return result.str();
}

struct Directory {
  uint32_t rva = 0;
  uint32_t size = 0;
};

class MappedImage {
 public:
  MappedImage(GuestMemory &memory, uint32_t base, uint32_t size)
      : memory_(memory), base_(base), size_(size) {}

  uint8_t *bytes(uint32_t rva, size_t length) const {
    check_span(rva, length, size_, "mapped image reference");
    return memory_.translate(base_ + rva, length);
  }

  uint32_t word(uint32_t rva) const { return read32(bytes(rva, 4)); }

  std::string string(uint32_t rva) const {
    check_span(rva, 1, size_, "string address");
    const auto *start = bytes(rva, size_ - rva);
    const void *end = std::memchr(start, 0, size_ - rva);
    if (!end) throw std::runtime_error("Unterminated PE string");
    return std::string(reinterpret_cast<const char *>(start),
                        static_cast<const uint8_t *>(end) - start);
  }

  uint32_t rva_from_va(uint32_t address, size_t length) const {
    if (address < base_) throw std::runtime_error("PE virtual address precedes image base");
    check_span(static_cast<uint64_t>(address) - base_, length, size_, "virtual address");
    return address - base_;
  }

 private:
  GuestMemory &memory_;
  uint32_t base_;
  uint32_t size_;
};

void parse_thunks(const MappedImage &image, uint32_t image_base, uint32_t image_size,
                   const std::string &module, uint32_t lookup, uint32_t iat,
                   bool delay, bool name_is_va, std::vector<PeImport> &imports) {
  if (module.empty() || !lookup || !iat) throw std::runtime_error("Invalid PE import descriptor");
  for (uint64_t offset = 0; offset < image_size; offset += 4) {
    check_span(lookup, offset + 4, image_size, "import lookup table");
    check_span(iat, offset + 4, image_size, "import address table");
    const uint32_t thunk = image.word(lookup + static_cast<uint32_t>(offset));
    if (!thunk) return;
    PeImport import;
    import.module = module;
    import.delay_load = delay;
    import.iat_address = image_base + iat + static_cast<uint32_t>(offset);
    import.by_ordinal = (thunk & 0x80000000U) != 0;
    if (import.by_ordinal) import.ordinal = static_cast<uint16_t>(thunk);
    else {
      const uint32_t name = name_is_va ? image.rva_from_va(thunk, 3) : thunk;
      image.bytes(name, 3);
      import.name = image.string(name + 2);
      if (import.name.empty()) throw std::runtime_error("Empty PE import name");
    }
    imports.push_back(std::move(import));
  }
  throw std::runtime_error("Unterminated PE import lookup table");
}

GuestPermission section_permissions(uint32_t flags) {
  GuestPermission result = GuestPermission::None;
  if (flags & 0x40000000U) result = result | GuestPermission::Read;
  if (flags & 0x80000000U) result = result | GuestPermission::Write;
  if (flags & 0x20000000U) result = result | GuestPermission::Execute;
  return result;
}

}  // namespace

PeImage PeImage::load(const std::filesystem::path &path, GuestMemory &memory,
                       uint32_t requested_base, std::string_view expected_sha256) {
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) throw std::runtime_error("Cannot open the supplied game executable");
  const std::streamoff file_size = file.tellg();
  if (file_size < 64 || static_cast<uint64_t>(file_size) > std::numeric_limits<uint32_t>::max()) {
    throw std::runtime_error("Invalid PE file size");
  }
  Bytes raw(static_cast<size_t>(file_size));
  file.seekg(0);
  if (!file.read(reinterpret_cast<char *>(raw.data()), file_size)) {
    throw std::runtime_error("Cannot read the supplied game executable");
  }
  PeImage result;
  result.sha256_ = ::mgr::arm64::sha256(raw);
  if (expected_sha256.size() != 64 || result.sha256_ != expected_sha256) {
    throw std::runtime_error("Unsupported game executable SHA-256 " + result.sha256_);
  }
  if (read16(raw.data()) != 0x5a4d) throw std::runtime_error("Missing DOS PE header");
  const uint32_t nt = read32(raw.data() + 0x3c);
  check_span(nt, 24, raw.size(), "NT header");
  const uint8_t *coff = raw.data() + nt;
  if (read32(coff) != 0x00004550 || read16(coff + 4) != 0x14c) {
    throw std::runtime_error("Expected a 32-bit i386 PE executable");
  }
  const uint16_t section_count = read16(coff + 6);
  const uint16_t optional_size = read16(coff + 20);
  check_span(static_cast<uint64_t>(nt) + 24, optional_size, raw.size(), "optional header");
  if (optional_size < 96 || !section_count) throw std::runtime_error("Incomplete PE optional header");
  const uint8_t *optional = coff + 24;
  if (read16(optional) != 0x10b) throw std::runtime_error("Expected PE32 optional header");
  const uint32_t directories = read32(optional + 92);
  if (directories > (optional_size - 96U) / 8) throw std::runtime_error("Truncated PE directories");
  std::array<Directory, 16> directory{};
  for (uint32_t i = 0; i < std::min<uint32_t>(directories, directory.size()); ++i) {
    directory[i] = {read32(optional + 96 + i * 8), read32(optional + 100 + i * 8)};
  }
  result.preferred_base_ = read32(optional + 28);
  result.image_base_ = requested_base ? requested_base : result.preferred_base_;
  result.image_size_ = read32(optional + 56);
  result.stack_reserve_ = read32(optional + 72);
  result.stack_commit_ = read32(optional + 76);
  const uint32_t headers_size = read32(optional + 60);
  const uint32_t entry_rva = read32(optional + 16);
  const uint32_t section_alignment = read32(optional + 32);
  if (!result.image_size_ || !headers_size || headers_size > result.image_size_ ||
      !section_alignment || (section_alignment & (section_alignment - 1)) != 0 ||
      result.image_base_ % memory.page_size() != 0 ||
      result.image_size_ > GuestMemory::kAddressSpaceSize - result.image_base_) {
    throw std::runtime_error("Invalid PE image layout");
  }
  check_span(0, headers_size, raw.size(), "headers size");
  check_span(entry_rva, 1, result.image_size_, "entry point");
  result.entry_point_ = result.image_base_ + entry_rva;

  const uint64_t section_table = static_cast<uint64_t>(nt) + 24 + optional_size;
  check_span(section_table, static_cast<uint64_t>(section_count) * 40, raw.size(), "section table");
  check_span(section_table, static_cast<uint64_t>(section_count) * 40, headers_size, "section headers");
  struct SectionData { uint32_t rva; uint32_t size; uint32_t offset; uint32_t raw_size; };
  std::vector<SectionData> sources;
  std::vector<std::pair<uint32_t, uint32_t>> occupied;
  occupied.emplace_back(0, headers_size);
  bool executable_entry = false;
  for (uint16_t i = 0; i < section_count; ++i) {
    const uint8_t *section = raw.data() + section_table + i * 40;
    size_t name_size = 0;
    while (name_size < 8 && section[name_size]) ++name_size;
    const uint32_t virtual_size = read32(section + 8);
    const uint32_t rva = read32(section + 12);
    const uint32_t raw_size = read32(section + 16);
    const uint32_t offset = read32(section + 20);
    const uint32_t characteristics = read32(section + 36);
    const uint32_t size = std::max(virtual_size, raw_size);
    check_span(rva, size, result.image_size_, "section virtual range");
    check_span(offset, raw_size, raw.size(), "section file range");
    if (rva % section_alignment != 0) throw std::runtime_error("Misaligned PE section");
    if (size) occupied.emplace_back(rva, rva + size);
    if (entry_rva >= rva && entry_rva - rva < size && (characteristics & 0x20000000U)) {
      executable_entry = true;
    }
    result.sections_.push_back({std::string(reinterpret_cast<const char *>(section), name_size),
                                result.image_base_ + rva, virtual_size, raw_size, characteristics});
    sources.push_back({rva, size, offset, raw_size});
  }
  std::sort(occupied.begin(), occupied.end());
  for (size_t i = 1; i < occupied.size(); ++i) {
    if (occupied[i - 1].second > occupied[i].first) throw std::runtime_error("Overlapping PE sections");
  }
  if (!executable_entry) throw std::runtime_error("PE entry point is outside executable sections");

  memory.map_zeroed(result.image_base_, result.image_size_, GuestPermission::Read | GuestPermission::Write);
  try {
    auto *destination = memory.translate(result.image_base_, result.image_size_, GuestPermission::Write);
    std::memcpy(destination, raw.data(), headers_size);
    for (const auto &source : sources) {
      if (source.raw_size) std::memcpy(destination + source.rva, raw.data() + source.offset, source.raw_size);
    }
    const MappedImage image(memory, result.image_base_, result.image_size_);
    const uint32_t delta = result.image_base_ - result.preferred_base_;
    if (delta) {
      const Directory reloc = directory[5];
      if (!reloc.rva || !reloc.size || (read16(coff + 22) & 1)) {
        throw std::runtime_error("PE cannot be loaded away from its preferred base");
      }
      image.bytes(reloc.rva, reloc.size);
      uint32_t cursor = 0;
      while (cursor < reloc.size) {
        check_span(cursor, 8, reloc.size, "relocation block");
        const uint32_t page = image.word(reloc.rva + cursor);
        const uint32_t size = image.word(reloc.rva + cursor + 4);
        if (size < 8 || (size & 1)) throw std::runtime_error("Invalid PE relocation block size");
        check_span(cursor, size, reloc.size, "relocation entries");
        for (uint32_t offset = 8; offset < size; offset += 2) {
          const uint16_t item = read16(image.bytes(reloc.rva + cursor + offset, 2));
          if (!(item >> 12)) continue;
          if ((item >> 12) != 3) throw std::runtime_error("Unsupported PE relocation type");
          const uint64_t target = static_cast<uint64_t>(page) + (item & 0xfff);
          check_span(target, 4, result.image_size_, "relocation target");
          auto *place = image.bytes(static_cast<uint32_t>(target), 4);
          write32(place, read32(place) + delta);
        }
        cursor += size;
      }
    }

    const auto parse_imports = [&](Directory imports, bool delay) {
      if (!imports.size && !imports.rva) return;
      image.bytes(imports.rva, imports.size);
      const uint32_t stride = delay ? 32 : 20;
      for (uint64_t offset = 0; offset + stride <= imports.size; offset += stride) {
        const auto *descriptor = image.bytes(imports.rva + static_cast<uint32_t>(offset), stride);
        bool empty = true;
        for (uint32_t i = 0; i < stride; ++i) empty = empty && descriptor[i] == 0;
        if (empty) return;
        const uint32_t attributes = delay ? read32(descriptor) : 1;
        if (delay && (attributes & ~1U)) throw std::runtime_error("Unsupported delay import attributes");
        const auto as_rva = [&](uint32_t value) {
          return (attributes & 1) ? value : image.rva_from_va(value, 1);
        };
        const uint32_t name = as_rva(read32(descriptor + (delay ? 4 : 12)));
        const uint32_t iat = as_rva(read32(descriptor + (delay ? 12 : 16)));
        uint32_t lookup = read32(descriptor + (delay ? 16 : 0));
        lookup = lookup ? as_rva(lookup) : iat;
        parse_thunks(image, result.image_base_, result.image_size_, image.string(name),
                       lookup, iat, delay, delay && !(attributes & 1), result.imports_);
      }
      throw std::runtime_error("Unterminated PE import descriptors");
    };
    parse_imports(directory[1], false);
    parse_imports(directory[13], true);

    const Directory tls = directory[9];
    if (tls.rva || tls.size) {
      if (tls.size < 24) throw std::runtime_error("Truncated PE TLS directory");
      image.bytes(tls.rva, tls.size);
      result.tls_.present = true;
      const uint32_t start = image.word(tls.rva);
      const uint32_t end = image.word(tls.rva + 4);
      if (end < start) throw std::runtime_error("Invalid PE TLS template");
      result.tls_.template_address = start;
      result.tls_.template_size = end - start;
      if (start || end) image.rva_from_va(start, end - start);
      result.tls_.index_address = image.word(tls.rva + 8);
      image.rva_from_va(result.tls_.index_address, 4);
      result.tls_.zero_fill = image.word(tls.rva + 16);
      const unsigned alignment = (image.word(tls.rva + 20) >> 20) & 15;
      if (alignment > 14) throw std::runtime_error("Invalid PE TLS alignment");
      result.tls_.alignment = alignment ? 1U << (alignment - 1) : 1;
      const uint32_t callbacks = image.word(tls.rva + 12);
      if (callbacks) {
        uint32_t cursor = image.rva_from_va(callbacks, 4);
        for (;;) {
          const uint32_t callback = image.word(cursor);
          if (!callback) break;
          image.rva_from_va(callback, 1);
          result.tls_.callbacks.push_back(callback);
          check_span(cursor, 8, result.image_size_, "TLS callback table");
          cursor += 4;
        }
      }
    }

    const size_t page_size = memory.page_size();
    const size_t page_count = (static_cast<uint64_t>(result.image_size_) + page_size - 1) / page_size;
    std::vector<GuestPermission> permissions(page_count, GuestPermission::None);
    for (size_t page = 0; page < (headers_size + page_size - 1) / page_size; ++page) {
      permissions[page] = GuestPermission::Read;
    }
    for (size_t i = 0; i < sources.size(); ++i) {
      const auto &source = sources[i];
      if (!source.size) continue;
      const size_t last = (static_cast<uint64_t>(source.rva) + source.size - 1) / page_size;
      for (size_t page = source.rva / page_size; page <= last; ++page) {
        permissions[page] = permissions[page] | section_permissions(result.sections_[i].characteristics);
      }
    }
    for (size_t page = 0; page < page_count;) {
      size_t end = page + 1;
      while (end < page_count && permissions[end] == permissions[page]) ++end;
      memory.protect(result.image_base_ + static_cast<uint32_t>(page * page_size),
                       (end - page) * page_size, permissions[page]);
      page = end;
    }
  } catch (...) {
    memory.unmap(result.image_base_, result.image_size_);
    throw;
  }
  return result;
}

}  // namespace mgr::arm64
