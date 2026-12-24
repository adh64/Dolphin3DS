// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include <atomic>
#include <string>
#include <thread>
#include "Common/CommonTypes.h"
class DSPEmulator;
constexpr u32 RAM_SIZE = 0x200000;
constexpr u32 ARAM_BYTES = 0x100000;
extern u8 g_ram[RAM_SIZE];
extern u8 g_aram[ARAM_BYTES];
extern bool g_with_thread;
extern bool g_in_step;  // The setting for games that don't cope with the other cores being behind.
extern u32 g_errors, g_interrupts, g_boot_crc;
// Makes the work wait when it uses the emulated memory.
extern std::atomic<bool> g_hold_work;
extern std::thread::id g_cpu_thread;
s64 Now();
size_t EventsLeft();
void ResetTime();
void Advance(s64 ticks);
// This one gets its regular updates from now on, or none does.
void SetUpdatedDSP(DSPEmulator* dsp);
