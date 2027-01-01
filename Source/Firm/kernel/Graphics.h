// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The screens and the GPU.

#pragma once

#include "Cpu.h"

namespace Firm
{
struct Session;

// Resets the GPU and both display controllers. The screens stay on.
void InitGpu();
// Until a display (0 is the top one) has read all of its picture, so that changes to its registers
// only count for the next one.
void WaitForBorder(u32 screen);
// For the log. 0: picture format and address. 1: state, and how many frames had an error.
u64 DescribeDisplay(u32 screen, u32 what);
// On the core that calls this, the interrupts of the screens and the GPU arrive from now on.
void StartGraphicsInterrupts();
// How many pictures the top screen has shown.
u32 GetFrameCount();

// gsp::Gpu
void HandleGraphics(Session* session, u32* command);
}  // namespace Firm
