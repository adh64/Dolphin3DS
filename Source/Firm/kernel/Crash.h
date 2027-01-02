// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// What happens when the app or the kernel can't go on.

#pragma once

#include "Cpu.h"

namespace Firm
{
struct Frame;

// Something is wrong in the kernel itself.
[[noreturn]] void Panic(const char* what, u32 value);
// The app can't go on. Shows its registers and writes them to the SD card.
[[noreturn]] void StopApp(const char* what, const Frame* frame, u32 link, u32 stack, u32 address,
                          u32 status);
bool HasCrashed();

// If the app doesn't call this again in so many seconds, it hangs, and there's a list of what its
// threads do. 0 stops the watch.
void SetTimeOfHang(u32 seconds);
void StartWatching(u32 core);

// The MCU turns the 3DS off and on again, or only off. Files have to be closed already.
[[noreturn]] void Restart();
[[noreturn]] void PowerOff();
}  // namespace Firm
