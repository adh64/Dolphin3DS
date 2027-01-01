// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Lets other cores do something, such as cleaning their own caches.

#pragma once

#include "Cpu.h"

namespace Firm
{
constexpr u32 IPI_RESCHEDULE = 8;
constexpr u32 IPI_CROSS_CALL = 9;

// Runs a function on all cores that have joined, this one included, and waits for them.

void CallOnAllCores(void (*function)(u32 first, u32 second), u32 first, u32 second);
void JoinCrossCalls();

// Whoever waits with interrupts off has to call this, or two cores would wait for each other.
void AnswerCrossCalls();

void SendInterrupt(u32 id, u32 core_mask);
}  // namespace Firm
