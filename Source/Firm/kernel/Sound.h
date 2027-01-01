// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The sound hardware plays a ring of samples again and again, without the DSP.

#pragma once

#include "Cpu.h"

namespace Firm
{
// Two buffers of 16-bit samples for left and right, in one piece of physical memory each.
bool StartSound(u32 left, u32 right, u32 size, u32 rate);
void StopSound();
// 0-0x8000
void SetVolume(u32 volume);
// How many bytes of its buffer have been played in this round.
u32 GetSoundPosition();
}  // namespace Firm
