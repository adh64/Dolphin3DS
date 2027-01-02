// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// What happens between the program that loads the .firm and the app's first instruction. Every
// step says on the screen that it has started, so the last line tells where it stopped.

#include <cstring>

#include "Clock.h"
#include "Crash.h"
#include "CrossCall.h"
#include "Files.h"
#include "Graphics.h"
#include "Input.h"
#include "Interrupts.h"
#include "Loader.h"
#include "Memory.h"
#include "Scheduler.h"
#include "Screen.h"
#include "Time.h"

#include "arm11/drivers/gx.h"

extern "C" void EnableMmu(u32 translation_table_base);

namespace Firm
{
constexpr int MAIN_THREAD_PRIORITY = 0x30;
constexpr int START_PRIORITY = 0x08;
constexpr u32 GRAPHICS_CORE = 2;
constexpr u32 INPUT_CORE = 1;

// The stack that the app starts with. libctru soon takes a larger one from the heap.
constexpr u32 FIRST_STACK_SIZE = 0x10000;
constexpr u32 FIRST_STACK_END = APP_SHARED_START;

static volatile u32 s_memory_ready;  // Written and read without caches.
static volatile u32 s_cores_ready;   // One bit each.
static volatile u32 s_go_on;
static u32 s_num_cores;

static void Done()
{
  Print(Color::GREEN, " ok\n");
}

// One line of a picture is as long on every 3DS, so the screen tells how fast the counter runs.
// The refresh rate is 268111856 / (24 * 451 * 414) Hz, so that a line takes 10824 ticks.
static void MeasureCounter()
{
  constexpr u32 TICKS_PER_LINE = 24 * 451;
  constexpr u32 LINES = 200;
  const volatile u32& line = getGxRegs()->pdc0.v_count;
  const auto wait_for = [&](u32 wanted) {
    while ((line & 0xFFF) != wanted)
    {
    }
  };
  // Start at a place that's away from where the count starts again.
  wait_for(20);
  wait_for(21);
  const u32 start = Register(MPCORE_REGISTERS + 0x724);
  wait_for(21 + LINES);
  const u32 counted = start - Register(MPCORE_REGISTERS + 0x724);
  const u32 expected = LINES * TICKS_PER_LINE / 2;
  const u32 factor = CorrectCounter(counted, expected);
  Print(Color::GRAY, " %u/%u x%u", counted, expected, factor);
}

// The rest needs threads, for what the drivers wait for.
static void FinishStart(void*)
{
  Print(Color::WHITE, "SD card...");
  if (!MountCard())
    Panic("The SD card can't be read", 0);
  Done();

  Print(Color::WHITE, "Buttons and sound...");
  const u64 end = GetTicks() + 3ull * TICKS_PER_SECOND;
  while (!IsInputReady() && GetTicks() < end)
    SleepUntil(GetTicks() + TICKS_PER_MILLISECOND);
  if (IsInputReady())
    Done();
  else
    Print(Color::RED, " no answer\n");

  Print(Color::WHITE, "Loading Dolphin...");
  const u32 entry = LoadApp();
  if (entry == 0)
    Panic("Dolphin's file is damaged", Register(APP_LINEAR_START + APP_FILE - FCRAM_START));
  Done();
  Print(Color::WHITE, "Speed of memory...");
  MeasureMemory();
  const MemorySpeed speed = GetMemorySpeed();
  Print(Color::GRAY, " %u and %u ns", speed.main / 1000, speed.extra / 1000);
  Done();
  Print(Color::WHITE, "%u MB free. Starting Dolphin...\n", GetFreeMemory() >> 20);

  const u32 stack = AllocatePhysical(FIRST_STACK_SIZE, PAGE_SIZE, true);
  Map(FIRST_STACK_END - FIRST_STACK_SIZE, stack, FIRST_STACK_SIZE,
      PERMISSION_READ | PERMISSION_WRITE);
  CallOnAllCores([](u32, u32) { CleanForCode(0, 0); }, 0, 0);
  WriteWholeFile("/3ds/Dolphin/firm.txt", GetPrinted(), std::strlen(GetPrinted()));
  CreateAppThread(entry, 0, FIRST_STACK_END, MAIN_THREAD_PRIORITY, 0);
}

// What each core does between its first instructions and its first thread.
static void JoinSystem()
{
  EnableMmu(GetTranslationTableBase());
  InitScheduler();
  InitInterrupts();
  JoinCrossCalls();
}

[[noreturn]] static void RunIdle()
{
  CheckTimeouts();
  EnableInterrupts();
  {
    // Runs the threads that are ready already.
    SchedulerLock lock;
  }
  while (true)
    WaitForInterrupt();
}

extern "C" void BootOtherCore()
{
  const u32 core = GetCore();
  // Core 0 is still setting up what keeps the caches coherent.
  while (s_memory_ready == 0)
  {
  }
  JoinSystem();
  AtomicOr(&s_cores_ready, 1u << core);
  while (s_go_on == 0)
    AnswerCrossCalls();
  if (core == GRAPHICS_CORE)
    StartGraphicsInterrupts();
  if (core == INPUT_CORE)
    StartInput();
  RunIdle();
}

extern "C" void BootCore0()
{
  InitScreen();
  Print(Color::WHITE, "Dolphin3DS bare metal\n\nMemory tables...");
  InitPageTables();
  InitSharedPages();
  Done();

  Print(Color::WHITE, "ARM9...");
  ConnectToArm9();
  Done();

  Print(Color::WHITE, "Cores...");
  s_num_cores = StartCores();
  if (s_num_cores == 0)
    Panic("This needs a New 3DS", 0);
  Print(Color::GRAY, " %u", s_num_cores);
  Done();

  // Not before the CPU has its final speed, as memory pauses for a moment when that changes.
  Print(Color::WHITE, "GPU and screens...");
  InitGpu();
  Done();

  Print(Color::WHITE, "L2 cache...");
  Print(Color::GRAY, InitL2Cache() ? "" : " off");
  Done();

  Print(Color::WHITE, "Memory...");
  InitCoherency();
  StartCounter();
  s_memory_ready = 1;
  SyncBarrier();
  JoinSystem();
  Done();

  Print(Color::WHITE, "Clock...");
  MeasureCounter();
  Done();

  Print(Color::WHITE, "All cores together...");
  const u32 wanted = (1u << s_num_cores) - 2;
  const u64 end = GetTicks() + 2ull * TICKS_PER_SECOND;
  while ((s_cores_ready & wanted) != wanted && GetTicks() < end)
    AnswerCrossCalls();
  if ((s_cores_ready & wanted) != wanted)
    Panic("A core didn't start", s_cores_ready);
  Done();
  s_go_on = 1;
  SyncBarrier();

  CreateKernelThread("start", FinishStart, nullptr, START_PRIORITY, 0);
  RunIdle();
}
}  // namespace Firm
