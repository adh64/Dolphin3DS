// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>

namespace Common::CTR
{
// Allocates `size` bytes (rounded up to whole pages) of zeroed memory straight from the kernel's
// pool of free application memory, bypassing newlib's heap, or falls back to the heap. Meant for
// big, long-lived blocks such as emulated RAM. Returns nullptr on failure.
void* AllocateLargeBlock(std::size_t size);

// Frees a block from AllocateLargeBlock. Returns false (and does nothing) for any other pointer.
bool FreeLargeBlock(void* ptr);

// Bytes of application memory the kernel can still hand out.
std::size_t GetFreeAppMemory();

// Total size of the blocks AllocateLargeBlock handed out that are still allocated.
std::size_t GetLargeBlockTotal();
}  // namespace Common::CTR
