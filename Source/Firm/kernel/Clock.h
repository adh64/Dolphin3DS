// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The date and time, and the two pages with facts about the console that programs can read.

#pragma once

#include "Cpu.h"

namespace Firm
{
// Fills in everything but the time.
void InitSharedPages();
// Asks the 3DS's clock. Needs threads.
void ReadClock();

// Date in the upper half, time in the lower one, as on FAT file systems.
u32 GetFatTime();
// Since 2000.
u64 GetMillisecondsFromFatTime(u32 time);
}  // namespace Firm
