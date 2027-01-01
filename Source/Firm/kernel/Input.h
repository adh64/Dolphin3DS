// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Buttons, sticks, the touch screen, and the small processor that looks after the power.

#pragma once

#include "Cpu.h"

namespace Firm
{
struct Session;

// A thread on this core that looks at everything 250 times per second. It starts the sound chip,
// too, because that one also measures the circle pad and the touch screen.
void StartInput();
bool IsInputReady();

u32 GetBatteryLevel();  // 0-5
u32 GetSystemModel();

// hid:USER and ir:rst
void HandleButtons(Session* session, u32* command);
void HandleRightStick(Session* session, u32* command);
}  // namespace Firm
