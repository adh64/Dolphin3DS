// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The threaded test of the video thread: what the parts of it share.
#pragma once
#include <atomic>
#include "Common/CommonTypes.h"

constexpr u32 RAM_SIZE = 0x400000;
extern u8 g_ram[RAM_SIZE];

// The video thread's side (stubs.cpp calls these).
void OnEfbCopy(u32 address);  // a copy that is written to emulated RAM
void OnXfbCopy();
extern std::atomic<u32> g_alerts;
