#pragma once

#include <stdint.h>

typedef uint32_t MwWord;
typedef void *MwHandle;

typedef struct {
  MwWord flags;
  MwWord debug[6];
  unsigned char floating[112];
  MwWord gs, fs, es, ds;
  MwWord edi, esi, ebx, edx, ecx, eax;
  MwWord ebp, eip, cs, eflags, esp, ss;
  unsigned char extended[512];
} MwContext;

typedef struct MwExceptionRecord {
  MwWord code;
  MwWord flags;
  struct MwExceptionRecord *record;
  void *address;
  MwWord count;
  uintptr_t information[15];
} MwExceptionRecord;

typedef struct {
  MwExceptionRecord *record;
  MwContext *context;
} MwException;

_Static_assert(__builtin_offsetof(MwContext, eip) == 184, "x86 CONTEXT layout");
_Static_assert(sizeof(void *) == 4, "This runtime requires Windows x86");

__declspec(dllimport) MwHandle __stdcall GetModuleHandleA(const char *);
__declspec(dllimport) MwHandle __stdcall GetCurrentProcess(void);
__declspec(dllimport) int __stdcall VirtualProtect(void *, MwWord, MwWord, MwWord *);
__declspec(dllimport) int __stdcall FlushInstructionCache(MwHandle, const void *, MwWord);
__declspec(dllimport) void *__stdcall AddVectoredExceptionHandler(
    MwWord, long (__stdcall *)(MwException *));
__declspec(dllimport) MwHandle __stdcall CreateFileA(
    const char *, MwWord, MwWord, void *, MwWord, MwWord, MwHandle);
__declspec(dllimport) int __stdcall WriteFile(MwHandle, const void *, MwWord, MwWord *, void *);
__declspec(dllimport) int __stdcall CloseHandle(MwHandle);
