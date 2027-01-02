// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Starts the cores, and leads interrupts to the drivers.

#pragma once

#include "Cpu.h"

namespace Firm
{
// Switches to 804 MHz and lets the other three cores run SecondaryStart. The MMU is off then.
// Returns how many cores there are, 0 if this isn't a New 3DS.
u32 StartCores();
// The unit that keeps the cores' caches coherent.
void InitCoherency();

// Each core does this for itself.
void InitInterrupts();
// The handler runs on this core from now on, with interrupts off.
void SetInterruptHandler(u32 id, u32 core, void (*handler)(u32 id));
// What a core has handled last, for the message about one that has stopped.
u32 GetLastInterrupt(u32 core);
}  // namespace Firm
