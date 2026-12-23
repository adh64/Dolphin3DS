// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include "Common/CommonTypes.h"
constexpr u32 RAM_SIZE = 0x200000;
extern u8 g_ram[RAM_SIZE];
extern u32 g_flushes, g_runs, g_checks;
void ConsumeAll();
