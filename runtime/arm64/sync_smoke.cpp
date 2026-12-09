#include "win32_sync.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <thread>

using mgr::arm64::GuestMemory;
using mgr::arm64::GuestPermission;
using mgr::arm64::Win32Sync;

namespace {
constexpr uint32_t kTimeout = 258;
constexpr uint32_t kFailed = 0xffffffff;
constexpr uint32_t kInfinite = 0xffffffff;

void require(bool value, const char *message) {
  if (!value) throw std::runtime_error(message);
}

uint32_t call(Win32Sync &sync, const char *name, std::vector<uint32_t> args) {
  const auto result = sync.invoke(name, args);
  require(result.has_value(), "Synchronization API unexpectedly delegated");
  return *result;
}

uint32_t event(Win32Sync &sync, bool manual, bool signaled = false) {
  const auto handle = call(sync, "CreateEventA", {0, manual, signaled, 0});
  require(handle != 0, "Event creation failed");
  return handle;
}

void check_events(Win32Sync &sync) {
  const uint32_t automatic = event(sync, false);
  require(call(sync, "WaitForSingleObject", {automatic, 0}) == kTimeout, "Unsignaled event wait");
  call(sync, "SetEvent", {automatic});
  call(sync, "SetEvent", {automatic});
  require(call(sync, "WaitForSingleObject", {automatic, 0}) == 0, "Auto event consumption");
  require(call(sync, "WaitForSingleObject", {automatic, 0}) == kTimeout, "Repeated SetEvent queued extra signals");

  std::atomic<unsigned> started{0}, awakened{0};
  const auto wait_automatic = [&] {
    ++started;
    if (call(sync, "WaitForSingleObject", {automatic, 300}) == 0) ++awakened;
  };
  std::thread first(wait_automatic), second(wait_automatic);
  while (started.load() != 2) std::this_thread::yield();
  call(sync, "SetEvent", {automatic});
  first.join();
  second.join();
  require(awakened == 1, "Auto event must wake exactly one waiting host thread");

  const uint32_t manual = event(sync, true);
  started = 0;
  awakened = 0;
  const auto wait_manual = [&] {
    ++started;
    if (call(sync, "WaitForSingleObject", {manual, 1500}) == 0) ++awakened;
  };
  std::thread third(wait_manual), fourth(wait_manual);
  while (started.load() != 2) std::this_thread::yield();
  call(sync, "SetEvent", {manual});
  third.join();
  fourth.join();
  require(awakened == 2, "Manual event must broadcast to waiting host threads");
  require(call(sync, "WaitForSingleObject", {manual, 0}) == 0, "Manual event lost its signal");
  call(sync, "ResetEvent", {manual});
  require(call(sync, "WaitForSingleObject", {manual, 0}) == kTimeout, "ResetEvent failed");
  std::thread setter([&] { call(sync, "SetEvent", {manual}); });
  require(call(sync, "WaitForSingleObject", {manual, kInfinite}) == 0, "Infinite event wait");
  setter.join();
  call(sync, "CloseHandle", {automatic});
  call(sync, "CloseHandle", {manual});
}

void check_semaphores(Win32Sync &sync, GuestMemory &memory, std::atomic<uint32_t> &error) {
  const uint32_t semaphore = call(sync, "CreateSemaphoreA", {0, 2, 3, 0});
  require(semaphore != 0, "Semaphore creation failed");
  require(call(sync, "WaitForSingleObject", {semaphore, 0}) == 0, "Initial semaphore count");
  require(call(sync, "ReleaseSemaphore", {semaphore, 2, 0x10000}) == 1, "Semaphore release");
  require(memory.read<uint32_t>(0x10000) == 1, "ReleaseSemaphore previous count");
  require(call(sync, "ReleaseSemaphore", {semaphore, 1, 0}) == 0 && error == 298,
            "Semaphore maximum count enforcement");
  for (unsigned i = 0; i < 3; ++i) {
    require(call(sync, "WaitForSingleObject", {semaphore, 0}) == 0, "Semaphore signal count changed");
  }
  require(call(sync, "WaitForSingleObject", {semaphore, 0}) == kTimeout, "Semaphore overconsumed");
  require(call(sync, "ReleaseSemaphore", {semaphore, 0, 0}) == 0 && error == 87,
            "Zero semaphore release count");
  require(call(sync, "ReleaseSemaphore", {semaphore, 1, 0xfffffffc}) == 0 && error == 998,
            "Invalid previous-count pointer");
  require(call(sync, "WaitForSingleObject", {semaphore, 0}) == kTimeout,
            "Failed semaphore release changed state");
  std::thread releaser([&] { call(sync, "ReleaseSemaphore", {semaphore, 1, 0}); });
  require(call(sync, "WaitForSingleObject", {semaphore, kInfinite}) == 0, "Infinite semaphore wait");
  releaser.join();
  require(call(sync, "CreateSemaphoreA", {0, 0xffffffff, 3, 0}) == 0 && error == 87,
            "Negative initial semaphore count");
  require(call(sync, "CreateSemaphoreA", {0, 0, 0xffffffff, 0}) == 0 && error == 87,
            "Negative maximum semaphore count");
  call(sync, "CloseHandle", {semaphore});
}

void check_multiple_waits(Win32Sync &sync, GuestMemory &memory, std::atomic<uint32_t> &error) {
  const uint32_t automatic = event(sync, false, true);
  const uint32_t semaphore = call(sync, "CreateSemaphoreA", {0, 0, 2, 0});
  memory.write<uint32_t>(0x18000, automatic);
  memory.write<uint32_t>(0x18004, semaphore);
  require(call(sync, "WaitForMultipleObjectsEx", {2, 0x18000, 1, 0, 0}) == kTimeout,
            "Wait-all accepted a partially signaled set");
  require(call(sync, "WaitForSingleObject", {automatic, 0}) == 0,
            "Failed wait-all consumed a signaled auto event");
  call(sync, "ReleaseSemaphore", {semaphore, 1, 0});
  require(call(sync, "WaitForMultipleObjectsEx", {2, 0x18000, 0, 0, 0}) == 1,
            "Wait-any returned the wrong array index");
  std::thread notifier([&] {
    call(sync, "SetEvent", {automatic});
    call(sync, "ReleaseSemaphore", {semaphore, 1, 0});
  });
  require(call(sync, "WaitForMultipleObjectsEx", {2, 0x18000, 1, 1500, 0}) == 0,
            "Atomic wait-all failed with host-thread signaling");
  notifier.join();
  require(call(sync, "WaitForSingleObject", {automatic, 0}) == kTimeout &&
              call(sync, "WaitForSingleObject", {semaphore, 0}) == kTimeout,
            "Wait-all did not consume each signal exactly once");
  memory.write<uint32_t>(0x18004, automatic);
  require(call(sync, "WaitForMultipleObjectsEx", {2, 0x18000, 0, 0, 0}) == kFailed && error == 87,
            "Duplicate wait handles accepted");
  require(call(sync, "WaitForMultipleObjectsEx", {0, 0x18000, 0, 0, 0}) == kFailed && error == 87,
            "Empty multiple wait accepted");
  bool rejected = false;
  try {
    call(sync, "WaitForMultipleObjectsEx", {2, 0x18000, 0, 0, 1});
  } catch (const std::runtime_error &) {
    rejected = true;
  }
  require(rejected, "Alertable waits must report missing guest APC delivery");
  memory.write<uint32_t>(0x18004, 0xc0000000);
  call(sync, "SetEvent", {automatic});
  require(!sync.invoke("WaitForMultipleObjectsEx", {2, 0x18000, 0, 0, 0}),
            "Mixed foreign wait handles were not delegated");
  require(call(sync, "WaitForSingleObject", {automatic, 0}) == 0,
            "Delegated wait consumed a synchronization signal");
  call(sync, "CloseHandle", {automatic});
  call(sync, "CloseHandle", {semaphore});
}

void check_names(Win32Sync &sync, GuestMemory &memory, std::atomic<uint32_t> &error) {
  const auto bytes = [&](uint32_t address, const char *text) {
    std::memcpy(memory.translate(address, std::strlen(text) + 1, GuestPermission::Write),
                  text, std::strlen(text) + 1);
  };
  const auto wide = [&](uint32_t address, const char16_t *text) {
    size_t length = 0;
    while (text[length]) ++length;
    std::memcpy(memory.translate(address, (length + 1) * 2, GuestPermission::Write), text, (length + 1) * 2);
  };
  bytes(0x11000, "\xf1\xee\xe1\xfb\xf2\xe8\xe5");
  wide(0x12000, u"событие");
  bytes(0x13000, u8"событие");
  sync.setACP(1251);
  const uint32_t first = call(sync, "CreateEventA", {0, 0, 1, 0x11000});
  require(first && error == 0, "New named event creation");
  const uint32_t second = call(sync, "CreateEventW", {0, 1, 0, 0x12000});
  require(second && first != second && error == 183, "CP1251 and UTF16 names refer to different objects");
  require(call(sync, "WaitForSingleObject", {first, 0}) == 0 &&
              call(sync, "WaitForSingleObject", {second, 0}) == kTimeout,
            "Existing event creation changed initial/manual-reset state");
  require(call(sync, "CreateSemaphoreA", {0, 1, 3, 0x11000}) == 0 && error == 6,
            "Named event/semaphore type collision");
  sync.setACP(65001);
  const uint32_t third = call(sync, "CreateEventA", {0, 0, 0, 0x13000});
  require(third && error == 183, "UTF8 and UTF16 names refer to different objects");
  for (uint32_t handle : {first, second, third}) call(sync, "CloseHandle", {handle});
  const uint32_t recreated = call(sync, "CreateEventW", {0, 1, 1, 0x12000});
  require(recreated && error == 0, "Closed named event remained in the namespace");
  call(sync, "CloseHandle", {recreated});
  require(call(sync, "WaitForSingleObject", {recreated, 0}) == kFailed && error == 6,
            "Closed synchronization handle accepted");

  bytes(0x11000, "budget \x80");
  wide(0x12000, u"budget €");
  sync.setACP(1252);
  const uint32_t euro = call(sync, "CreateEventA", {0, 1, 0, 0x11000});
  const uint32_t euro_wide = call(sync, "CreateEventW", {0, 1, 0, 0x12000});
  require(euro && euro_wide && error == 183, "CP1252 euro name mismatch");
  call(sync, "CloseHandle", {euro});
  call(sync, "CloseHandle", {euro_wide});

  bytes(0x11000, u8"worker 😀");
  wide(0x12000, u"worker 😀");
  sync.setACP(65001);
  const uint32_t emoji = call(sync, "CreateEventA", {0, 1, 0, 0x11000});
  const uint32_t emoji_wide = call(sync, "CreateEventW", {0, 1, 0, 0x12000});
  require(emoji && emoji_wide && error == 183, "Supplementary Unicode name mismatch");
  call(sync, "CloseHandle", {emoji});
  call(sync, "CloseHandle", {emoji_wide});
  bytes(0x11000, "\xc0\xaf");
  require(call(sync, "CreateEventA", {0, 1, 0, 0x11000}) == 0 && error == 1113,
            "Malformed UTF8 name accepted");
  memory.write<uint16_t>(0x12000, 0xd800);
  memory.write<uint16_t>(0x12002, 0);
  require(call(sync, "CreateEventW", {0, 1, 0, 0x12000}) == 0 && error == 1113,
            "Malformed UTF16 name accepted");

  bytes(0x11000, u8"семафор");
  wide(0x12000, u"семафор");
  const uint32_t semaphore = call(sync, "CreateSemaphoreA", {0, 2, 3, 0x11000});
  const uint32_t semaphore_alias = call(sync, "CreateSemaphoreW", {0, 0, 0, 0x12000});
  require(semaphore && semaphore_alias && error == 183,
            "Named semaphore reuse or ignored existing-object count parameters");
  require(call(sync, "WaitForSingleObject", {semaphore, 0}) == 0 &&
              call(sync, "WaitForSingleObject", {semaphore_alias, 0}) == 0 &&
              call(sync, "WaitForSingleObject", {semaphore, 0}) == kTimeout,
            "Named semaphore handles do not share their signal count");
  call(sync, "CloseHandle", {semaphore});
  call(sync, "CloseHandle", {semaphore_alias});
}

}  // namespace

int main() {
  try {
    GuestMemory memory;
    memory.map_zeroed(0x10000, 0x10000, GuestPermission::Read | GuestPermission::Write);
    std::atomic<uint32_t> error{0};
    Win32Sync sync(memory, [&](uint32_t value) { error = value; });
    check_events(sync);
    check_semaphores(sync, memory, error);
    check_multiple_waits(sync, memory, error);
    check_names(sync, memory, error);
    require(!sync.invoke("CloseHandle", {0xe0000001}) &&
                !sync.invoke("WaitForSingleObject", {0xc0000001, 0}),
              "Foreign file/thread handles were not delegated");
    std::puts("Win32 sync passed host-thread events, semaphores, atomic waits, timeouts, handles and CP1251/CP1252/UTF8/UTF16 names");
  } catch (const std::exception &error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
  }
}
