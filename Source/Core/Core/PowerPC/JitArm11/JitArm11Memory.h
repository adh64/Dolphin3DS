// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Executable memory for JitArm11 on the Nintendo 3DS.

#pragma once

#include <cstddef>
#include <span>

#include "Common/CommonTypes.h"

namespace JitArm11Memory
{
// Makes the code region executable (Luma3DS allows read/write/execute pages) and checks that
// generated code runs, and that rewritten code runs in its new form. Returns nullptr when the
// system refuses; the JIT then can't be used. Must be called on the thread that runs the JIT.
u8* GetCodeRegion(size_t* size, size_t* hot_size);

// Makes code written to [begin, end) and single patched instructions visible to instruction fetches
// on the current core.
void FlushCode(const void* begin, const void* end, std::span<u8* const> patches = {});

// For code that another core is going to run: see Common::CTR::CleanCode.
void CleanCode(const void* begin, const void* end);

// Zeroed memory for a big table that's read all over the place. It comes in large pages if
// possible, as the CPU only remembers where a few dozens of pages are. Null if there's none left.
void* AllocateTable(size_t size);
void FreeTable(void* table);

// Whether the system keeps the byte order that a thread has switched to, whatever comes in between.
// Generated code relies on that. Uses a few bytes of the code region.
bool IsEndiannessKept(u8* code);

// From here on, if an instruction of the current thread raises a data abort, the thread goes on at
// the address that find_exit returns for that instruction (or one a little behind it), in
// big-endian mode, and with all registers as they were except for r0-r3 and the flags. If it
// returns nullptr, the system gets to handle the abort, as it does with all other exceptions.
using FindExitFunction = const u8* (*)(void* context, const u8* abort_pc);
void StartCatchingAborts(FindExitFunction find_exit, void* context);
void StopCatchingAborts();

// Around the test of that. Begin returns false if the app didn't get to the end of it before.
bool BeginRiskyTest();
void EndRiskyTest();

// Whether loads and stores of the app raise a data abort everywhere in this range.
bool IsUnmapped(u32 address, u32 size);
}  // namespace JitArm11Memory
