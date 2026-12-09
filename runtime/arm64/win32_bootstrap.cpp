#include "win32_bootstrap.h"

#include "remill/Arch/X86/Runtime/State.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

extern char **environ;

namespace mgr::arm64 {
namespace {

constexpr uint32_t kTeb = 0x7ffde000;
constexpr uint32_t kProcessHeap = 0x10000;
constexpr uint32_t kKernel32 = 0xf0000000;
constexpr uint32_t kKernelBase = 0xf0000001;
constexpr uint32_t kInvalidParameter = 87;
constexpr uint32_t kOutOfMemory = 8;
constexpr uint32_t kInvalidHandle = 6;
constexpr auto kReadWrite = GuestPermission::Read | GuestPermission::Write;

uint32_t rounded_size(uint32_t size, size_t alignment) {
  const uint64_t result = (uint64_t{std::max(size, 1u)} + alignment - 1) &
                          ~(uint64_t{alignment} - 1);
  if (result > std::numeric_limits<uint32_t>::max()) throw std::bad_alloc();
  return static_cast<uint32_t>(result);
}

std::string lower(std::string value) {
  for (char &c : value) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
  return value;
}

GuestPermission permissions(uint32_t protection) {
  switch (protection) {
    case 1: return GuestPermission::None;
    case 2: return GuestPermission::Read;
    case 4: case 8: return kReadWrite;
    case 0x10: return GuestPermission::Execute;
    case 0x20: return GuestPermission::Read | GuestPermission::Execute;
    case 0x40: case 0x80: return kReadWrite | GuestPermission::Execute;
    default: throw std::runtime_error("Unsupported Win32 memory protection");
  }
}

uint32_t section_protection(const PeImage &image, uint32_t address) {
  for (const auto &section : image.sections()) {
    const uint64_t end = uint64_t{section.address} +
                         std::max(section.virtual_size, section.raw_size);
    if (address >= section.address && address < end) {
      const bool writable = section.characteristics & 0x80000000u;
      const bool executable = section.characteristics & 0x20000000u;
      if (executable) return writable ? 0x40 : 0x20;
      return writable ? 4 : 2;
    }
  }
  return 2;
}

uint32_t thread_id() { return static_cast<uint32_t>(syscall(SYS_gettid)); }

uint32_t rotate_right(uint32_t value, unsigned amount) {
  amount &= 31;
  return amount ? (value >> amount) | (value << (32 - amount)) : value;
}

struct Api {
  const char *name;
  uint32_t arguments;
};

constexpr Api kApis[] = {
    {"GetSystemTimeAsFileTime", 1}, {"GetCurrentProcessId", 0},
    {"GetCurrentThreadId", 0}, {"GetTickCount", 0},
    {"QueryPerformanceCounter", 1}, {"QueryPerformanceFrequency", 1},
    {"GetStartupInfoW", 1}, {"HeapSetInformation", 4},
    {"IsProcessorFeaturePresent", 1}, {"SetUnhandledExceptionFilter", 1},
    {"GetCommandLineA", 0}, {"GetCommandLineW", 0},
    {"GetEnvironmentStringsW", 0}, {"FreeEnvironmentStringsW", 1},
    {"HeapCreate", 3}, {"HeapDestroy", 1}, {"GetProcessHeap", 0},
    {"HeapAlloc", 3}, {"HeapFree", 3}, {"HeapSize", 3}, {"HeapReAlloc", 4},
    {"HeapQueryInformation", 5}, {"VirtualAlloc", 4}, {"VirtualFree", 3},
    {"VirtualProtect", 4}, {"TlsAlloc", 0}, {"TlsFree", 1},
    {"TlsGetValue", 1}, {"TlsSetValue", 2}, {"FlsAlloc", 1},
    {"FlsFree", 1}, {"FlsGetValue", 1}, {"FlsSetValue", 2},
    {"GetModuleHandleA", 1}, {"GetModuleHandleW", 1},
    {"LoadLibraryA", 1}, {"LoadLibraryW", 1}, {"GetProcAddress", 2},
    {"GetLastError", 0}, {"SetLastError", 1},
    {"EncodePointer", 1}, {"DecodePointer", 1},
    {"InitializeCriticalSection", 1}, {"InitializeCriticalSectionAndSpinCount", 2},
    {"SetCriticalSectionSpinCount", 2}, {"DeleteCriticalSection", 1},
    {"EnterCriticalSection", 1}, {"LeaveCriticalSection", 1},
    {"InterlockedIncrement", 1}, {"InterlockedDecrement", 1},
    {"InterlockedExchange", 2}, {"InterlockedExchangeAdd", 2},
    {"InterlockedCompareExchange", 3}, {"GetCurrentProcess", 0},
    {"GetCurrentThread", 0}, {"IsDebuggerPresent", 0},
    {"GetStdHandle", 1}, {"GetFileType", 1}, {"WriteFile", 5}, {"ReadFile", 5},
    {"SetHandleCount", 1},
    {"OutputDebugStringA", 1}, {"GetACP", 0}, {"GetOEMCP", 0},
    {"GetModuleFileNameA", 3}, {"GetModuleFileNameW", 3},
    {"WideCharToMultiByte", 8}, {"MultiByteToWideChar", 6},
    {"GetCPInfo", 2}, {"IsValidCodePage", 1},
    {"GetStringTypeW", 4}, {"LCMapStringW", 6},
};

constexpr uint16_t kCodepage1251[] = {
    0x0402, 0x0403, 0x201a, 0x0453, 0x201e, 0x2026, 0x2020, 0x2021,
    0x20ac, 0x2030, 0x0409, 0x2039, 0x040a, 0x040c, 0x040b, 0x040f,
    0x0452, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014,
    0x0098, 0x2122, 0x0459, 0x203a, 0x045a, 0x045c, 0x045b, 0x045f,
    0x00a0, 0x040e, 0x045e, 0x0408, 0x00a4, 0x0490, 0x00a6, 0x00a7,
    0x0401, 0x00a9, 0x0404, 0x00ab, 0x00ac, 0x00ad, 0x00ae, 0x0407,
    0x00b0, 0x00b1, 0x0406, 0x0456, 0x0491, 0x00b5, 0x00b6, 0x00b7,
    0x0451, 0x2116, 0x0454, 0x00bb, 0x0458, 0x0405, 0x0455, 0x0457,
    0x0410, 0x0411, 0x0412, 0x0413, 0x0414, 0x0415, 0x0416, 0x0417,
    0x0418, 0x0419, 0x041a, 0x041b, 0x041c, 0x041d, 0x041e, 0x041f,
    0x0420, 0x0421, 0x0422, 0x0423, 0x0424, 0x0425, 0x0426, 0x0427,
    0x0428, 0x0429, 0x042a, 0x042b, 0x042c, 0x042d, 0x042e, 0x042f,
    0x0430, 0x0431, 0x0432, 0x0433, 0x0434, 0x0435, 0x0436, 0x0437,
    0x0438, 0x0439, 0x043a, 0x043b, 0x043c, 0x043d, 0x043e, 0x043f,
    0x0440, 0x0441, 0x0442, 0x0443, 0x0444, 0x0445, 0x0446, 0x0447,
    0x0448, 0x0449, 0x044a, 0x044b, 0x044c, 0x044d, 0x044e, 0x044f,
};

constexpr uint16_t kCodepage1252[] = {
    0x20ac, 0x0081, 0x201a, 0x0192, 0x201e, 0x2026, 0x2020, 0x2021,
    0x02c6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008d, 0x017d, 0x008f,
    0x0090, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014,
    0x02dc, 0x2122, 0x0161, 0x203a, 0x0153, 0x009d, 0x017e, 0x0178,
    0x00a0, 0x00a1, 0x00a2, 0x00a3, 0x00a4, 0x00a5, 0x00a6, 0x00a7,
    0x00a8, 0x00a9, 0x00aa, 0x00ab, 0x00ac, 0x00ad, 0x00ae, 0x00af,
    0x00b0, 0x00b1, 0x00b2, 0x00b3, 0x00b4, 0x00b5, 0x00b6, 0x00b7,
    0x00b8, 0x00b9, 0x00ba, 0x00bb, 0x00bc, 0x00bd, 0x00be, 0x00bf,
    0x00c0, 0x00c1, 0x00c2, 0x00c3, 0x00c4, 0x00c5, 0x00c6, 0x00c7,
    0x00c8, 0x00c9, 0x00ca, 0x00cb, 0x00cc, 0x00cd, 0x00ce, 0x00cf,
    0x00d0, 0x00d1, 0x00d2, 0x00d3, 0x00d4, 0x00d5, 0x00d6, 0x00d7,
    0x00d8, 0x00d9, 0x00da, 0x00db, 0x00dc, 0x00dd, 0x00de, 0x00df,
    0x00e0, 0x00e1, 0x00e2, 0x00e3, 0x00e4, 0x00e5, 0x00e6, 0x00e7,
    0x00e8, 0x00e9, 0x00ea, 0x00eb, 0x00ec, 0x00ed, 0x00ee, 0x00ef,
    0x00f0, 0x00f1, 0x00f2, 0x00f3, 0x00f4, 0x00f5, 0x00f6, 0x00f7,
    0x00f8, 0x00f9, 0x00fa, 0x00fb, 0x00fc, 0x00fd, 0x00fe, 0x00ff,
};

constexpr uint16_t kCodepage437[] = {
    0x00c7, 0x00fc, 0x00e9, 0x00e2, 0x00e4, 0x00e0, 0x00e5, 0x00e7,
    0x00ea, 0x00eb, 0x00e8, 0x00ef, 0x00ee, 0x00ec, 0x00c4, 0x00c5,
    0x00c9, 0x00e6, 0x00c6, 0x00f4, 0x00f6, 0x00f2, 0x00fb, 0x00f9,
    0x00ff, 0x00d6, 0x00dc, 0x00a2, 0x00a3, 0x00a5, 0x20a7, 0x0192,
    0x00e1, 0x00ed, 0x00f3, 0x00fa, 0x00f1, 0x00d1, 0x00aa, 0x00ba,
    0x00bf, 0x2310, 0x00ac, 0x00bd, 0x00bc, 0x00a1, 0x00ab, 0x00bb,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556,
    0x2555, 0x2563, 0x2551, 0x2557, 0x255d, 0x255c, 0x255b, 0x2510,
    0x2514, 0x2534, 0x252c, 0x251c, 0x2500, 0x253c, 0x255e, 0x255f,
    0x255a, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256c, 0x2567,
    0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256b,
    0x256a, 0x2518, 0x250c, 0x2588, 0x2584, 0x258c, 0x2590, 0x2580,
    0x03b1, 0x00df, 0x0393, 0x03c0, 0x03a3, 0x03c3, 0x00b5, 0x03c4,
    0x03a6, 0x0398, 0x03a9, 0x03b4, 0x221e, 0x03c6, 0x03b5, 0x2229,
    0x2261, 0x00b1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00f7, 0x2248,
    0x00b0, 0x2219, 0x00b7, 0x221a, 0x207f, 0x00b2, 0x25a0, 0x00a0,
};

constexpr uint16_t kCodepage866[] = {
    0x0410, 0x0411, 0x0412, 0x0413, 0x0414, 0x0415, 0x0416, 0x0417,
    0x0418, 0x0419, 0x041a, 0x041b, 0x041c, 0x041d, 0x041e, 0x041f,
    0x0420, 0x0421, 0x0422, 0x0423, 0x0424, 0x0425, 0x0426, 0x0427,
    0x0428, 0x0429, 0x042a, 0x042b, 0x042c, 0x042d, 0x042e, 0x042f,
    0x0430, 0x0431, 0x0432, 0x0433, 0x0434, 0x0435, 0x0436, 0x0437,
    0x0438, 0x0439, 0x043a, 0x043b, 0x043c, 0x043d, 0x043e, 0x043f,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556,
    0x2555, 0x2563, 0x2551, 0x2557, 0x255d, 0x255c, 0x255b, 0x2510,
    0x2514, 0x2534, 0x252c, 0x251c, 0x2500, 0x253c, 0x255e, 0x255f,
    0x255a, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256c, 0x2567,
    0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256b,
    0x256a, 0x2518, 0x250c, 0x2588, 0x2584, 0x258c, 0x2590, 0x2580,
    0x0440, 0x0441, 0x0442, 0x0443, 0x0444, 0x0445, 0x0446, 0x0447,
    0x0448, 0x0449, 0x044a, 0x044b, 0x044c, 0x044d, 0x044e, 0x044f,
    0x0401, 0x0451, 0x0404, 0x0454, 0x0407, 0x0457, 0x040e, 0x045e,
    0x00b0, 0x2219, 0x00b7, 0x221a, 0x2116, 0x00a4, 0x25a0, 0x00a0,
};

const uint16_t *codepage_table(uint32_t codepage) {
  switch (codepage) {
    case 1251: return kCodepage1251;
    case 1252: return kCodepage1252;
    case 437: return kCodepage437;
    case 866: return kCodepage866;
    default: return nullptr;
  }
}

std::vector<uint32_t> decode_wide(const std::vector<uint16_t> &input, bool &valid) {
  std::vector<uint32_t> result;
  valid = true;
  for (size_t index = 0; index < input.size(); ++index) {
    uint32_t value = input[index];
    if (value >= 0xd800 && value <= 0xdbff && index + 1 < input.size() &&
        input[index + 1] >= 0xdc00 && input[index + 1] <= 0xdfff) {
      value = 0x10000 + ((value - 0xd800) << 10) + input[++index] - 0xdc00;
    } else if (value >= 0xd800 && value <= 0xdfff) {
      valid = false;
      value = 0xfffd;
    }
    result.push_back(value);
  }
  return result;
}

std::vector<uint16_t> encode_wide(const std::vector<uint32_t> &input) {
  std::vector<uint16_t> result;
  for (uint32_t value : input) {
    if (value >= 0x10000) {
      value -= 0x10000;
      result.push_back(static_cast<uint16_t>(0xd800 + (value >> 10)));
      result.push_back(static_cast<uint16_t>(0xdc00 + (value & 1023)));
    } else result.push_back(static_cast<uint16_t>(value));
  }
  return result;
}

std::vector<uint8_t> encode_bytes(const std::vector<uint32_t> &input, uint32_t codepage,
                                  uint8_t replacement, bool &substituted) {
  std::vector<uint8_t> result;
  substituted = false;
  const uint16_t *table = codepage_table(codepage);
  for (uint32_t value : input) {
    if (value < 128) result.push_back(static_cast<uint8_t>(value));
    else if (codepage == 65001) {
      if (value < 0x800) result.push_back(static_cast<uint8_t>(0xc0 | (value >> 6)));
      else {
        if (value >= 0x10000) result.push_back(static_cast<uint8_t>(0xf0 | (value >> 18)));
        if (value >= 0x10000) result.push_back(static_cast<uint8_t>(0x80 | ((value >> 12) & 63)));
        else result.push_back(static_cast<uint8_t>(0xe0 | (value >> 12)));
        result.push_back(static_cast<uint8_t>(0x80 | ((value >> 6) & 63)));
      }
      result.push_back(static_cast<uint8_t>(0x80 | (value & 63)));
    } else {
      const auto found = std::find(table, table + 128, value);
      if (found == table + 128) {
        result.push_back(replacement);
        substituted = true;
      } else result.push_back(static_cast<uint8_t>(128 + found - table));
    }
  }
  return result;
}

std::vector<uint32_t> decode_bytes(const std::vector<uint8_t> &input, uint32_t codepage,
                                   bool &valid) {
  const uint16_t *table = codepage_table(codepage);
  std::vector<uint32_t> result;
  valid = true;
  for (size_t index = 0; index < input.size();) {
    uint32_t value = input[index++];
    if (value < 128) { result.push_back(value); continue; }
    if (codepage != 65001) { result.push_back(table[value - 128]); continue; }
    unsigned remaining = 0;
    uint32_t minimum = 0;
    if ((value & 0xe0) == 0xc0) { value &= 31; remaining = 1; minimum = 0x80; }
    else if ((value & 0xf0) == 0xe0) { value &= 15; remaining = 2; minimum = 0x800; }
    else if ((value & 0xf8) == 0xf0) { value &= 7; remaining = 3; minimum = 0x10000; }
    bool sequence_valid = remaining != 0 && remaining <= input.size() - index;
    if (sequence_valid) {
      for (unsigned i = 0; i < remaining; ++i) {
        const uint8_t next = input[index + i];
        if ((next & 0xc0) != 0x80) { sequence_valid = false; break; }
        value = (value << 6) | (next & 63);
      }
      sequence_valid = sequence_valid && value >= minimum && value <= 0x10ffff &&
                        !(value >= 0xd800 && value <= 0xdfff);
    }
    if (sequence_valid) index += remaining;
    else { valid = false; value = 0xfffd; }
    result.push_back(value);
  }
  return result;
}

std::vector<uint16_t> utf16(std::string_view input) {
  std::vector<uint16_t> output;
  for (size_t i = 0; i < input.size();) {
    const uint8_t first = static_cast<uint8_t>(input[i++]);
    uint32_t codepoint = first;
    unsigned remaining = 0;
    if ((first & 0xe0) == 0xc0) { codepoint &= 0x1f; remaining = 1; }
    else if ((first & 0xf0) == 0xe0) { codepoint &= 0x0f; remaining = 2; }
    else if ((first & 0xf8) == 0xf0) { codepoint &= 7; remaining = 3; }
    else if (first >= 0x80) throw std::runtime_error("Invalid UTF-8 process environment");
    const unsigned sequence_length = remaining;
    while (remaining--) {
      if (i == input.size()) throw std::runtime_error("Truncated UTF-8 process environment");
      const uint8_t next = static_cast<uint8_t>(input[i++]);
      if ((next & 0xc0) != 0x80) throw std::runtime_error("Invalid UTF-8 continuation");
      codepoint = (codepoint << 6) | (next & 0x3f);
    }
    if ((sequence_length == 1 && codepoint < 0x80) ||
        (sequence_length == 2 && codepoint < 0x800) ||
        (sequence_length == 3 && codepoint < 0x10000) ||
        codepoint > 0x10ffff || (codepoint >= 0xd800 && codepoint <= 0xdfff)) {
      throw std::runtime_error("Invalid UTF-8 codepoint");
    }
    if (codepoint >= 0x10000) {
      codepoint -= 0x10000;
      output.push_back(static_cast<uint16_t>(0xd800 + (codepoint >> 10)));
      output.push_back(static_cast<uint16_t>(0xdc00 + (codepoint & 1023)));
    } else output.push_back(static_cast<uint16_t>(codepoint));
  }
  output.push_back(0);
  return output;
}

class UnicodeTables {
 public:
  UnicodeTables() {
    const char *configured = std::getenv("MGR_NLS_DIR");
    const std::filesystem::path directory = configured && *configured
        ? configured : "/usr/share/wine/nls";
    const auto path = directory / "sortdefault.nls";
    std::ifstream source(path, std::ios::binary | std::ios::ate);
    if (!source) throw std::runtime_error("Cannot open Win32 Unicode tables " + path.string());
    const auto size = source.tellg();
    if (size < 16 || static_cast<uint64_t>(size) > 0xffffffff) {
      throw std::runtime_error("Invalid Win32 Unicode table size");
    }
    bytes_.resize(static_cast<size_t>(size));
    source.seekg(0);
    if (!source.read(reinterpret_cast<char *>(bytes_.data()), bytes_.size())) {
      throw std::runtime_error("Cannot read Win32 Unicode tables " + path.string());
    }
    case_base_ = dword(4);
    const uint32_t block = dword(8);
    types_ = uint64_t{block} + 4;
    type_index_ = uint64_t{block} + word(uint64_t{block} + 2) + 2;
    (void)word(types_);
    (void)word(type_index_ + 510);
    (void)word(case_base_ + 2);
  }

  uint16_t character_type(uint32_t type, uint16_t character) const {
    const uint64_t first = type_index_ + word(type_index_ + (character >> 8) * 2);
    const uint64_t second = type_index_ + word(first + ((character >> 4) & 15) * 2);
    const uint8_t index = byte(second + (character & 15));
    return word(types_ + (uint64_t{index} * 3 + type / 2) * 2);
  }

  std::vector<uint16_t> change_case(const std::vector<uint16_t> &input, bool lowercase) const {
    const uint64_t table = case_base_ + 4 + (lowercase ? word(case_base_ + 2) * 2 : 0);
    const bool high_planes = word(table) >= 0x500;
    std::vector<uint16_t> result;
    for (size_t index = 0; index < input.size(); ++index) {
      const uint16_t first = input[index];
      if (high_planes && first >= 0xd800 && first <= 0xdbff && index + 1 < input.size() &&
          input[index + 1] >= 0xdc00 && input[index + 1] <= 0xdfff) {
        const uint16_t second = input[++index];
        const uint32_t offset1 = word(table + (256 + first - 0xd800) * 2);
        const uint32_t offset2 = word(table + (offset1 + ((second >> 5) & 31)) * 2);
        const uint32_t offset = offset2 + 2 * (second & 31);
        const uint32_t delta = word(table + uint64_t{offset} * 2) |
                               (uint32_t{word(table + (uint64_t{offset} + 1) * 2)} << 16);
        const uint32_t mapped = 0x10000 + ((first - 0xd800) << 10) + second - 0xdc00 + delta;
        if (mapped >= 0x10000 && mapped <= 0x10ffff) {
          result.push_back(static_cast<uint16_t>(0xd800 + ((mapped - 0x10000) >> 10)));
          result.push_back(static_cast<uint16_t>(0xdc00 + ((mapped - 0x10000) & 1023)));
        } else if (mapped < 0x10000) result.push_back(static_cast<uint16_t>(mapped));
        else throw std::runtime_error("Invalid supplementary Unicode case mapping");
      } else {
        const uint32_t offset1 = word(table + (first >> 8) * 2);
        const uint32_t offset2 = word(table + (offset1 + ((first >> 4) & 15)) * 2);
        result.push_back(static_cast<uint16_t>(first + word(table + (offset2 + (first & 15)) * 2)));
      }
    }
    return result;
  }

 private:
  uint8_t byte(uint64_t offset) const {
    if (offset >= bytes_.size()) throw std::runtime_error("Invalid Win32 Unicode table offset");
    return bytes_[offset];
  }
  uint16_t word(uint64_t offset) const {
    return static_cast<uint16_t>(byte(offset) | (uint16_t{byte(offset + 1)} << 8));
  }
  uint32_t dword(uint64_t offset) const {
    return word(offset) | (uint32_t{word(offset + 2)} << 16);
  }
  std::vector<uint8_t> bytes_;
  uint64_t case_base_ = 0;
  uint64_t types_ = 0;
  uint64_t type_index_ = 0;
};

const UnicodeTables &unicode_tables() {
  static const UnicodeTables tables;
  return tables;
}

}  // namespace

Win32Bootstrap::Win32Bootstrap(GuestMemory &memory, const PeImage &image)
    : memory_(memory), image_(image), files_(memory, [this](uint32_t error) { set_last_error(error); }),
      sync_(memory, [this](uint32_t error) { set_last_error(error); }) {
  heaps_.emplace(kProcessHeap, true);
  next_heap_handle_ = kProcessHeap + 1;
  const char *locale = std::getenv("LC_ALL");
  if (!locale || !*locale) locale = std::getenv("LC_CTYPE");
  if (!locale || !*locale) locale = std::getenv("LANG");
  if (locale && std::string_view(locale).substr(0, 2) == "ru") {
    ansi_codepage_ = 1251;
    oem_codepage_ = 866;
  }
  files_.setACP(ansi_codepage_);
  sync_.setACP(ansi_codepage_);
  if (const char *override_path = std::getenv("MGR_USER_PROFILE")) {
    const std::filesystem::path supplied(override_path);
    if (!supplied.is_absolute() || !std::filesystem::is_directory(supplied)) {
      throw std::invalid_argument("MGR_USER_PROFILE must name an existing absolute Unix directory");
    }
    std::string path = std::filesystem::canonical(supplied).string();
    // Unix permits characters that cannot be represented by our Z: mapping.
    if (path.find_first_of("\\:*?\"<>|") != std::string::npos ||
        std::any_of(path.begin(), path.end(), [](unsigned char c) { return c < 32; })) {
      throw std::invalid_argument("MGR_USER_PROFILE cannot be represented as a Windows path");
    }
    (void)utf16(path);  // Reject malformed UTF-8 before publishing any overrides.
    std::replace(path.begin(), path.end(), '/', '\\');
    const std::string profile = "Z:" + path;
    const std::string separator = path.back() == '\\' ? "" : "\\";
    profile_environment_ = {"USERPROFILE=" + profile, "HOMEDRIVE=Z:",
                            "HOMEPATH=" + path,
                            "APPDATA=" + profile + separator + "AppData\\Roaming",
                            "LOCALAPPDATA=" + profile + separator + "AppData\\Local"};
  }
}

void Win32Bootstrap::set_executable_path(std::string path) {
  if (command_line_) throw std::runtime_error("Process path changed after command-line initialization");
  if (path.empty() || path.find('"') != std::string::npos) {
    throw std::invalid_argument("Invalid guest executable path");
  }
  files_.set_executable_path(path);
  if (path.front() == '/') path.insert(0, "Z:");
  std::replace(path.begin(), path.end(), '/', '\\');
  executable_path_ = std::move(path);
}

uint32_t Win32Bootstrap::import_thunk(const std::string &module, const std::string &name) {
  const std::string key = lower(module) + "!" + name;
  if (const auto found = names_.find(key); found != names_.end()) return found->second;
  if (next_thunk_ >= 0xff100000) throw std::runtime_error("Win32 thunk space exhausted");
  const uint32_t thunk = next_thunk_;
  const uint32_t page = thunk & ~(static_cast<uint32_t>(memory_.page_size()) - 1);
  if (!memory_.accessible(page, memory_.page_size(), GuestPermission::None)) {
    memory_.map_zeroed(page, memory_.page_size(), GuestPermission::Read | GuestPermission::Execute);
  }
  imports_.emplace(thunk, Import{lower(module), name});
  names_.emplace(key, thunk);
  next_thunk_ += 32;
  return thunk;
}

void Win32Bootstrap::install_imports() {
  if (installed_) throw std::runtime_error("Win32 imports already installed");
  for (const auto &import : image_.imports()) {
    const uint32_t thunk = import_thunk(import.module,
        import.by_ordinal ? "#" + std::to_string(import.ordinal) : import.name);
    const uint32_t page = import.iat_address &
                          ~(static_cast<uint32_t>(memory_.page_size()) - 1);
    const uint32_t old = section_protection(image_, import.iat_address);
    memory_.protect(page, memory_.page_size(), kReadWrite);
    memory_.write<uint32_t>(import.iat_address, thunk);
    memory_.protect(page, memory_.page_size(), permissions(old));
  }
  installed_ = true;
}

bool Win32Bootstrap::handles(uint32_t pc) const { return imports_.find(pc) != imports_.end(); }

std::string Win32Bootstrap::guest_string(uint32_t address, bool wide) const {
  if (!address) return {};
  std::string result;
  for (uint64_t index = 0; index < 32768; ++index) {
    const uint64_t at = uint64_t{address} + index * (wide ? 2 : 1);
    if (at + (wide ? 2 : 1) > GuestMemory::kAddressSpaceSize) break;
    const uint32_t character = wide ? memory_.read<uint16_t>(static_cast<uint32_t>(at))
                                    : memory_.read<uint8_t>(static_cast<uint32_t>(at));
    if (!character) return result;
    if (wide && character >= 0x80) throw std::runtime_error("Non-ASCII Win32 module name");
    result.push_back(static_cast<char>(character));
  }
  throw std::runtime_error("Unterminated Win32 string");
}

void Win32Bootstrap::set_last_error(uint32_t value) {
  last_error_ = value;
  if (memory_.accessible(kTeb + 0x34, 4, GuestPermission::Write)) {
    memory_.write<uint32_t>(kTeb + 0x34, value);
  }
}

uint32_t Win32Bootstrap::allocate(uint32_t size, uint32_t heap, bool zero) {
  (void)zero;  // Fresh anonymous guest pages are zero initialized.
  if (!heaps_.count(heap)) { set_last_error(kInvalidHandle); return 0; }
  uint32_t mapped;
  try { mapped = rounded_size(size, memory_.page_size()); }
  catch (const std::bad_alloc &) { set_last_error(kOutOfMemory); return 0; }
  if (mapped > 0x40000000 - next_heap_) { set_last_error(kOutOfMemory); return 0; }
  const uint32_t address = next_heap_;
  memory_.map_zeroed(address, mapped, kReadWrite);
  allocations_.emplace(address, Allocation{address, mapped, size, heap, 4});
  next_heap_ += mapped;
  return address;
}

void Win32Bootstrap::initialize_process_strings() {
  if (command_line_) return;
  const std::string command = "\"" + (executable_path_.empty() ?
      "METAL GEAR RISING REVENGEANCE.exe" : executable_path_) + "\"";
  const auto wide = utf16(command);
  bool valid, substituted;
  const auto bytes = encode_bytes(decode_wide(wide, valid), ansi_codepage_, '?', substituted);
  command_line_ = allocate(bytes.size(), kProcessHeap, true);
  if (!command_line_) throw std::bad_alloc();
  std::memcpy(memory_.translate(command_line_, bytes.size(), GuestPermission::Write),
              bytes.data(), bytes.size());
  command_line_wide_ = allocate(wide.size() * sizeof(uint16_t), kProcessHeap, true);
  if (!command_line_wide_) throw std::bad_alloc();
  std::memcpy(memory_.translate(command_line_wide_, wide.size() * sizeof(uint16_t),
                                GuestPermission::Write), wide.data(), wide.size() * sizeof(uint16_t));
}

uint32_t Win32Bootstrap::argument_count(const Import &import) const {
  if (import.module != "kernel32.dll" && import.module != "kernelbase.dll") {
    throw std::runtime_error("Unimplemented Win32 import " + import.module + "!" + import.name);
  }
  for (const Api &api : kApis) if (import.name == api.name) return api.arguments;
  if (auto count = Win32Files::argument_count(import.name)) return *count;
  if (auto count = Win32Sync::argument_count(import.name)) return *count;
  throw std::runtime_error("Unimplemented Win32 import " + import.module + "!" + import.name);
}

void Win32Bootstrap::invoke(State &state, uint32_t pc) {
  const auto found = imports_.find(pc);
  if (found == imports_.end()) throw std::runtime_error("Unknown Win32 thunk");
  const Import import = found->second;
  const uint32_t count = argument_count(import);
  const uint32_t stack = state.gpr.rsp.dword;
  const uint64_t end = uint64_t{stack} + 4 + count * 4;
  if (end > GuestMemory::kAddressSpaceSize) throw std::runtime_error("Win32 stack wraps guest memory");
  const uint32_t return_pc = memory_.read<uint32_t>(stack);
  if (std::getenv("MGR_TRACE_STACK"))
    std::fprintf(stderr, "[Win32] %s!%s pc=%08x esp=%08x ret=%08x argc=%u\n",
                 import.module.c_str(), import.name.c_str(), pc, stack, return_pc, count);
  else
    std::fprintf(stderr, "[Win32] %s!%s pc=%08x\n", import.module.c_str(), import.name.c_str(), pc);
  std::vector<uint32_t> arguments;
  for (uint32_t index = 0; index < count; ++index) {
    arguments.push_back(memory_.read<uint32_t>(stack + 4 + index * 4));
  }
  const uint32_t result = execute(import, arguments);
  state.gpr.rax.dword = result;
  state.gpr.rsp.dword = static_cast<uint32_t>(end);
  state.gpr.rip.dword = return_pc;
}

uint32_t Win32Bootstrap::execute(const Import &import, const std::vector<uint32_t> &a) {
  const std::string &name = import.name;
  if (auto result = files_.invoke(name, a)) return *result;
  if (auto result = sync_.invoke(name, a)) return *result;
  if (name == "SetUnhandledExceptionFilter") {
    const uint32_t previous = unhandled_filter_;
    unhandled_filter_ = a[0];
    return previous;
  }
  if (name == "IsProcessorFeaturePresent") {
    // Match the virtual x86 CPUID baseline in runtime.cpp: CX8/MMX/SSE/SSE2/TSC.
    switch (a[0]) {
      case 2: case 3: case 6: case 8: case 10: return 1;
      default: return 0;
    }
  }
  if (name == "GetCurrentProcessId") return static_cast<uint32_t>(getpid());
  if (name == "GetCurrentThreadId") return thread_id();
  if (name == "GetCurrentProcess") return 0xffffffff;
  if (name == "GetCurrentThread") return 0xfffffffe;
  if (name == "GetLastError") {
    return memory_.accessible(kTeb + 0x34, 4, GuestPermission::Read)
               ? memory_.read<uint32_t>(kTeb + 0x34) : last_error_;
  }
  if (name == "SetLastError") { set_last_error(a[0]); return 0; }
  if (name == "GetTickCount") {
    return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
  }
  if (name == "GetSystemTimeAsFileTime") {
    const uint64_t ticks = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count() / 100 + 116444736000000000ULL;
    memory_.write<uint64_t>(a[0], ticks);
    return 0;
  }
  if (name == "QueryPerformanceCounter" || name == "QueryPerformanceFrequency") {
    const int64_t value = name == "QueryPerformanceFrequency" ? 1000000000LL :
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    memory_.write<int64_t>(a[0], value);
    return 1;
  }
  if (name == "GetStartupInfoW") {
    std::array<uint32_t, 17> info{};
    info[0] = sizeof(info);
    std::memcpy(memory_.translate(a[0], sizeof(info), GuestPermission::Write), info.data(), sizeof(info));
    return 0;
  }
  if (name == "GetCommandLineA" || name == "GetCommandLineW") {
    initialize_process_strings();
    return name == "GetCommandLineA" ? command_line_ : command_line_wide_;
  }
  if (name == "GetModuleFileNameA" || name == "GetModuleFileNameW") {
    if (a[0] && a[0] != image_.image_base()) {
      throw std::runtime_error("GetModuleFileName requires an implemented module image");
    }
    if (executable_path_.empty()) throw std::runtime_error("Guest executable path is not configured");
    if (!a[2]) { set_last_error(122); return 0; }
    const auto wide = utf16(executable_path_);
    const bool wide_output = name.back() == 'W';
    bool valid, substituted;
    const auto bytes = encode_bytes(decode_wide(wide, valid), ansi_codepage_, '?', substituted);
    const uint32_t length = static_cast<uint32_t>((wide_output ? wide.size() : bytes.size()) - 1);
    const uint32_t copied = std::min(length, a[2] - 1);
    if (wide_output) {
      std::memcpy(memory_.translate(a[1], uint64_t{copied} * 2, GuestPermission::Write),
                  wide.data(), uint64_t{copied} * 2);
      memory_.write<uint16_t>(a[1] + copied * 2, 0);
    } else {
      std::memcpy(memory_.translate(a[1], copied, GuestPermission::Write), bytes.data(), copied);
      memory_.write<uint8_t>(a[1] + copied, 0);
    }
    if (length >= a[2]) { set_last_error(122); return a[2]; }
    return length;
  }
  if (name == "IsValidCodePage" || name == "GetCPInfo") {
    const uint32_t codepage = a[0] == 0 || a[0] == 3 ? ansi_codepage_ :
                               a[0] == 1 ? oem_codepage_ : a[0];
    const bool supported = codepage == 65001 || codepage_table(codepage);
    if (name == "IsValidCodePage") return supported;
    if (!supported) { set_last_error(kInvalidParameter); return 0; }
    std::array<uint8_t, 20> info{};
    info[0] = codepage == 65001 ? 4 : 1;
    info[4] = '?';
    std::memcpy(memory_.translate(a[1], info.size(), GuestPermission::Write), info.data(), info.size());
    return 1;
  }
  if (name == "GetStringTypeW" || name == "LCMapStringW") {
    const bool classify = name == "GetStringTypeW";
    const uint32_t source = a[classify ? 1 : 2];
    const int32_t count = static_cast<int32_t>(a[classify ? 2 : 3]);
    if (!source || count < -1 || (!classify && !count)) {
      set_last_error(kInvalidParameter); return 0;
    }
    if (classify && a[0] != 1 && a[0] != 2 && a[0] != 4) {
      set_last_error(kInvalidParameter); return 0;
    }
    std::vector<uint16_t> input;
    if (count >= 0) {
      const auto *bytes = memory_.translate(source, uint64_t{static_cast<uint32_t>(count)} * 2);
      input.resize(count);
      std::memcpy(input.data(), bytes, input.size() * 2);
    } else {
      for (uint64_t address = source; address + 2 <= GuestMemory::kAddressSpaceSize; address += 2) {
        const uint16_t character = memory_.read<uint16_t>(static_cast<uint32_t>(address));
        input.push_back(character);
        if (!character) break;
      }
      if (input.empty() || input.back()) throw std::runtime_error("Unterminated Win32 Unicode input");
    }
    if (classify) {
      if (input.empty()) return 1;
      std::vector<uint16_t> result;
      result.reserve(input.size());
      for (uint16_t character : input) result.push_back(unicode_tables().character_type(a[0], character));
      std::memcpy(memory_.translate(a[3], result.size() * 2, GuestPermission::Write),
                  result.data(), result.size() * 2);
      return 1;
    }
    if (static_cast<int32_t>(a[5]) < 0 || (!a[4] && a[5])) {
      set_last_error(kInvalidParameter); return 0;
    }
    const uint32_t flags = a[1] & ~uint32_t{0x40000000};
    const uint32_t casing = flags & 0x300;
    if ((!casing && !(flags & 0x800)) || casing == 0x300 ||
        (flags & ~uint32_t{0x01000b00}) ||
        (source == a[4] && (flags & ~uint32_t{0x300}))) {
      set_last_error(1004); return 0;
    }
    const uint32_t language = a[0] & 0x3ff;
    if ((flags & 0x01000000) && a[0] != 0 && a[0] != 0x400 && a[0] != 0x800 &&
        a[0] != 0x7f && language != 9 && language != 0x19) {
      throw std::runtime_error("Locale-specific Unicode casing is not implemented for this locale");
    }
    auto result = casing ? unicode_tables().change_case(input, casing == 0x100) : input;
    if (flags & 0x800) {
      for (auto &character : result) character = static_cast<uint16_t>((character << 8) | (character >> 8));
    }
    if (!a[5]) return static_cast<uint32_t>(result.size());
    if (result.size() > a[5]) { set_last_error(122); return 0; }
    std::memcpy(memory_.translate(a[4], result.size() * 2, GuestPermission::Write),
                result.data(), result.size() * 2);
    return static_cast<uint32_t>(result.size());
  }
  if (name == "WideCharToMultiByte" || name == "MultiByteToWideChar") {
    const uint32_t codepage = a[0] == 0 || a[0] == 3 ? ansi_codepage_ :
                               a[0] == 1 ? oem_codepage_ : a[0];
    if ((codepage != 65001 && !codepage_table(codepage)) || !a[2] || !a[3] ||
        (static_cast<int32_t>(a[3]) < 0 && a[3] != 0xffffffff) ||
        static_cast<int32_t>(a[5]) < 0 || (!a[4] && a[5])) {
      set_last_error(kInvalidParameter); return 0;
    }
    const bool wide_input = name == "WideCharToMultiByte";
    const uint32_t supported_flags = wide_input ? 0x480 : 9;
    if (a[1] & ~supported_flags) {
      throw std::runtime_error("Unsupported " + name + " flags");
    }
    if (wide_input && codepage == 65001 && (a[6] || a[7])) {
      set_last_error(kInvalidParameter); return 0;
    }
    bool valid = true;
    std::vector<uint32_t> codepoints;
    if (wide_input) {
      std::vector<uint16_t> units;
      for (uint64_t index = 0; index < a[3]; ++index) {
        const uint64_t address = uint64_t{a[2]} + index * 2;
        if (address + 2 > GuestMemory::kAddressSpaceSize) {
          throw std::runtime_error("WideCharToMultiByte input wraps guest memory");
        }
        const uint16_t unit = memory_.read<uint16_t>(static_cast<uint32_t>(address));
        units.push_back(unit);
        if (a[3] == 0xffffffff && !unit) break;
      }
      codepoints = decode_wide(units, valid);
    } else {
      std::vector<uint8_t> bytes;
      for (uint64_t index = 0; index < a[3]; ++index) {
        const uint64_t address = uint64_t{a[2]} + index;
        if (address == GuestMemory::kAddressSpaceSize) {
          throw std::runtime_error("MultiByteToWideChar input wraps guest memory");
        }
        const uint8_t byte = memory_.read<uint8_t>(static_cast<uint32_t>(address));
        bytes.push_back(byte);
        if (a[3] == 0xffffffff && !byte) break;
      }
      codepoints = decode_bytes(bytes, codepage, valid);
    }
    if (!valid && (a[1] & (wide_input ? 0x80 : 8))) {
      set_last_error(1113); return 0;
    }
    if (wide_input) {
      const uint8_t replacement = a[6] ? memory_.read<uint8_t>(a[6]) : '?';
      bool substituted;
      const auto output = encode_bytes(codepoints, codepage, replacement, substituted);
      if (a[7]) memory_.write<uint32_t>(a[7], substituted);
      if (!a[5]) return static_cast<uint32_t>(output.size());
      if (output.size() > a[5]) { set_last_error(122); return 0; }
      std::memcpy(memory_.translate(a[4], output.size(), GuestPermission::Write),
                  output.data(), output.size());
      return static_cast<uint32_t>(output.size());
    }
    const auto output = encode_wide(codepoints);
    if (!a[5]) return static_cast<uint32_t>(output.size());
    if (output.size() > a[5]) { set_last_error(122); return 0; }
    std::memcpy(memory_.translate(a[4], output.size() * 2, GuestPermission::Write),
                output.data(), output.size() * 2);
    return static_cast<uint32_t>(output.size());
  }
  if (name == "GetEnvironmentStringsW") {
    std::vector<uint16_t> values;
    for (char **entry = environ; entry && *entry; ++entry) {
      if (!profile_environment_.empty()) {
        const std::string_view text(*entry);
        const auto key = lower(std::string(text.substr(0, text.find('='))));
        if (key == "userprofile" || key == "homedrive" || key == "homepath" ||
            key == "appdata" || key == "localappdata") continue;
      }
      const auto converted = utf16(*entry);
      values.insert(values.end(), converted.begin(), converted.end());
    }
    for (const auto &entry : profile_environment_) {
      const auto converted = utf16(entry);
      values.insert(values.end(), converted.begin(), converted.end());
    }
    if (values.empty()) values.push_back(0);
    values.push_back(0);
    environment_wide_ = allocate(values.size() * sizeof(uint16_t), kProcessHeap, true);
    if (!environment_wide_) return 0;
    std::memcpy(memory_.translate(environment_wide_, values.size() * sizeof(uint16_t),
                                  GuestPermission::Write), values.data(), values.size() * sizeof(uint16_t));
    return environment_wide_;
  }
  if (name == "FreeEnvironmentStringsW") {
    auto found = allocations_.find(a[0]);
    if (found == allocations_.end() || found->second.heap != kProcessHeap) {
      set_last_error(kInvalidParameter); return 0;
    }
    memory_.unmap(found->first, found->second.mapped_size);
    allocations_.erase(found);
    return 1;
  }
  if (name == "GetModuleHandleA" || name == "GetModuleHandleW" ||
      name == "LoadLibraryA" || name == "LoadLibraryW") {
    if (!a[0]) {
      if (name.rfind("GetModule", 0) == 0) return image_.image_base();
      set_last_error(kInvalidParameter); return 0;
    }
    std::string module = lower(guest_string(a[0], name.back() == 'W'));
    const size_t slash = module.find_last_of("/\\");
    if (slash != std::string::npos) module.erase(0, slash + 1);
    if (module == "kernel32" || module == "kernel32.dll") return kKernel32;
    if (module == "kernelbase" || module == "kernelbase.dll") return kKernelBase;
    if (module == "metal gear rising revengeance.exe") return image_.image_base();
    throw std::runtime_error("Unimplemented Win32 module " + module + " requested by " + name);
  }
  if (name == "GetProcAddress") {
    const std::string module = a[0] == kKernel32 ? "kernel32.dll" :
                               a[0] == kKernelBase ? "kernelbase.dll" : "";
    const std::string symbol = a[1] <= 0xffff ? "#" + std::to_string(a[1]) : guest_string(a[1]);
    if (module.empty()) throw std::runtime_error("Unsupported GetProcAddress module for " + symbol);
    for (const Api &api : kApis) if (symbol == api.name) return import_thunk(module, symbol);
    if (Win32Files::argument_count(symbol) || Win32Sync::argument_count(symbol)) return import_thunk(module, symbol);
    throw std::runtime_error("Unimplemented dynamic Win32 import " + module + "!" + symbol);
  }
  if (name == "EncodePointer") return rotate_right(a[0] ^ 0x4d475241u, 13);
  if (name == "DecodePointer") return rotate_right(a[0], 19) ^ 0x4d475241u;
  if (name == "HeapCreate") {
    if (a[0] & ~uint32_t{0x40005}) throw std::runtime_error("Unsupported HeapCreate flags");
    if (a[2]) throw std::runtime_error("Fixed maximum heaps are not implemented");
    const uint32_t handle = next_heap_handle_++;
    heaps_.emplace(handle, true);
    return handle;
  }
  if (name == "GetProcessHeap") return kProcessHeap;
  if (name == "HeapDestroy") {
    if (!heaps_.count(a[0]) || a[0] == kProcessHeap) { set_last_error(kInvalidHandle); return 0; }
    for (auto it = allocations_.begin(); it != allocations_.end();) {
      if (it->second.heap == a[0]) {
        memory_.unmap(it->first, it->second.mapped_size);
        it = allocations_.erase(it);
      } else ++it;
    }
    heaps_.erase(a[0]);
    return 1;
  }
  if (name == "HeapSetInformation") {
    if (a[0] && !heaps_.count(a[0])) { set_last_error(kInvalidHandle); return 0; }
    if (a[1] == 1 && !a[2] && a[3] == 0) return 1;  // Enable corruption termination.
    if (a[1] == 0 && a[3] == 4) {
      if (memory_.read<uint32_t>(a[2]) == 0) return 1;
      set_last_error(kInvalidParameter);
      return 0;
    }
    throw std::runtime_error("Unsupported HeapSetInformation class");
  }
  if (name == "HeapQueryInformation") {
    if (!heaps_.count(a[0])) { set_last_error(kInvalidHandle); return 0; }
    if (a[1] != 0) throw std::runtime_error("Unsupported HeapQueryInformation class");
    if (a[4]) memory_.write<uint32_t>(a[4], 4);
    if (a[3] < 4) { set_last_error(122); return 0; }
    memory_.write<uint32_t>(a[2], 0);
    return 1;
  }
  if (name == "HeapAlloc") {
    if (a[1] & ~uint32_t{9}) throw std::runtime_error("Unsupported HeapAlloc flags");
    return allocate(a[2], a[0], (a[1] & 8) != 0);
  }
  if (name == "HeapFree" || name == "HeapSize" || name == "HeapReAlloc") {
    auto found = allocations_.find(a[2]);
    if (!heaps_.count(a[0]) || found == allocations_.end() || found->second.heap != a[0]) {
      set_last_error(kInvalidParameter);
      return name == "HeapSize" ? 0xffffffff : 0;
    }
    if (name == "HeapSize") return found->second.requested_size;
    if (name == "HeapFree") {
      if (a[1]) throw std::runtime_error("Unsupported HeapFree flags");
      memory_.unmap(found->first, found->second.mapped_size);
      allocations_.erase(found);
      return 1;
    }
    if (a[1] & ~uint32_t{0x19}) throw std::runtime_error("Unsupported HeapReAlloc flags");
    const uint32_t old_size = found->second.requested_size;
    if (a[3] <= found->second.mapped_size) {
      if ((a[1] & 8) && a[3] > old_size) {
        std::memset(memory_.translate(a[2] + old_size, a[3] - old_size, GuestPermission::Write),
                    0, a[3] - old_size);
      }
      found->second.requested_size = a[3];
      return a[2];
    }
    if (a[1] & 0x10) { set_last_error(kOutOfMemory); return 0; }
    const uint32_t address = allocate(a[3], a[0], (a[1] & 8) != 0);
    if (!address) return 0;
    std::memcpy(memory_.translate(address, old_size, GuestPermission::Write),
                memory_.translate(a[2], old_size), old_size);
    memory_.unmap(found->first, found->second.mapped_size);
    allocations_.erase(found);
    return address;
  }
  if (name == "VirtualAlloc") {
    if (!a[1] || !(a[2] & 0x3000) || a[2] & ~uint32_t{0x3000}) {
      set_last_error(kInvalidParameter); return 0;
    }
    const uint32_t page_mask = static_cast<uint32_t>(memory_.page_size()) - 1;
    const uint32_t alignment_mask = (a[2] & 0x2000) ? 0xffffu : page_mask;
    const uint32_t address = a[0] ? a[0] & ~alignment_mask :
        rounded_size(next_virtual_, 65536);
    const uint64_t requested = uint64_t{a[1]} + (a[0] ? a[0] - address : 0);
    if (requested > 0xffffffff) { set_last_error(kOutOfMemory); return 0; }
    const uint32_t size = rounded_size(static_cast<uint32_t>(requested), memory_.page_size());
    if (uint64_t{address} + size > 0x70000000) { set_last_error(kOutOfMemory); return 0; }
    const auto mode = permissions(a[3]);
    auto it = allocations_.upper_bound(address);
    if (it != allocations_.begin()) --it;
    if (a[0] && (a[2] & 0x1000) && !(a[2] & 0x2000) &&
        it != allocations_.end() && !it->second.heap && address >= it->first &&
        uint64_t{address} + size <= uint64_t{it->first} + it->second.mapped_size) {
      memory_.protect(address, size, mode);
      it->second.protection = a[3];
      return address;
    }
    for (uint32_t offset = 0; offset < size; offset += memory_.page_size()) {
      if (memory_.accessible(address + offset, 1, GuestPermission::None)) {
        set_last_error(487); return 0;
      }
    }
    memory_.map_zeroed(address, size, (a[2] & 0x1000) ? mode : GuestPermission::None);
    allocations_.emplace(address, Allocation{address, size, a[1], 0,
                                            (a[2] & 0x1000) ? a[3] : 1});
    if (!a[0]) next_virtual_ = address + size;
    return address;
  }
  if (name == "VirtualFree") {
    auto it = allocations_.upper_bound(a[0]);
    if (it != allocations_.begin()) --it;
    if (it == allocations_.end() || it->second.heap || a[0] < it->first ||
        uint64_t{a[0]} >= uint64_t{it->first} + it->second.mapped_size) {
      set_last_error(487); return 0;
    }
    if (a[2] == 0x8000 && a[1] == 0 && a[0] == it->first) {
      memory_.unmap(it->first, it->second.mapped_size);
      allocations_.erase(it);
      return 1;
    }
    if (a[2] == 0x4000) {
      const uint32_t start = a[0] & ~(static_cast<uint32_t>(memory_.page_size()) - 1);
      const uint64_t requested = a[1] ? uint64_t{a[1]} + a[0] - start :
          (a[0] == it->first ? it->second.mapped_size : 0);
      if (!requested || requested > 0xffffffff ||
          uint64_t{start} + rounded_size(static_cast<uint32_t>(requested), memory_.page_size()) >
              uint64_t{it->first} + it->second.mapped_size) {
        set_last_error(kInvalidParameter); return 0;
      }
      const uint32_t size = rounded_size(static_cast<uint32_t>(requested), memory_.page_size());
      memory_.protect(start, size, kReadWrite);
      std::memset(memory_.translate(start, size, GuestPermission::Write), 0, size);
      memory_.protect(start, size, GuestPermission::None);
      if (start == it->first && size == it->second.mapped_size) it->second.protection = 1;
      return 1;
    }
    set_last_error(kInvalidParameter); return 0;
  }
  if (name == "VirtualProtect") {
    if (!a[1]) { set_last_error(kInvalidParameter); return 0; }
    const uint32_t mask = static_cast<uint32_t>(memory_.page_size()) - 1;
    const uint32_t start = a[0] & ~mask;
    const uint64_t length = uint64_t{a[1]} + a[0] - start;
    if (length > 0xffffffff || !memory_.accessible(start, length, GuestPermission::None)) {
      set_last_error(487); return 0;
    }
    const bool readable = memory_.accessible(a[0], 1, GuestPermission::Read);
    const bool writable = memory_.accessible(a[0], 1, GuestPermission::Write);
    const bool executable = memory_.accessible(a[0], 1, GuestPermission::Execute);
    const uint32_t old = executable ? (writable ? 0x40 : readable ? 0x20 : 0x10) :
                         writable ? 4 : readable ? 2 : 1;
    const auto mode = permissions(a[2]);
    auto allocation = allocations_.upper_bound(a[0]);
    if (allocation != allocations_.begin()) {
      --allocation;
    }
    memory_.write<uint32_t>(a[3], old);
    memory_.protect(start, length, mode);
    if (allocation != allocations_.end() && a[0] >= allocation->first &&
        uint64_t{a[0]} < uint64_t{allocation->first} + allocation->second.mapped_size) {
      allocation->second.protection = a[2];
    }
    return 1;
  }
  if (name.rfind("Tls", 0) == 0 || name.rfind("Fls", 0) == 0) {
    const bool fiber = name[0] == 'F';
    auto &values = fiber ? fls_ : tls_;
    const std::string operation = name.substr(3);
    if (operation == "Alloc") {
      for (uint32_t index = 0; index < (fiber ? 128u : 1088u); ++index) {
        if (values.count(index)) continue;
        values.emplace(index, 0);
        if (fiber) fls_callbacks_[index] = a[0];
        return index;
      }
      set_last_error(kOutOfMemory); return 0xffffffff;
    }
    const auto found = values.find(a[0]);
    if (found == values.end()) { set_last_error(kInvalidParameter); return 0; }
    if (operation == "GetValue") { set_last_error(0); return found->second; }
    if (operation == "SetValue") { found->second = a[1]; return 1; }
    if (operation == "Free") {
      if (fiber && found->second && fls_callbacks_[a[0]]) {
        throw std::runtime_error("FlsFree requires a guest callback dispatch");
      }
      values.erase(found);
      if (fiber) fls_callbacks_.erase(a[0]);
      return 1;
    }
  }
  if (name == "InitializeCriticalSection" || name == "InitializeCriticalSectionAndSpinCount") {
    std::array<uint32_t, 6> value{};
    value[1] = 0xffffffff;
    if (a.size() == 2) value[5] = a[1];
    std::memcpy(memory_.translate(a[0], sizeof(value), GuestPermission::Write), value.data(), sizeof(value));
    return name == "InitializeCriticalSection" ? 0 : 1;
  }
  if (name == "SetCriticalSectionSpinCount") {
    const uint32_t previous = memory_.read<uint32_t>(a[0] + 20);
    memory_.write<uint32_t>(a[0] + 20, a[1]);
    return previous;
  }
  if (name == "DeleteCriticalSection") {
    if (memory_.read<uint32_t>(a[0] + 8)) throw std::runtime_error("Deleting an owned critical section");
    std::memset(memory_.translate(a[0], 24, GuestPermission::Write), 0, 24);
    return 0;
  }
  if (name == "EnterCriticalSection") {
    const uint32_t owner = memory_.read<uint32_t>(a[0] + 12);
    if (owner && owner != thread_id()) throw std::runtime_error("Contended guest critical section");
    memory_.write<uint32_t>(a[0] + 12, thread_id());
    memory_.write<uint32_t>(a[0] + 8, memory_.read<uint32_t>(a[0] + 8) + 1);
    memory_.write<uint32_t>(a[0] + 4, memory_.read<uint32_t>(a[0] + 4) + 1);
    return 0;
  }
  if (name == "LeaveCriticalSection") {
    const uint32_t recursion = memory_.read<uint32_t>(a[0] + 8);
    if (!recursion || memory_.read<uint32_t>(a[0] + 12) != thread_id()) {
      throw std::runtime_error("Leaving an unowned critical section");
    }
    memory_.write<uint32_t>(a[0] + 8, recursion - 1);
    memory_.write<uint32_t>(a[0] + 4, memory_.read<uint32_t>(a[0] + 4) - 1);
    if (recursion == 1) memory_.write<uint32_t>(a[0] + 12, 0);
    return 0;
  }
  if (name.rfind("Interlocked", 0) == 0) {
    if (a[0] & 3) throw std::runtime_error("Misaligned Win32 interlocked operand");
    auto *value = reinterpret_cast<uint32_t *>(memory_.translate(a[0], 4, kReadWrite));
    if (name == "InterlockedIncrement") return __atomic_add_fetch(value, 1, __ATOMIC_SEQ_CST);
    if (name == "InterlockedDecrement") return __atomic_sub_fetch(value, 1, __ATOMIC_SEQ_CST);
    if (name == "InterlockedExchange") return __atomic_exchange_n(value, a[1], __ATOMIC_SEQ_CST);
    if (name == "InterlockedExchangeAdd") return __atomic_fetch_add(value, a[1], __ATOMIC_SEQ_CST);
    uint32_t expected = a[2];
    __atomic_compare_exchange_n(value, &expected, a[1], false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
  }
  if (name == "IsDebuggerPresent") return 0;
  if (name == "GetACP") return ansi_codepage_;
  if (name == "GetOEMCP") return oem_codepage_;
  // On Windows NT this compatibility API returns its argument without changing
  // the process handle table. The CRT maintains its own file descriptor array.
  if (name == "SetHandleCount") return a[0];
  if (name == "GetStdHandle") {
    if (a[0] >= 0xfffffff4 && a[0] <= 0xfffffff6) return 0x100 + (0xfffffff6 - a[0]);
    set_last_error(kInvalidParameter); return 0xffffffff;
  }
  if (name == "GetFileType") {
    if (a[0] < 0x100 || a[0] > 0x102) { set_last_error(kInvalidHandle); return 0; }
    const int descriptor = static_cast<int>(a[0] - 0x100);
    struct stat info{};
    if (fstat(descriptor, &info)) { set_last_error(kInvalidHandle); return 0; }
    if (S_ISCHR(info.st_mode)) return 2;
    if (S_ISFIFO(info.st_mode) || S_ISSOCK(info.st_mode)) return 3;
    return S_ISREG(info.st_mode) ? 1 : 0;
  }
  if (name == "ReadFile" || name == "WriteFile") {
    if (a[0] < 0x100 || a[0] > 0x102) { set_last_error(kInvalidHandle); return 0; }
    if (a[4]) throw std::runtime_error("Overlapped standard stream IO is not implemented");
    auto *buffer = memory_.translate(a[1], a[2], name == "ReadFile" ? GuestPermission::Write : GuestPermission::Read);
    const int descriptor = static_cast<int>(a[0] - 0x100);
    ssize_t count;
    do { count = name == "ReadFile" ? read(descriptor, buffer, a[2]) : write(descriptor, buffer, a[2]); }
    while (count < 0 && errno == EINTR);
    if (a[3]) memory_.write<uint32_t>(a[3], count >= 0 ? static_cast<uint32_t>(count) : 0);
    if (count < 0) { set_last_error(5); return 0; }
    return 1;
  }
  if (name == "OutputDebugStringA") {
    const auto text = guest_string(a[0]);
    std::fprintf(stderr, "[Guest] %s", text.c_str());
    return 0;
  }
  throw std::runtime_error("Unimplemented Win32 import " + import.module + "!" + name);
}

}  // namespace mgr::arm64
