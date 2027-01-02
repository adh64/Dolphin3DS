// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>

#include "Common/CommonTypes.h"
#include "Dolphin3DS/UI/Canvas.h"

// Gets frames from the software renderer onto the 3DS top screen (400x240, RGBA8).
namespace Dolphin3DS::Present
{
void Initialize();
void Shutdown();

// Main thread: gives the top screen to the game. Until its first frame, there's a page of
// Dolphin3DS on it. If it's wide, the screen shows 800 pixels in a line instead of 400.
void EnterEmulationMode(bool is_wide, const std::function<void(UI::Canvas&)>& draw_page);
// Main thread: after this, Display can draw on the top screen again.
void LeaveEmulationMode();

// Main thread: copy the newest finished frame (if any) to the top screen. Returns true if a new
// frame was shown.
bool PresentPendingFrame();

// Frames received from the emulator since Initialize().
u32 GetFrameCount();
}  // namespace Dolphin3DS::Present
