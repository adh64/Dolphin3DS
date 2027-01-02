// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Crash.h"

#include "CrossCall.h"
#include "Files.h"
#include "Graphics.h"
#include "Layout.h"
#include "Memory.h"
#include "Scheduler.h"
#include "Screen.h"
#include "Time.h"

#include "arm11/drivers/hid.h"
#include "arm11/drivers/mcu.h"

extern "C" {
void GetAppStackAndLink(u32 out[2]);
void SetAppStackAndLink(const u32 in[2]);
u32 ReadFpuException(u32 out[3]);
}

namespace Firm
{
constexpr u32 MODE_MASK = 0x1F;
constexpr u32 SYSTEM_MODE = 0x1F;
constexpr u32 THUMB = 0x20;

// The numbers in Vectors.s, and the one for the FPU.
enum FaultType : u32
{
  PREFETCH_ABORT = 0,
  DATA_ABORT = 1,
  UNDEFINED_INSTRUCTION = 2,
  FPU_EXCEPTION = 3,
};

// Offsets in the thread local storage, where an app's thread leaves what should handle its faults.
constexpr u32 TLS_HANDLER = 0x40;
constexpr u32 TLS_HANDLER_STACK = 0x44;
constexpr u32 TLS_HANDLER_DATA = 0x48;

// libctru's ERRF_ExceptionData.
struct ExceptionData
{
  u32 type;
  u32 status;
  u32 address;
  u32 fpexc;
  u32 fpinst;
  u32 fpinst2;
  u32 registers[13];
  u32 stack_pointer;
  u32 link;
  u32 pc;
  u32 cpsr;
};
static_assert(sizeof(ExceptionData) == 92);

static volatile u32 s_crashed;

bool HasCrashed()
{
  return s_crashed != 0;
}

void Restart()
{
  CleanAllCaches();
  MCU_sysReboot();
  while (true)
    WaitForInterrupt();
}

void PowerOff()
{
  CleanAllCaches();
  MCU_sysPowerOff();
  while (true)
    WaitForInterrupt();
}

// Doesn't need any thread or interrupt.
[[noreturn]] static void WaitForStart()
{
  Print(Color::WHITE, "\nPlease take a photo of this.\nSTART restarts the 3DS.\n");
  while ((REG_HID_PAD & KEY_START) != 0)
    AnswerCrossCalls();
  while ((REG_HID_PAD & KEY_START) == 0)
    AnswerCrossCalls();
  MCU_sysReboot();
  while (true)
  {
  }
}

void Panic(const char* what, u32 value)
{
  DisableInterrupts();
  // Only the first one counts.
  if (AtomicExchange(&s_crashed, 1) == 0)
  {
    InitScreen();
    Print(Color::RED, "The system stopped (core %u)\n", GetCore());
    Print(Color::WHITE, "%s\n%x, called from %x\n", what, value,
          reinterpret_cast<u32>(__builtin_return_address(0)));
    WaitForStart();
  }
  while (true)
    AnswerCrossCalls();
}

static bool IsReadable(u32 address)
{
  return (address & 3) == 0 && address < APP_LINEAR_END && GetPhysicalAddress(address) != 0;
}

void StopApp(const char* what, const Frame* frame, u32 link, u32 stack, u32 address, u32 status)
{
  if (AtomicExchange(&s_crashed, 1) != 0)
    SleepUntil(FOREVER - 1);

  static char s_text[0x800];
  u32 length = 0;
  const auto add = [&]<typename... Args>(const char* format, Args... arguments) {
    length += Format(s_text + length, sizeof(s_text) - length, format, arguments...);
  };
  add("%s\n", what);
  add("core %u, thread %u\n", GetCore(), GetCurrentThread()->id);
  add("pc  %x  lr  %x  sp  %x\n", frame->pc, link, stack);
  add("far %x  fsr %x  psr %x\n", address, status, frame->cpsr);
  for (u32 i = 0; i < 13; i += 3)
  {
    add("r%u  %x ", i, frame->r[i]);
    if (i + 1 < 13)
      add(" %x  %x", frame->r[i + 1], frame->r[i + 2]);
    add("\n");
  }
  // Return addresses into the app's code say how it got there.
  add("calls:");
  for (u32 i = 0, found = 0; i < 0x400 && found < 15 && IsReadable(stack + i * 4); ++i)
  {
    const u32 value = Register(stack + i * 4);
    if (value >= APP_START && value < APP_HEAP_START &&
        (GetPermissions(value) & PERMISSION_EXECUTE) != 0)
    {
      add(found++ % 5 == 0 ? "\n%x" : " %x", value);
    }
  }
  add("\n");

  InitScreen();
  Print(Color::RED, "Dolphin stopped\n");
  for (const char* character = s_text; *character != '\0'; ++character)
    Print(Color::WHITE, "%c", *character);
  const bool written = WriteWholeFile("/3ds/Dolphin/crash.txt", s_text, length);
  Print(Color::GRAY, "%s\n", written ? "Also in 3ds/Dolphin/crash.txt" : "(Not on the SD card)");
  CloseAllFiles();
  DisableInterrupts();
  WaitForStart();
}

static volatile u32 s_time_of_hang;  // In seconds since the start.

static u32 GetSeconds()
{
  return static_cast<u32>(GetTicks() / TICKS_PER_SECOND);
}

void SetTimeOfHang(u32 seconds)
{
  s_time_of_hang = seconds != 0 ? GetSeconds() + seconds : 0;
}

// For each thread: its core, what it does (Ready, Running, Waiting), its priority, where it is, and
// the newest return addresses on its stack.
static void ReportHang()
{
  static char s_text[0x1800];
  u32 length = 0;
  const auto add = [&]<typename... Args>(const char* format, Args... arguments) {
    length += Format(s_text + length, sizeof(s_text) - length, format, arguments...);
  };
  u32 graphics[NUM_GRAPHICS_STATES];
  GetGraphicsState(graphics);
  add("Dolphin hangs\nscreens and GPU:");
  for (const u32 value : graphics)
    add(" %x", value);
  add("\n");
  for (u32 i = 0; i < MAX_THREADS; ++i)
  {
    const Thread& thread = GetThread(i);
    if (thread.state == ThreadState::Unused || thread.state == ThreadState::Ended || thread.name)
      continue;
    const char* const state = thread.state == ThreadState::Ready   ? "r" :
                              thread.state == ThreadState::Running ? "R" :
                                                                     "W";
    // All ways into the kernel begin with the program counter.
    const u32 pc = Register(reinterpret_cast<u32>(thread.kernel_stack) + KERNEL_STACK_SIZE - 8);
    add("%u %s %x %x", thread.core, state, thread.priority, pc);
    u32 found = 0;
    const auto add_if_code = [&](u32 value) {
      if (value >= APP_START && value < APP_HEAP_START &&
          (GetPermissions(value) & PERMISSION_EXECUTE) != 0)
      {
        add(" %x", value);
        ++found;
      }
    };
    add_if_code(thread.context.user_registers[1]);
    const u32 stack = thread.context.user_registers[0];
    for (u32 k = 0; k < 0x200 && found < 8 && IsReadable(stack + k * 4); ++k)
      add_if_code(Register(stack + k * 4));
    add("\n");
  }

  InitScreen();
  // The first ones of each line.
  constexpr u32 MAX_COLUMNS = 49;
  u32 column = 0;
  for (const char* character = s_text; *character != '\0'; ++character)
  {
    column = *character == '\n' ? 0 : column + 1;
    if (column <= MAX_COLUMNS)
      Print(Color::WHITE, "%c", *character);
  }
  const bool written = WriteWholeFile("/3ds/Dolphin/crash.txt", s_text, length);
  Print(Color::GRAY, "%s\n", written ? "Also in 3ds/Dolphin/crash.txt" : "(Not on the SD card)");
  CloseAllFiles();
  DisableInterrupts();
  WaitForStart();
}

static void Watch(void*)
{
  while (true)
  {
    SleepUntil(GetTicks() + TICKS_PER_SECOND);
    const u32 time = s_time_of_hang;
    if (time != 0 && GetSeconds() >= time && AtomicExchange(&s_crashed, 1) == 0)
      ReportHang();
  }
}

void StartWatching(u32 core)
{
  constexpr int WATCH_PRIORITY = 0x08;
  CreateKernelThread("watch", Watch, nullptr, WATCH_PRIORITY, core);
}

static const char* GetName(u32 type)
{
  switch (type)
  {
  case PREFETCH_ABORT:
    return "Code that isn't there";
  case DATA_ABORT:
    return "Memory that isn't there";
  case UNDEFINED_INSTRUCTION:
    return "Unknown instruction";
  case FPU_EXCEPTION:
    return "FPU exception";
  default:
    return "Jump to 0";
  }
}

extern "C" void HandleFault(u32 type, Frame* frame, u32 kernel_link)
{
  u32 status = 0;
  u32 address = frame->pc;
  if (type == DATA_ABORT)
  {
    __asm__ volatile("mrc p15, 0, %0, c5, c0, 0" : "=r"(status));
    __asm__ volatile("mrc p15, 0, %0, c6, c0, 0" : "=r"(address));
  }
  else if (type == PREFETCH_ABORT)
  {
    __asm__ volatile("mrc p15, 0, %0, c5, c0, 1" : "=r"(status));
  }

  if ((frame->cpsr & MODE_MASK) != SYSTEM_MODE)
  {
    DisableInterrupts();
    if (AtomicExchange(&s_crashed, 1) == 0)
    {
      InitScreen();
      Print(Color::RED, "The system stopped (core %u)\n", GetCore());
      Print(Color::WHITE, "%s\npc %x  lr %x\nfar %x  fsr %x\npsr %x\n", GetName(type), frame->pc,
            kernel_link, address, status, frame->cpsr);
      for (u32 i = 0; i < 13; ++i)
        Print(Color::GRAY, "%x%c", frame->r[i], i % 4 == 3 ? '\n' : ' ');
      WaitForStart();
    }
    while (true)
      AnswerCrossCalls();
  }
  EnableInterrupts();

  u32 fpu[3] = {};
  if (type == UNDEFINED_INSTRUCTION && (ReadFpuException(fpu) & 1u << 31) != 0)
    type = FPU_EXCEPTION;
  u32 stack_and_link[2];
  GetAppStackAndLink(stack_and_link);

  const u32 tls = GetCurrentThread()->context.tls;
  const u32 handler = Register(tls + TLS_HANDLER);
  if (handler == 0)
  {
    StopApp(GetName(type), frame, stack_and_link[1], stack_and_link[0], address, status);
  }

  // The app handles this one itself. The data goes onto the handler's stack, unless it wants
  // something else: a value of 1 stands for the stack that it used.
  u32 stack = Register(tls + TLS_HANDLER_STACK);
  if (stack == 1)
    stack = stack_and_link[0];
  u32 where = Register(tls + TLS_HANDLER_DATA);
  if (where == 0)
  {
    stack = AlignDown(stack - sizeof(ExceptionData), 8);
    where = stack;
  }
  else if (where == 1)
  {
    where = AlignDown(stack_and_link[0] - sizeof(ExceptionData), 8);
    if (stack == stack_and_link[0])
      stack = where;
  }
  ExceptionData& data = *reinterpret_cast<ExceptionData*>(where);
  data.type = type;
  data.status = status;
  data.address = address;
  data.fpexc = fpu[0];
  data.fpinst = fpu[1];
  data.fpinst2 = fpu[2];
  for (u32 i = 0; i < 13; ++i)
    data.registers[i] = frame->r[i];
  data.stack_pointer = stack_and_link[0];
  data.link = stack_and_link[1];
  data.pc = frame->pc;
  data.cpsr = frame->cpsr;

  frame->r[0] = where;
  frame->r[1] = where + offsetof(ExceptionData, registers);
  frame->pc = handler & ~1u;
  frame->cpsr = SYSTEM_MODE | ((handler & 1) != 0 ? THUMB : 0);
  stack_and_link[0] = stack;
  SetAppStackAndLink(stack_and_link);
}
}  // namespace Firm
