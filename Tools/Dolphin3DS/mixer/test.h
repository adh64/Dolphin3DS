// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include <string>
#include "Common/CommonTypes.h"
constexpr u32 RAM_SIZE = 0x200000;
constexpr u32 ARAM_BYTES = 0x100000;
extern u8 g_ram[RAM_SIZE];
extern u8 g_aram[ARAM_BYTES];
extern bool g_with_thread;
extern u32 g_errors, g_interrupts, g_boot_crc;
s64 Now();
size_t EventsLeft();
void ResetTime();
void Advance(s64 ticks);
