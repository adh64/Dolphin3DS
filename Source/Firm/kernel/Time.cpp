// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Time.h"

#include "Scheduler.h"

namespace Firm
{
// Each core's private timer, and the watchdog of core 0 as seen from any core. The watchdog counts
// down all the time and starts again at the top.
constexpr u32 TIMER_LOAD = MPCORE_REGISTERS + 0x600;
constexpr u32 TIMER_CONTROL = MPCORE_REGISTERS + 0x608;
constexpr u32 TIMER_STATUS = MPCORE_REGISTERS + 0x60C;
constexpr u32 COUNTER_LOAD = MPCORE_REGISTERS + 0x720;
constexpr u32 COUNTER_VALUE = MPCORE_REGISTERS + 0x724;
constexpr u32 COUNTER_CONTROL = MPCORE_REGISTERS + 0x728;

// Both count with half the speed of the ticks.
constexpr u32 COUNTS_PER_SECOND = TICKS_PER_SECOND / 2;

// The counter has 32 bits. Core 0 adds what has passed to the total at least once per second. The
// sequence number is odd while it does.
static volatile u32 s_sequence;
static volatile u32 s_last_value;
static volatile u32 s_total_low;
static volatile u32 s_total_high;
static u32 s_prescaler;

static void Restart()
{
  Register(COUNTER_CONTROL) = 0;
  Register(COUNTER_LOAD) = 0xFFFFFFFF;
  Register(COUNTER_CONTROL) = s_prescaler << 8 | 3;  // On, again and again, no interrupt.
}

void StartCounter()
{
  Restart();
  s_last_value = 0xFFFFFFFF;
}

u32 CorrectCounter(u32 counted, u32 expected)
{
  u32 factor = (counted + expected / 2) / expected;
  if (factor == 0)
    factor = 1;
  if (factor > 1 && factor <= 16)
  {
    const u32 state = DisableInterrupts();
    s_prescaler = factor - 1;
    Restart();
    s_last_value = 0xFFFFFFFF;
    RestoreInterrupts(state);
  }
  return factor;
}

u64 GetTicks()
{
  u32 sequence;
  u64 total;
  do
  {
    sequence = s_sequence;
    MemoryBarrier();
    total = static_cast<u64>(s_total_high) << 32 | s_total_low;
    total += s_last_value - Register(COUNTER_VALUE);
    MemoryBarrier();
  } while ((sequence & 1) != 0 || sequence != s_sequence);
  return total * 2;
}

static void UpdateTotal()
{
  const u32 state = DisableInterrupts();
  const u32 value = Register(COUNTER_VALUE);
  const u64 total = (static_cast<u64>(s_total_high) << 32 | s_total_low) + (s_last_value - value);
  s_sequence = s_sequence + 1;
  MemoryBarrier();
  s_last_value = value;
  s_total_low = static_cast<u32>(total);
  s_total_high = static_cast<u32>(total >> 32);
  MemoryBarrier();
  s_sequence = s_sequence + 1;
  RestoreInterrupts(state);
}

u64 NanosecondsToTicks(u64 nanoseconds)
{
  const u64 seconds = nanoseconds / 1'000'000'000;
  const u64 rest = nanoseconds % 1'000'000'000;
  return seconds * TICKS_PER_SECOND + rest * TICKS_PER_SECOND / 1'000'000'000;
}

u64 TimeFromNow(s64 nanoseconds)
{
  // More than 100 years are no limit either.
  if (nanoseconds < 0 || nanoseconds > 0x2BCD'0000'0000'0000)
    return FOREVER;
  return GetTicks() + NanosecondsToTicks(static_cast<u64>(nanoseconds));
}

void SetTimer(u64 time)
{
  const u64 now = GetTicks();
  u32 counts = COUNTS_PER_SECOND;
  if (time <= now)
    counts = 1;
  else if (time - now < TICKS_PER_SECOND)
    counts = static_cast<u32>(time - now) / 2 + 1;
  Register(TIMER_CONTROL) = 0;
  Register(TIMER_LOAD) = counts;
  Register(TIMER_CONTROL) = s_prescaler << 8 | 5;  // On, once, with an interrupt.
}

void HandleTimer()
{
  Register(TIMER_STATUS) = 1;
  if (GetCore() == 0)
    UpdateTotal();
  CheckTimeouts();
}

void BusyWait(u32 microseconds)
{
  const u64 end = GetTicks() + NanosecondsToTicks(static_cast<u64>(microseconds) * 1000);
  while (GetTicks() < end)
  {
  }
}
}  // namespace Firm
