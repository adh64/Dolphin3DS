// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/Fatal.h"

#include <array>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <new>
#include <string>
#include <unistd.h>

#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"

#include "Dolphin3DS/BottomScreen.h"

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
PrintConsole* s_console = nullptr;
std::atomic<bool> s_clean_exit{false};
std::atomic<bool> s_in_progress{false};

// Freed when the error screen comes up, so that showing it still works when memory ran out.
void* s_emergency_reserve = nullptr;
constexpr size_t EMERGENCY_RESERVE_SIZE = 256 * 1024;

std::mutex s_alert_lock;
std::array<std::string, 3> s_recent_alerts;  // oldest first

void Print(const std::string& text)
{
  if (s_console)
    BottomScreen::Print(text);
}

bool AlertHandler(const char* caption, const char* text, bool yes_no, Common::MsgType style)
{
  {
    std::lock_guard lk(s_alert_lock);
    for (size_t i = 0; i + 1 < s_recent_alerts.size(); ++i)
      s_recent_alerts[i] = std::move(s_recent_alerts[i + 1]);
    s_recent_alerts.back() = std::string(caption) + ": " + text;
    Print("\n\x1b[33m" + s_recent_alerts.back() + "\x1b[0m\n");
  }
  // Nobody can answer a question here; "yes" keeps the emulation going, as Dolphin's own
  // default handler does.
  return true;
}

[[noreturn]] void ShowAndExit(const std::string& reason)
{
  // A second fatal error on another thread while the screen is up: let the first one finish.
  if (s_in_progress.exchange(true))
  {
    while (true)
      svcSleepThread(1'000'000'000LL);
  }

  std::free(s_emergency_reserve);
  s_emergency_reserve = nullptr;

  ERROR_LOG_FMT(COMMON, "Dolphin3DS stopped: {}", reason);

  std::string text = "\x1b[31mDolphin3DS had to stop.\x1b[0m\n\n" + reason + "\n";
  char memory[192];
  std::snprintf(memory, sizeof(memory),
                "\nMemory (MiB): app %lu, free %lu\nheap in use %lu, top %lu, mapped %lu\n"
                "linear heap free %lu KiB\n",
                static_cast<unsigned long>(osGetMemRegionSize(MEMREGION_APPLICATION) >> 20),
                static_cast<unsigned long>(osGetMemRegionFree(MEMREGION_APPLICATION) >> 20),
                static_cast<unsigned long>(Dolphin3DS_HeapInUseBytes() >> 20),
                static_cast<unsigned long>(Dolphin3DS_HeapUsedBytes() >> 20),
                static_cast<unsigned long>(Dolphin3DS_HeapCommittedBytes() >> 20),
                static_cast<unsigned long>(linearSpaceFree() >> 10));
  text += memory;

  // Who holds the memory: the full list goes to the log, the top three to the screen.
  {
    static char census[4096];
    Dolphin3DS_HeapCensus(census, sizeof(census), 40, 6);
    ERROR_LOG_FMT(COMMON,
                  "Heap census (KiB @address: return address, then code addresses found "
                  "on the stack):\n{}",
                  census);
    Dolphin3DS_HeapCensus(census, sizeof(census), 3, 2);
    text += std::string("\n") + census;
  }
  {
    std::lock_guard lk(s_alert_lock);
    bool any = false;
    for (const std::string& alert : s_recent_alerts)
    {
      if (alert.empty())
        continue;
      if (!any)
        text += "\nLast messages:\n";
      any = true;
      text += "\x1b[33m" + alert + "\x1b[0m\n";
    }
  }
  const std::string& log = File::GetUserPath(F_MAINLOG_IDX);
  if (!log.empty())
    text += "\nDetails: " + log.substr(log.find(':') + 1) + "\n";
  text += "\nPress START to exit.\n";
  BottomScreen::ShowFinalScreen(text);

  // Other threads may also be scanning input, so wait for START to be held, not for a press.
  while (true)
  {
    hidScanInput();
    if (hidKeysHeld() & KEY_START)
      break;
    gfxFlushBuffers();
    gfxSwapBuffers();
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

void AtExit()
{
  if (s_clean_exit.load())
    return;
  ShowAndExit("Dolphin ended the app (exit() was called),\nusually right after the message "
              "below.");
}

void OnTerminate()
{
  // Dolphin is built without exceptions, so this is almost always a failed allocation inside the
  // C++ library (std::bad_alloc with nothing to catch it).
  ShowAndExit("std::terminate() was called: usually\nout of memory.");
}

void OnOutOfMemory()
{
  ShowAndExit("Out of memory: a C++ allocation\nfailed.");
}

void OnAbort(int)
{
  ShowAndExit("abort() was called.");
}
}  // namespace

void Install(PrintConsole* bottom_console)
{
  s_console = bottom_console;
  BottomScreen::Initialize(bottom_console);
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
