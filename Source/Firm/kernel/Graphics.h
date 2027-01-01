// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The screens and the GPU.

#pragma once

#include "Cpu.h"

namespace Firm
{
struct Session;

// Gets the GPU ready. The screens are on already.
void InitGpu();
// On the core that calls this, the interrupts of the screens and the GPU arrive from now on.
void StartGraphicsInterrupts();
// How many pictures the top screen has shown.
u32 GetFrameCount();

// gsp::Gpu
void HandleGraphics(Session* session, u32* command);
}  // namespace Firm
