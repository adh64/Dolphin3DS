// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The lights behind the two screens.

#pragma once

#include "Cpu.h"

namespace Firm
{
constexpr u32 BRIGHTEST = 6;

// 0 is off, 1 to 5 are the steps that the HOME Menu has, and 6 is what the 3DS's own system only
// uses while it's being charged. The thread that looks after the buttons does it a moment later.
// Returns false if there's no such screen or step.
bool SetBrightness(u32 screen, u32 level);

// Only for that thread, which has the power chip (MCU) for itself. The events are the chip's.
void UpdateLights(u32 events);

// For the page about a crash: the light of the bottom screen has to be on, and no thread runs.
void TurnOnLightForCrash();
}  // namespace Firm
