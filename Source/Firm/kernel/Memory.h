// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// The page tables that all cores share, who has which part of the FCRAM, and the caches.

#pragma once

#include "Cpu.h"

namespace Firm
{
// Bits of the kind that the 3DS's system calls use.
constexpr u32 PERMISSION_READ = 1;
constexpr u32 PERMISSION_WRITE = 2;
constexpr u32 PERMISSION_EXECUTE = 4;

// Builds the tables for the kernel itself. The MMU is off then.
void InitPageTables();
// What EnableMmu needs.
u32 GetTranslationTableBase();

// FCRAM in pages. Returns 0 if there isn't enough in one piece.
u32 AllocatePhysical(u32 size, u32 alignment, bool from_the_top);
void ReservePhysical(u32 address, u32 size);
void FreePhysical(u32 address, u32 size);
u32 GetFreeMemory();

// Addresses and sizes are multiples of 4 KiB. Unmap makes all cores forget the old mapping.
void Map(u32 address, u32 physical_address, u32 size, u32 permissions);
void Unmap(u32 address, u32 size);
// Maps each full section of the area as a whole, with all of the permissions that its pages had.
void JoinIntoSections(u32 address, u32 size);
// 0 if there's nothing.
u32 GetPhysicalAddress(u32 address);
u32 GetPermissions(u32 address);
bool IsMapped(u32 address, u32 size);

struct MemoryRegion
{
  u32 start;
  u32 size;
  u32 permissions;
  bool free;
};
// The part of the app's memory around this address that's all free or all used the same way.
MemoryRegion QueryMemory(u32 address);

// Memory for the app, as in svcControlMemory. The first returns false if there isn't enough.
bool AllocateHeap(u32 address, u32 size, u32 permissions);
u32 AllocateLinear(u32 address, u32 size, u32 permissions);
bool FreeAppMemory(u32 address, u32 size);
bool Protect(u32 address, u32 size, u32 permissions);
// For programs that write code, at any address below the heap. The end of a large piece is in the
// New 3DS's extra memory, if that isn't slower. The app can't give any of it back.
bool AllocateCode(u32 address, u32 size);
// A second address for some of the app's linear memory.
bool MapTwice(u32 memory, u32 size, u32 address);
bool UnmapSecond(u32 address, u32 size);

// How long it takes to get something that's in no cache, in picoseconds: from the FCRAM, and from
// the extra memory.
struct MemorySpeed
{
  u32 main;
  u32 extra;
};
void MeasureMemory();
MemorySpeed GetMemorySpeed();

// Makes the devices see what the cores wrote (clean), or the cores what devices wrote
// (invalidate), on all four cores and in the L2 cache. Any address that is mapped.
void CleanCaches(u32 address, u32 size);
void CleanAndInvalidateCaches(u32 address, u32 size);
// Forgets what the cores wrote. Only the lines at the ends, which may belong to others, stay.
void InvalidateCaches(u32 address, u32 size);
// New code: this core's caches only.
void CleanForCode(u32 address, u32 size);
void CleanAllCaches();

// The L2 cache's controller with the 3DS's own settings. Before the MMU is on.
bool InitL2Cache();
}  // namespace Firm
