// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include <array>
#include <malloc.h>
#include <map>
#include "Common/CommonTypes.h"
#include "Core/HLE/HLE.h"
#include "Core/HW/GPFifo.h"
namespace HLE
{
extern std::map<u32, HookFunction> g_test_hooks;
extern std::map<u32, HookType> g_test_hook_types;
}  // namespace HLE

// Where the write-gather pipe writes its data to when that isn't the pipe's own buffer.
constexpr u32 TEST_FIFO_SIZE = 0x8000;
extern std::array<u8, TEST_FIFO_SIZE + GPFifo::GATHER_PIPE_EXTRA_SIZE> g_test_fifo;

// Called when the game's commands so far should have reached the GPU.
extern void (*g_flush_gpu)();

// There's no real clock in the test, so that it comes to the same results each time: how many ticks
// a second of the game has, and how long the 3DS is supposed to take for each of them.
extern u32 g_ticks_per_second;
extern double g_us_per_tick;

// With little of it, the JIT doesn't keep blocks that aren't in use.
constexpr size_t MUCH_FREE_MEMORY = 100 << 20;
constexpr size_t LITTLE_FREE_MEMORY = 4 << 20;
extern size_t g_free_memory;
