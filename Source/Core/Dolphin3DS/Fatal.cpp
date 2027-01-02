// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/Fatal.h"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <new>
#include <string>
#include <string_view>
#include <unistd.h>

#include <fmt/format.h>

#include "Common/CTR/CTRInclude.h"
#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"

#include "Core/HW/DVD/ReadAhead.h"

#include "Dolphin3DS/Display.h"
#include "Dolphin3DS/Messages.h"
#include "Dolphin3DS/Storage.h"
#include "Dolphin3DS/UI/Screens.h"

extern "C" {
// libctru internals used by its own __libctru_exit (libctru/source/system/ctru_exit.c).
extern void (*__system_retAddr)(void);
extern ctru_u32 __ctru_heap;
extern ctru_u32 __ctru_heap_size;
extern ctru_u32 __ctru_linear_heap;
extern ctru_u32 __ctru_linear_heap_size;
void envDestroyHandles(void);
void __sync_fini(void);
[[noreturn]] void __libctru_exit(int rc);
// HeapCTR.cpp
ctru_u32 Dolphin3DS_HeapUsedBytes(void);
ctru_u32 Dolphin3DS_HeapCommittedBytes(void);
size_t Dolphin3DS_HeapInUseBytes(void);
size_t Dolphin3DS_HeapCensus(char* out, size_t out_size, int max_entries, int max_callers);
}

namespace Dolphin3DS::Fatal
{
namespace
{
std::atomic<bool> s_clean_exit{false};
std::atomic<bool> s_in_progress{false};

// Freed when the error screen comes up, so that showing it still works when memory ran out.
void* s_emergency_reserve = nullptr;
constexpr size_t EMERGENCY_RESERVE_SIZE = 256 * 1024;

bool AlertHandler(const char* caption, const char* text, bool yes_no, Common::MsgType style)
{
  Messages::AddAlert(text);
  // Nobody can answer a question here; "yes" keeps the emulation going, as Dolphin's own
  // default handler does.
  return true;
}

[[noreturn]] void ShowPageAndExit(std::string_view text, std::string_view details)
{
  constexpr UI::Button BUTTON{110, 100, "START Exit"};
  Display::TakeOver();
  Display::SetGameIsRunning(false);
  {
    // (A game may still draw on the top screen.)
    Display::Picture picture(Display::Screen::Bottom);
    UI::DrawMessage(picture.GetCanvas(),
                    {.title = "Dolphin3DS stopped", .text = text, .details = details});
    UI::DrawButtonsBelow(picture.GetCanvas(), {&BUTTON, 1});
  }

  // Other threads may also be scanning input, so wait for START to be held, not for a press.
  while (true)
  {
    hidScanInput();
    if (hidKeysHeld() & KEY_START)
      break;
    svcSleepThread(16'000'000LL);
  }

  // Stop libctru's DSP and GSP threads first, as the normal exit path does. Left running, they can
  // wake up while the system is closing the app and fault on memory that's already gone.
  ndspExit();
  gfxExit();

  // Skip the remaining atexit handlers and C++ static destructors: Dolphin's threads may still be
  // running and using those objects.
  _exit(EXIT_FAILURE);
}

[[noreturn]] void ShowAndExit(std::string_view reason)
{
  static thread_local bool s_is_this_thread = false;
  if (s_in_progress.exchange(true))
  {
    // Either finding out the details below went wrong, too, so do without them.
    if (s_is_this_thread)
      ShowPageAndExit(reason, {});
    // Or another thread has a fatal error, too: let the first one finish.
    while (true)
      svcSleepThread(1'000'000'000LL);
  }
  s_is_this_thread = true;

  std::free(s_emergency_reserve);
  s_emergency_reserve = nullptr;

  ERROR_LOG_FMT(COMMON, "Dolphin3DS stopped: {}", reason);

  // What Dolphin has said before that comes first, as it's most likely to tell the cause.
  std::string details = Messages::GetAlerts();
  fmt::format_to(std::back_inserter(details),
                 "Memory in MB: {} for the app, {} free, heap {} of {} (mapped {}), linear {} KB "
                 "free\n",
                 osGetMemRegionSize(MEMREGION_APPLICATION) >> 20,
                 osGetMemRegionFree(MEMREGION_APPLICATION) >> 20, Dolphin3DS_HeapInUseBytes() >> 20,
                 Dolphin3DS_HeapUsedBytes() >> 20, Dolphin3DS_HeapCommittedBytes() >> 20,
                 linearSpaceFree() >> 10);

  // Who holds the memory: the full list goes to the log, the top three to the screen.
  {
    static char census[4096];
    Dolphin3DS_HeapCensus(census, sizeof(census), 40, 6);
    ERROR_LOG_FMT(COMMON,
                  "Heap census (KiB @address: return address, then code addresses found "
                  "on the stack):\n{}",
                  census);
    Dolphin3DS_HeapCensus(census, sizeof(census), 3, 2);
    details += census;
  }

  std::string text(reason);
  if (const std::string& log = File::GetUserPath(F_MAINLOG_IDX); !log.empty())
  {
    text += fmt::format("\n\nThe details are in {} on the SD card. Copy it before you start "
                        "Dolphin3DS again, as that begins a new one.",
                        Storage::GetVisiblePath(log));
  }
  ShowPageAndExit(text, details);
}

void AtExit()
{
  if (s_clean_exit.load())
    return;
  ShowAndExit("Dolphin ended the app (exit() was called), usually right after a message.");
}

void OnTerminate()
{
  // Dolphin is built without exceptions, so this is almost always a failed allocation inside the
  // C++ library (std::bad_alloc with nothing to catch it).
  ShowAndExit("std::terminate() was called. Usually it's out of memory.");
}

void OnOutOfMemory()
{
  // `new` tries again when this returns.
  if (DVD::ReadAhead::FreeMemory())
    return;
  ShowAndExit("Out of memory: a C++ allocation failed.");
}

void OnAbort(int)
{
  ShowAndExit("abort() was called.");
}
}  // namespace

void Install()
{
  s_emergency_reserve = std::malloc(EMERGENCY_RESERVE_SIZE);
  Common::RegisterMsgAlertHandler(AlertHandler);
  std::set_terminate(OnTerminate);
  std::set_new_handler(OnOutOfMemory);
  std::signal(SIGABRT, OnAbort);
  std::atexit(AtExit);
}

void MarkCleanExit()
{
  s_clean_exit = true;
}

bool InProgress()
{
  return s_in_progress.load();
}
}  // namespace Dolphin3DS::Fatal

// Replaces libctru's weak __libctru_exit (libctru/source/system/ctru_exit.c), which unmaps the heap
// and the linear heap before ending the process. Other threads keep running until
// svcExitProcess(), and any of them that woke up in between (libctru's GSP event thread at the next
// VBlank, for example) faulted on its unmapped stack. The kernel frees the process's memory
// anyway, so only unmap it when returning to a homebrew loader, where the process lives on.
extern "C" void __libctru_exit(int rc)
{
  if (__system_retAddr)
  {
    ctru_u32 tmp = 0;
    svcControlMemory(&tmp, __ctru_linear_heap, 0, __ctru_linear_heap_size, MEMOP_FREE,
                     static_cast<MemPerm>(0));
    svcControlMemory(&tmp, __ctru_heap, 0, __ctru_heap_size, MEMOP_FREE, static_cast<MemPerm>(0));
    envDestroyHandles();
    __sync_fini();
    __system_retAddr();
  }
  envDestroyHandles();
  __sync_fini();
  svcExitProcess();
  __builtin_unreachable();
}
