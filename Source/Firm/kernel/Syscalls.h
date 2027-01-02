// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// What this system has and the 3DS's own doesn't. Dolphin's side is Source/Core/Common/CTR/Firm.h.

#pragma once

#include "Cpu.h"

namespace Firm
{
// svcGetSystemInfo's answer to this is 1 here, and an error elsewhere.
constexpr u32 SYSTEM_INFO_FIRM = 0x4649524D;

constexpr u32 SYSCALL_START_SOUND = 0xD0;
constexpr u32 SYSCALL_STOP_SOUND = 0xD1;
constexpr u32 SYSCALL_SET_VOLUME = 0xD2;
constexpr u32 SYSCALL_GET_SOUND_POSITION = 0xD3;
// Memory at an address, which the program can also run code from.
constexpr u32 SYSCALL_ALLOCATE_CODE = 0xD4;
// A second address for linear memory.
constexpr u32 SYSCALL_MAP_TWICE = 0xD5;
constexpr u32 SYSCALL_UNMAP_SECOND = 0xD6;
constexpr u32 SYSCALL_SET_BRIGHTNESS = 0xD7;
// The program says that it still runs, and for how many seconds it may be silent from now on.
// 0: for as long as it wants.
constexpr u32 SYSCALL_STILL_RUNS = 0xD8;
}  // namespace Firm
