#include "win32_files.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <fcntl.h>
#include <limits>
#include <stdexcept>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace mgr::arm64 {
namespace {

constexpr uint32_t kInvalidHandle = 0xffffffff;
constexpr uint32_t kReadAccess = 1, kWriteAccess = 2, kDeleteAccess = 4;

struct ApiError : std::runtime_error {
  uint32_t code;
  explicit ApiError(uint32_t value) : std::runtime_error("Win32 file API error"), code(value) {}
};

uint32_t windows_error(int error) {
  switch (error) {
    case ENOENT: return 2;
    case ENOTDIR: return 3;
    case EACCES: case EPERM: case EROFS: case EISDIR: return 5;
    case EBADF: return 6;
    case ENOMEM: return 8;
    case EXDEV: return 17;
    case EMFILE: case ENFILE: return 4;
    case EEXIST: return 80;
    case ENOSPC: case EDQUOT: return 112;
    case ENOTEMPTY: return 145;
    case ENAMETOOLONG: return 206;
    case EINVAL: return 87;
    case EBUSY: case ETXTBSY: return 32;
    default: return 31;
  }
}

[[noreturn]] void system_error() { throw ApiError(windows_error(errno)); }

static constexpr uint16_t kCp1251[] = {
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

static constexpr uint16_t kCp1252[] = {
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

std::u32string decode(const std::string &input, const std::string &encoding) {
  std::u32string output;
  if (encoding == "CP1251" || encoding == "CP1252") {
    const auto *table = encoding == "CP1251" ? kCp1251 : kCp1252;
    for (uint8_t value : input) output.push_back(value < 128 ? value : table[value - 128]);
    return output;
  }
  for (size_t index = 0; index < input.size();) {
    uint32_t value = 0;
    if (encoding == "UTF-8") {
      const uint8_t first = input[index++];
      unsigned trailing;
      uint32_t minimum;
      if (first < 0x80) { value = first; trailing = 0; minimum = 0; }
      else if (first >= 0xc2 && first <= 0xdf) { value = first & 0x1f; trailing = 1; minimum = 0x80; }
      else if (first >= 0xe0 && first <= 0xef) { value = first & 0x0f; trailing = 2; minimum = 0x800; }
      else if (first >= 0xf0 && first <= 0xf4) { value = first & 7; trailing = 3; minimum = 0x10000; }
      else throw ApiError(1113);
      if (trailing > input.size() - index) throw ApiError(1113);
      for (unsigned count = 0; count < trailing; ++count) {
        const uint8_t next = input[index++];
        if ((next & 0xc0) != 0x80) throw ApiError(1113);
        value = (value << 6) | (next & 0x3f);
      }
      if (value < minimum) throw ApiError(1113);
    } else if (encoding == "UTF-16LE") {
      if (input.size() - index < 2) throw ApiError(1113);
      value = uint8_t(input[index]) | uint32_t(uint8_t(input[index + 1])) << 8;
      index += 2;
      if (value >= 0xd800 && value <= 0xdbff) {
        if (input.size() - index < 2) throw ApiError(1113);
        const uint32_t low = uint8_t(input[index]) | uint32_t(uint8_t(input[index + 1])) << 8;
        index += 2;
        if (low < 0xdc00 || low > 0xdfff) throw ApiError(1113);
        value = 0x10000 + ((value - 0xd800) << 10) + low - 0xdc00;
      }
    } else if (encoding == "UTF-32LE") {
      if (input.size() - index < 4) throw ApiError(1113);
      std::memcpy(&value, input.data() + index, 4);
      index += 4;
    } else throw ApiError(87);
    if (value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) throw ApiError(1113);
    output.push_back(value);
  }
  return output;
}

std::string convert(const std::string &input, const char *from, const char *to,
                    bool replacement = false) {
  const std::u32string characters = decode(input, from);
  const std::string encoding(to);
  std::string output;
  for (uint32_t value : characters) {
    if (encoding == "CP1251" || encoding == "CP1252") {
      if (value < 128) { output.push_back(char(value)); continue; }
      const auto *table = encoding == "CP1251" ? kCp1251 : kCp1252;
      const auto found = std::find(table, table + 128, value);
      if (found == table + 128) {
        if (!replacement) throw ApiError(1113);
        output.push_back('?');
      } else output.push_back(char(128 + (found - table)));
    } else if (encoding == "UTF-8") {
      if (value < 0x80) output.push_back(char(value));
      else if (value < 0x800) {
        output.push_back(char(0xc0 | (value >> 6)));
        output.push_back(char(0x80 | (value & 0x3f)));
      } else if (value < 0x10000) {
        output.push_back(char(0xe0 | (value >> 12)));
        output.push_back(char(0x80 | ((value >> 6) & 0x3f)));
        output.push_back(char(0x80 | (value & 0x3f)));
      } else {
        output.push_back(char(0xf0 | (value >> 18)));
        output.push_back(char(0x80 | ((value >> 12) & 0x3f)));
        output.push_back(char(0x80 | ((value >> 6) & 0x3f)));
        output.push_back(char(0x80 | (value & 0x3f)));
      }
    } else if (encoding == "UTF-32LE") {
      const auto *bytes = reinterpret_cast<const char *>(&value);
      output.append(bytes, 4);
    } else throw ApiError(87);
  }
  return output;
}

std::u32string folded(const std::string &utf8) {
  const auto bytes = convert(utf8, "UTF-8", "UTF-32LE");
  std::u32string result;
  for (size_t index = 0; index < bytes.size(); index += 4) {
    uint32_t value;
    std::memcpy(&value, bytes.data() + index, 4);
    if ((value >= 'A' && value <= 'Z') || (value >= 0x410 && value <= 0x42f)) value += 32;
    if (value == 0x401) value = 0x451;
    if ((value >= 0xc0 && value <= 0xd6) || (value >= 0xd8 && value <= 0xde)) value += 32;
    result.push_back(value);
  }
  return result;
}

bool wildcard(const std::u32string &name, std::u32string pattern) {
  if (pattern == U"*.*") pattern = U"*";
  size_t position = 0, index = 0, star = std::u32string::npos, retry = 0;
  while (position < name.size()) {
    if (index < pattern.size() && (pattern[index] == U'?' || pattern[index] == name[position])) {
      ++index; ++position;
    } else if (index < pattern.size() && pattern[index] == U'*') {
      star = index++; retry = position;
    } else if (star != std::u32string::npos) {
      index = star + 1; position = ++retry;
    } else return false;
  }
  while (index < pattern.size() && pattern[index] == U'*') ++index;
  return index == pattern.size();
}

std::filesystem::path case_resolved(const std::filesystem::path &input) {
  std::filesystem::path result = input.root_path();
  for (const auto &component : input.relative_path()) {
    const auto exact = result / component;
    std::error_code error;
    if (std::filesystem::exists(exact, error)) { result = exact; continue; }
    bool found = false;
    const auto wanted = folded(component.string());
    std::filesystem::directory_iterator iterator(result, error), end;
    while (!error && iterator != end) {
      if (folded(iterator->path().filename().string()) == wanted) {
        result = iterator->path(); found = true; break;
      }
      iterator.increment(error);
    }
    if (!found) result = exact;
  }
  return result;
}

uint32_t attributes(const struct stat &status) {
  uint32_t value = S_ISDIR(status.st_mode) ? 0x10 : 0x80;
  if (!(status.st_mode & (S_IWUSR | S_IWGRP | S_IWOTH))) value |= 1;
  return value;
}

uint64_t filetime(time_t seconds, long nanoseconds) {
  constexpr uint64_t epoch = UINT64_C(116444736000000000);
  const int64_t offset = int64_t(seconds) * INT64_C(10000000) + nanoseconds / 100;
  return offset < 0 && uint64_t(-offset) > epoch ? 0 : epoch + offset;
}

void put32(std::array<uint8_t, 320> &data, size_t offset, uint32_t value) {
  std::memcpy(data.data() + offset, &value, 4);
}

void put64(std::array<uint8_t, 320> &data, size_t offset, uint64_t value) {
  std::memcpy(data.data() + offset, &value, 8);
}

}  // namespace

Win32Files::Win32Files(GuestMemory &memory, std::function<void(uint32_t)> callback)
    : memory_(memory), error_(std::move(callback)), current_directory_(std::filesystem::current_path()) {}

Win32Files::~Win32Files() {
  for (const auto &[handle, file] : files_) { (void)handle; ::close(file.descriptor); }
}

void Win32Files::set_executable_path(const std::string &name) {
  std::lock_guard<std::mutex> lock(mutex_);
  current_directory_ = std::filesystem::absolute(name).parent_path().lexically_normal();
}

void Win32Files::setACP(uint32_t codepage) {
  if (codepage != 1251 && codepage != 1252 && codepage != 65001) {
    throw std::runtime_error("Win32Files supports ACP 1251, 1252 and UTF-8");
  }
  std::lock_guard<std::mutex> lock(mutex_);
  codepage_ = codepage;
}

std::optional<unsigned> Win32Files::argument_count(const std::string &name) {
  static const std::map<std::string, unsigned> counts = {
      {"CreateFileA", 7}, {"CreateFileW", 7}, {"ReadFile", 5}, {"WriteFile", 5},
      {"CloseHandle", 1}, {"GetFileSize", 2}, {"SetFilePointer", 4}, {"GetFileType", 1},
      {"GetFileInformationByHandle", 2}, {"FlushFileBuffers", 1}, {"SetEndOfFile", 1},
      {"GetFileAttributesA", 1}, {"CreateDirectoryA", 2}, {"FindFirstFileA", 2},
      {"FindNextFileA", 2}, {"FindClose", 1}, {"SetCurrentDirectoryA", 1},
      {"DeleteFileA", 1}, {"RemoveDirectoryA", 1}, {"MoveFileA", 2}, {"CopyFileA", 3}};
  auto found = counts.find(name);
  return found == counts.end() ? std::nullopt : std::optional<unsigned>(found->second);
}

std::string Win32Files::string(uint32_t address, bool wide) const {
  if (!address) throw ApiError(87);
  std::string bytes;
  for (uint64_t index = 0; index < 32768; ++index) {
    const uint64_t location = uint64_t(address) + index * (wide ? 2 : 1);
    if (location > UINT32_MAX - (wide ? 1 : 0)) throw ApiError(87);
    uint16_t value = wide ? memory_.read<uint16_t>(location) : memory_.read<uint8_t>(location);
    if (!value) {
      const char *encoding = wide ? "UTF-16LE" : codepage_ == 1251 ? "CP1251" :
                             codepage_ == 1252 ? "CP1252" : "UTF-8";
      return convert(bytes, encoding, "UTF-8");
    }
    bytes.push_back(uint8_t(value));
    if (wide) bytes.push_back(uint8_t(value >> 8));
  }
  throw ApiError(206);
}

std::string Win32Files::ansi(const std::string &utf8) const {
  const char *encoding = codepage_ == 1251 ? "CP1251" : codepage_ == 1252 ? "CP1252" : "UTF-8";
  return convert(utf8, "UTF-8", encoding, true);
}

std::filesystem::path Win32Files::path(uint32_t address, bool wide) const {
  std::string value = string(address, wide);
  if (value.empty()) throw ApiError(3);
  std::replace(value.begin(), value.end(), '\\', '/');
  if (value.rfind("//?/", 0) == 0) value.erase(0, 4);
  if (value.rfind("//", 0) == 0) throw ApiError(53);
  if (value.size() >= 2 && value[1] == ':') {
    if (value[0] != 'Z' && value[0] != 'z') throw ApiError(3);
    value.erase(0, 2);
  }
  if (folded(value) == U"nul" || folded(value) == U"nul:") return "/dev/null";
  std::filesystem::path result(value);
  if (!result.is_absolute()) result = current_directory_ / result;
  return case_resolved(result.lexically_normal());
}

uint32_t Win32Files::handle() {
  if (next_handle_ == kInvalidHandle) throw ApiError(4);
  return next_handle_++;
}

void Win32Files::check_sharing(const std::filesystem::path &name, uint32_t access,
                               uint32_t sharing) const {
  struct stat target;
  if (::stat(name.c_str(), &target)) return;
  for (const auto &[handle, file] : files_) {
    (void)handle;
    struct stat existing;
    if (::fstat(file.descriptor, &existing) || target.st_dev != existing.st_dev ||
        target.st_ino != existing.st_ino) continue;
    if ((access & ~file.sharing) || (file.access & ~sharing)) throw ApiError(32);
  }
}

void Win32Files::check_delete_sharing(const std::filesystem::path &name) const {
  check_sharing(name, kDeleteAccess, kReadAccess | kWriteAccess | kDeleteAccess);
}

uint32_t Win32Files::create_file(const std::vector<uint32_t> &a, bool wide) {
  if (a[5] & 0x40000000) throw std::runtime_error("CreateFile FILE_FLAG_OVERLAPPED is unsupported");
  if (a[5] & (0x20000000 | 0x04000000 | 0x00200000)) {
    throw std::runtime_error("CreateFile direct IO, delete-on-close or reparse-point flag is unsupported");
  }
  if (a[2] & ~7u || a[4] < 1 || a[4] > 5) throw ApiError(87);
  const auto name = path(a[0], wide);
  uint32_t access = 0;
  if (a[1] & (0x80000000u | 0x10000000u | 1u)) access |= kReadAccess;
  if (a[1] & (0x40000000u | 0x10000000u | 2u | 4u)) access |= kWriteAccess;
  if (a[1] & 0x00010000u) access |= kDeleteAccess;
  check_sharing(name, access, a[2]);
  struct stat previous;
  const bool exists = ::stat(name.c_str(), &previous) == 0;
  if (exists && S_ISDIR(previous.st_mode) && !(a[5] & 0x02000000)) throw ApiError(5);
  int flags = O_CLOEXEC;
  flags |= access & kWriteAccess ? (access & kReadAccess ? O_RDWR : O_WRONLY) : O_RDONLY;
  if ((a[4] == 2 || a[4] == 5) && !(access & kWriteAccess)) throw ApiError(5);
  if (a[4] == 1) flags |= O_CREAT | O_EXCL;
  if (a[4] == 2) flags |= O_CREAT | O_TRUNC;
  if (a[4] == 4) flags |= O_CREAT;
  if (a[4] == 5) flags |= O_TRUNC;
  if (a[5] & 0x80000000u) flags |= O_SYNC;
  if ((a[1] & 4) && !(a[1] & (0x40000000u | 0x10000000u | 2u))) flags |= O_APPEND;
  int descriptor = ::open(name.c_str(), flags, a[5] & 1 ? 0444 : 0666);
  if (descriptor < 0) system_error();
  uint32_t result;
  try { result = handle(); files_.emplace(result, File{descriptor, access, a[2], name}); }
  catch (...) { ::close(descriptor); throw; }
  if (a[5] & 0x08000000) posix_fadvise(descriptor, 0, 0, POSIX_FADV_SEQUENTIAL);
  if (a[5] & 0x10000000) posix_fadvise(descriptor, 0, 0, POSIX_FADV_RANDOM);
  if (error_) error_((a[4] == 2 || a[4] == 4) && exists ? 183 : 0);
  return result;
}

void Win32Files::write_find_data(uint32_t address, const std::filesystem::path &name) const {
  struct stat status;
  if (::stat(name.c_str(), &status)) system_error();
  std::array<uint8_t, 320> result{};
  put32(result, 0, attributes(status));
  put64(result, 4, filetime(status.st_ctim.tv_sec, status.st_ctim.tv_nsec));
  put64(result, 12, filetime(status.st_atim.tv_sec, status.st_atim.tv_nsec));
  put64(result, 20, filetime(status.st_mtim.tv_sec, status.st_mtim.tv_nsec));
  put32(result, 28, uint64_t(status.st_size) >> 32);
  put32(result, 32, uint32_t(status.st_size));
  const auto filename = ansi(name.filename().string());
  if (filename.size() >= 260) throw ApiError(206);
  std::memcpy(result.data() + 44, filename.data(), filename.size());
  std::memcpy(memory_.translate(address, result.size(), GuestPermission::Write), result.data(), result.size());
}

std::optional<uint32_t> Win32Files::invoke(const std::string &name, const std::vector<uint32_t> &a) {
  auto count = argument_count(name);
  if (!count) return std::nullopt;
  if (a.size() != *count) throw std::runtime_error("Invalid argument count for " + name);
  std::lock_guard<std::mutex> lock(mutex_);
  if ((name == "ReadFile" || name == "WriteFile" || name == "GetFileType") &&
      a[0] >= 0x100 && a[0] <= 0x102) return std::nullopt;
  if (name == "CloseHandle" && files_.find(a[0]) == files_.end()) return std::nullopt;
  try { return execute(name, a); }
  catch (const ApiError &error) {
    if (error_) error_(error.code);
    if (name == "CreateFileA" || name == "CreateFileW" || name == "FindFirstFileA" ||
        name == "GetFileAttributesA" || name == "GetFileSize" || name == "SetFilePointer") {
      return kInvalidHandle;
    }
    return 0;
  } catch (const std::filesystem::filesystem_error &error) {
    if (error_) error_(windows_error(error.code().value()));
    if (name == "CreateFileA" || name == "CreateFileW" || name == "FindFirstFileA" ||
        name == "GetFileAttributesA" || name == "GetFileSize" || name == "SetFilePointer")
      return kInvalidHandle;
    return 0;
  }
}

uint32_t Win32Files::execute(const std::string &name, const std::vector<uint32_t> &a) {
  if (name == "CreateFileA" || name == "CreateFileW") return create_file(a, name == "CreateFileW");
  if (name == "FindClose") {
    if (!searches_.erase(a[0])) throw ApiError(6);
    return 1;
  }
  if (name == "FindFirstFileA") {
    const auto specification = path(a[0]);
    const auto pattern = folded(specification.filename().string());
    Search search{{}, 1};
    std::error_code error;
    std::filesystem::directory_iterator iterator(specification.parent_path(), error), end;
    if (error) throw ApiError(windows_error(error.value()));
    while (iterator != end) {
      if (wildcard(folded(iterator->path().filename().string()), pattern)) search.matches.push_back(iterator->path());
      iterator.increment(error);
      if (error) throw ApiError(windows_error(error.value()));
    }
    std::sort(search.matches.begin(), search.matches.end());
    if (search.matches.empty()) throw ApiError(2);
    write_find_data(a[1], search.matches.front());
    const uint32_t result = handle();
    searches_.emplace(result, std::move(search));
    return result;
  }
  if (name == "FindNextFileA") {
    auto found = searches_.find(a[0]);
    if (found == searches_.end()) throw ApiError(6);
    if (found->second.next == found->second.matches.size()) throw ApiError(18);
    write_find_data(a[1], found->second.matches[found->second.next]);
    ++found->second.next;
    return 1;
  }
  if (name == "GetFileAttributesA") {
    if (std::getenv("MGR_TRACE_FILES")) {
      static unsigned traced = 0;
      if (traced++ < 40) std::fprintf(stderr, "[FilePath] GetFileAttributesA input=%s\n", string(a[0]).c_str());
    }
    struct stat status;
    if (::stat(path(a[0]).c_str(), &status)) system_error();
    return attributes(status);
  }
  if (name == "CreateDirectoryA") {
    if (::mkdir(path(a[0]).c_str(), 0777)) {
      if (errno == EEXIST) throw ApiError(183);
      system_error();
    }
    return 1;
  }
  if (name == "SetCurrentDirectoryA") {
    auto directory = path(a[0]);
    struct stat status;
    if (::stat(directory.c_str(), &status)) system_error();
    if (!S_ISDIR(status.st_mode)) throw ApiError(267);
    current_directory_ = std::move(directory);
    return 1;
  }
  if (name == "DeleteFileA" || name == "RemoveDirectoryA") {
    const auto target = path(a[0]);
    check_delete_sharing(target);
    if (name == "DeleteFileA") {
      struct stat status;
      if (::stat(target.c_str(), &status)) system_error();
      if (attributes(status) & 1) throw ApiError(5);
    }
    const int result = name == "DeleteFileA" ? ::unlink(target.c_str()) : ::rmdir(target.c_str());
    if (result) system_error();
    return 1;
  }
  if (name == "MoveFileA") {
    const auto source = path(a[0]), destination = path(a[1]);
    check_delete_sharing(source);
    if (syscall(SYS_renameat2, AT_FDCWD, source.c_str(), AT_FDCWD, destination.c_str(), 1)) {
      if (errno == EEXIST) throw ApiError(183);
      system_error();
    }
    for (auto &[handle, file] : files_) { (void)handle; if (file.path == source) file.path = destination; }
    return 1;
  }
  if (name == "CopyFileA") {
    const auto source = path(a[0]), destination = path(a[1]);
    check_sharing(source, kReadAccess, 7);
    check_delete_sharing(destination);
    struct stat source_status, destination_status;
    if (::stat(source.c_str(), &source_status)) system_error();
    if (!S_ISREG(source_status.st_mode)) throw ApiError(5);
    if (!::stat(destination.c_str(), &destination_status)) {
      if (a[2]) throw ApiError(80);
      if (attributes(destination_status) & 1) throw ApiError(5);
      if (source_status.st_dev == destination_status.st_dev && source_status.st_ino == destination_status.st_ino) {
        throw ApiError(32);
      }
    }
    int input = ::open(source.c_str(), O_RDONLY | O_CLOEXEC);
    if (input < 0) system_error();
    auto temporary = (destination.parent_path() / ".mgr-copy-XXXXXX").string();
    int output = ::mkstemp(temporary.data());
    if (output < 0) { const int saved = errno; ::close(input); throw ApiError(windows_error(saved)); }
    try {
      std::array<uint8_t, 65536> buffer;
      for (;;) {
        ssize_t count = ::read(input, buffer.data(), buffer.size());
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) system_error();
        if (!count) break;
        ssize_t written = 0;
        while (written < count) {
          ssize_t chunk = ::write(output, buffer.data() + written, count - written);
          if (chunk < 0 && errno == EINTR) continue;
          if (chunk <= 0) system_error();
          written += chunk;
        }
      }
      if (::fchmod(output, source_status.st_mode & 0777)) system_error();
      if (::fsync(output)) system_error();
      if (a[2]) {
        if (::link(temporary.c_str(), destination.c_str())) system_error();
        ::unlink(temporary.c_str());
      } else if (::rename(temporary.c_str(), destination.c_str())) system_error();
    } catch (...) {
      ::close(input); ::close(output); ::unlink(temporary.c_str()); throw;
    }
    ::close(input); ::close(output);
    return 1;
  }

  if (name == "ReadFile" || name == "WriteFile") {
    if (a[4]) throw std::runtime_error(name + " OVERLAPPED IO is unsupported");
    if (!a[3]) throw ApiError(87);
    memory_.write<uint32_t>(a[3], 0);
  }
  auto found = files_.find(a[0]);
  if (found == files_.end()) throw ApiError(6);
  const int descriptor = found->second.descriptor;
  if (name == "CloseHandle") {
    files_.erase(found);
    if (::close(descriptor)) system_error();
    return 1;
  }
  if (name == "ReadFile" || name == "WriteFile") {
    const bool read = name == "ReadFile";
    if (!(found->second.access & (read ? kReadAccess : kWriteAccess))) throw ApiError(5);
    auto *buffer = memory_.translate(a[1], a[2], read ? GuestPermission::Write : GuestPermission::Read);
    ssize_t count;
    do { count = read ? ::read(descriptor, buffer, a[2]) : ::write(descriptor, buffer, a[2]); }
    while (count < 0 && errno == EINTR);
    if (count < 0) system_error();
    memory_.write<uint32_t>(a[3], uint32_t(count));
    return 1;
  }
  if (name == "GetFileSize") {
    struct stat status;
    if (::fstat(descriptor, &status)) system_error();
    if (a[1]) memory_.write<uint32_t>(a[1], uint64_t(status.st_size) >> 32);
    if (error_) error_(0);
    return uint32_t(status.st_size);
  }
  if (name == "SetFilePointer") {
    if (a[3] > 2) throw ApiError(87);
    int64_t distance = int32_t(a[1]);
    if (a[2]) {
      const uint64_t raw = (uint64_t(memory_.read<uint32_t>(a[2])) << 32) | a[1];
      std::memcpy(&distance, &raw, sizeof(distance));
    }
    const off_t result = ::lseek(descriptor, distance, a[3] == 0 ? SEEK_SET : a[3] == 1 ? SEEK_CUR : SEEK_END);
    if (result < 0) {
      if (errno == EINVAL && distance < 0) throw ApiError(131);
      system_error();
    }
    if (a[2]) memory_.write<uint32_t>(a[2], uint64_t(result) >> 32);
    if (error_) error_(0);
    return uint32_t(result);
  }
  if (name == "GetFileType") {
    struct stat status;
    if (::fstat(descriptor, &status)) system_error();
    return S_ISCHR(status.st_mode) ? 2 : S_ISFIFO(status.st_mode) || S_ISSOCK(status.st_mode) ? 3 : 1;
  }
  if (name == "FlushFileBuffers") {
    if (::fsync(descriptor)) system_error();
    return 1;
  }
  if (name == "SetEndOfFile") {
    if (!(found->second.access & kWriteAccess)) throw ApiError(5);
    off_t position = ::lseek(descriptor, 0, SEEK_CUR);
    if (position < 0 || ::ftruncate(descriptor, position)) system_error();
    return 1;
  }
  if (name == "GetFileInformationByHandle") {
    struct stat status;
    if (::fstat(descriptor, &status)) system_error();
    std::array<uint8_t, 320> data{};
    put32(data, 0, attributes(status));
    put64(data, 4, filetime(status.st_ctim.tv_sec, status.st_ctim.tv_nsec));
    put64(data, 12, filetime(status.st_atim.tv_sec, status.st_atim.tv_nsec));
    put64(data, 20, filetime(status.st_mtim.tv_sec, status.st_mtim.tv_nsec));
    put32(data, 28, uint32_t(status.st_dev));
    put32(data, 32, uint64_t(status.st_size) >> 32);
    put32(data, 36, uint32_t(status.st_size));
    put32(data, 40, uint32_t(status.st_nlink));
    put32(data, 44, uint64_t(status.st_ino) >> 32);
    put32(data, 48, uint32_t(status.st_ino));
    std::memcpy(memory_.translate(a[1], 52, GuestPermission::Write), data.data(), 52);
    return 1;
  }
  throw std::runtime_error("Unimplemented Win32Files API " + name);
}

}  // namespace mgr::arm64
