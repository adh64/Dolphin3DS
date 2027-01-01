// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// Text on the bottom screen while the system starts and when something goes wrong. Needs nothing
// but the screens themselves, which the program that loads the .firm has turned on.

#pragma once

#include "Cpu.h"

namespace Firm
{
namespace Color
{
constexpr u16 WHITE = 0xFFFF;
constexpr u16 GRAY = 0xAD55;
constexpr u16 GREEN = 0x5FEB;
constexpr u16 RED = 0xFACB;
}  // namespace Color

// Shows an empty bottom screen of ours. Returns false if the screens are off.
bool InitScreen();
// Clears it and starts at the top again.
void ClearScreen();

// Knows %s, %d, %u, %x (always 8 digits) and %c.
void Print(u16 color, const char* format, ...);
// The same into memory. Returns the length.
u32 Format(char* out, u32 size, const char* format, ...);
u32 FormatList(char* out, u32 size, const char* format, __builtin_va_list arguments);

// Everything that was printed so far.
const char* GetPrinted();
}  // namespace Firm
