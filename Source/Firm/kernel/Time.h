// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The time since the start in ticks of 268 MHz, like svcGetSystemTick, and each core's own timer.

#pragma once

#include "Cpu.h"

namespace Firm
{
constexpr u32 TICKS_PER_SECOND = 268111856;
constexpr u32 TICKS_PER_MILLISECOND = TICKS_PER_SECOND / 1000;

// Starts the counter. Only core 0 does this, before anything else needs the time.
void StartCounter();
// The counter may run at a multiple of the expected speed, depending on the CPU's clock. This gets
// the ticks that it counted in a time that should have taken `expected` of them, and corrects it.
// Returns the factor. Only before there are other threads.
u32 CorrectCounter(u32 counted, u32 expected);

u64 GetTicks();
u64 NanosecondsToTicks(u64 nanoseconds);
// What system calls get: a time from now, negative for no limit.
u64 TimeFromNow(s64 nanoseconds);

// This core's timer: an interrupt at this time (or a bit earlier when it's far away).
void SetTimer(u64 time);
void HandleTimer();

// Waits without giving the core to other threads. Also works with interrupts off.
void BusyWait(u32 microseconds);
}  // namespace Firm
