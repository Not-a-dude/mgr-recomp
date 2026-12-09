// Route execution between the original image and complete x86 text mirrors.
#include "middleware_windows.h"
#include "middleware_pages.h"

enum { kReadOnly = 2, kReadWrite = 4, kExecuteRead = 0x20, kPageSize = 4096 };

static unsigned char *image;
static unsigned char *mirrors[4];
static volatile MwWord transitions[4];
static volatile MwWord seen_pages[MW_PAGE_COUNT];
static MwHandle log_file;
static MwWord registered;

static const char *module_names[] = {"game", "havok", "cri", "wwise"};

static void append_text(char **cursor, const char *value) {
  while (*value) *(*cursor)++ = *value++;
}

static void append_hex(char **cursor, uintptr_t value) {
  static const char digits[] = "0123456789abcdef";
  for (int shift = 28; shift >= 0; shift -= 4) {
    *(*cursor)++ = digits[(value >> shift) & 15];
  }
}

static void write_event(const char *event, MwWord owner, uintptr_t original,
                        uintptr_t relocated) {
  if (!log_file || log_file == (MwHandle)-1) return;
  char line[128];
  char *cursor = line;
  append_text(&cursor, event);
  *cursor++ = '\t';
  append_text(&cursor, module_names[owner]);
  *cursor++ = '\t';
  append_hex(&cursor, original);
  *cursor++ = '\t';
  append_hex(&cursor, relocated);
  *cursor++ = '\n';
  MwWord written;
  WriteFile(log_file, line, cursor - line, &written, 0);
}

static long __stdcall redirect(MwException *exception) {
  if (exception->record->code != 0xc0000005u || exception->record->count < 2 ||
      exception->record->information[0] != 8) {
    write_event("exception", 0, exception->record->code, exception->context->eip);
    if (exception->record->code == 0xc0000005u && exception->record->count >= 2) {
      write_event("fault", 0, exception->record->information[0],
                  exception->record->information[1]);
    }
    return 0;
  }

  uintptr_t pc = exception->context->eip;
  uintptr_t original = pc;
  MwWord source = 0;
  uintptr_t start = (uintptr_t)image + MW_TEXT_RVA;
  if (pc < start || pc - start >= MW_TEXT_SIZE) {
    for (source = 1; source <= 3; ++source) {
      start = (uintptr_t)mirrors[source];
      if (start && pc >= start && pc - start < MW_TEXT_SIZE) break;
    }
    if (source == 4) {
      write_event("unmapped-execute", 0, pc, exception->record->information[1]);
      return 0;
    }
    original = (uintptr_t)image + MW_TEXT_RVA + pc - start;
  }

  MwWord offset = original - ((uintptr_t)image + MW_TEXT_RVA);
  MwWord page = offset / kPageSize;
  MwWord owner = mw_page_owner[page];
  if (owner && !mirrors[owner]) return 0;
  uintptr_t destination = owner ? (uintptr_t)mirrors[owner] + offset : original;
  if (destination == pc) {
    write_event("unrouted-execute", source, pc, exception->record->information[1]);
    return 0;
  }
  exception->context->eip = destination;
  __sync_fetch_and_add(&transitions[owner], 1);
  if (owner && !__sync_lock_test_and_set(&seen_pages[page], 1)) {
    write_event("execute", owner, original, destination);
  }
  return -1;
}

static MwWord read32(const unsigned char *data) {
  MwWord value;
  __builtin_memcpy(&value, data, sizeof(value));
  return value;
}

static void copy_relocated_operands(unsigned char *code) {
  // The OS has already applied the main PE's relocations. Use its canonical
  // values so globals, TLS, imports and original function pointers stay shared.
  for (MwWord i = 0; i < MW_RELOCATION_COUNT; ++i) {
    MwWord offset = mw_text_relocations[i];
    MwWord value = read32(image + MW_TEXT_RVA + offset);
    __builtin_memcpy(code + offset, &value, sizeof(value));
  }
}

static MwWord owner_of(uintptr_t address) {
  uintptr_t start = (uintptr_t)image + MW_TEXT_RVA;
  return address >= start && address - start < MW_TEXT_SIZE
             ? mw_page_owner[(address - start) / kPageSize] : 0;
}

static uintptr_t relocated_address(uintptr_t address) {
  MwWord owner = owner_of(address);
  return owner ? (uintptr_t)mirrors[owner] + address - (uintptr_t)image - MW_TEXT_RVA
               : address;
}

static int bind_pointers(void) {
  for (MwWord index = 0; index < MW_POINTER_RELOCATION_COUNT;) {
    MwWord rva = mw_pointer_relocations[index];
    MwWord page = rva & ~(kPageSize - 1);
    MwWord old;
    if (!VirtualProtect(image + page, kPageSize, kReadWrite, &old)) return 0;
    while (index < MW_POINTER_RELOCATION_COUNT &&
           (mw_pointer_relocations[index] & ~(kPageSize - 1)) == page) {
      unsigned char *place = image + mw_pointer_relocations[index++];
      MwWord value = relocated_address(read32(place));
      __builtin_memcpy(place, &value, sizeof(value));
    }
    MwWord ignored;
    if (!VirtualProtect(image + page, kPageSize, old, &ignored)) return 0;
  }
  return 1;
}

static int finish_bindings(void) {
  MwWord old;
  if (!VirtualProtect(image + MW_TEXT_RVA, MW_TEXT_SIZE, 0x40, &old)) return 0;
  if (!bind_pointers()) return 0;
  for (MwWord owner = 1; owner <= 3; ++owner) {
    if (!VirtualProtect(mirrors[owner], MW_TEXT_SIZE, kReadWrite, &old)) return 0;
    copy_relocated_operands(mirrors[owner]);
  }
  for (MwWord index = 0; index < MW_DIRECT_CALL_COUNT; ++index) {
    const struct MwCall *call = &mw_direct_calls[index];
    uintptr_t original = (uintptr_t)image + call->source;
    unsigned char *instruction = (unsigned char *)relocated_address(original);
    uintptr_t target = relocated_address((uintptr_t)image + call->target);
    MwWord displacement = target - (uintptr_t)(instruction + 5);
    __builtin_memcpy(instruction + 1, &displacement, sizeof(displacement));
  }
  if (!VirtualProtect(image + MW_TEXT_RVA, MW_TEXT_SIZE, kExecuteRead, &old)) return 0;
  for (MwWord owner = 1; owner <= 3; ++owner) {
    unsigned char *code = mirrors[owner];
    if (!VirtualProtect(code, MW_TEXT_SIZE, kReadOnly, &old)) return 0;
    for (MwWord page = 0; page < MW_PAGE_COUNT;) {
      if (mw_page_owner[page] != owner) {
        ++page;
        continue;
      }
      MwWord end = page + 1;
      while (end < MW_PAGE_COUNT && mw_page_owner[end] == owner) ++end;
      MwWord offset = page * kPageSize;
      MwWord bytes = (end - page) * kPageSize;
      if (!VirtualProtect(code + offset, bytes, kExecuteRead, &old) ||
          !VirtualProtect(image + MW_TEXT_RVA + offset, bytes, kReadOnly, &old)) return 0;
      page = end;
    }
    if (!FlushInstructionCache(GetCurrentProcess(), code, MW_TEXT_SIZE)) return 0;
  }
  if (!FlushInstructionCache(GetCurrentProcess(), image + MW_TEXT_RVA, MW_TEXT_SIZE)) return 0;
  write_event("bindings", 0, MW_POINTER_RELOCATION_COUNT, MW_DIRECT_CALL_COUNT);
  return 1;
}

int __cdecl mw_register(MwWord owner, unsigned char *code,
                                             MwWord size) {
  if (!image || owner < 1 || owner > 3 || mirrors[owner] || size != MW_TEXT_SIZE) return 0;
  MwWord previous;
  if (!VirtualProtect(code, MW_TEXT_SIZE, kReadWrite, &previous)) return 0;
  copy_relocated_operands(code);
  if (!VirtualProtect(code, MW_TEXT_SIZE, kReadOnly, &previous)) return 0;
  mirrors[owner] = code;
  write_event("register", owner, (uintptr_t)image + MW_TEXT_RVA, (uintptr_t)code);
  return ++registered != 3 || finish_bindings();
}

MwWord __cdecl mw_transition_count(MwWord owner) {
  return owner <= 3 ? transitions[owner] : 0;
}

int __stdcall DllMain(void *module, MwWord reason, void *reserved) {
  (void)module;
  (void)reserved;
  if (reason == 1) {
    image = GetModuleHandleA(0);
    log_file = CreateFileA("middleware-runtime.log", 0x40000000, 3, 0, 2, 0x80, 0);
    return image && AddVectoredExceptionHandler(1, redirect) != 0;
  }
  if (reason == 0 && log_file && log_file != (MwHandle)-1) {
    for (MwWord owner = 0; owner <= 3; ++owner) {
      write_event("transitions", owner, transitions[owner], 0);
    }
    CloseHandle(log_file);
  }
  return 1;
}
