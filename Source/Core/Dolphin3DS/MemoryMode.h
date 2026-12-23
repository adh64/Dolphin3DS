// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// How much application memory Dolphin3DS got.
//
// GameCube emulation needs ~65 MiB of emulated memory (MEM1, ARAM, fake VMEM) and Wii emulation
// ~88 MiB (MEM1 + MEM2), on top of Dolphin's own code and caches. That only fits in the New 3DS
// extended memory modes. Dolphin3DS ships as a CIA whose exheader asks for the largest one,
// 178 MiB of APPLICATION memory (memory type 7, SystemModeExt: 178MB in Dolphin3DS.rsf); the
// console switches to it when the title starts.

#pragma once

#include <cstdint>
#include <string>

namespace Dolphin3DS::MemoryMode
{
// APPLICATION region size in the New 3DS "124 MB" mode (memory type 6), the least Dolphin3DS
// can work with.
constexpr std::uint32_t EXTENDED_APP_MEMORY = 0x07C00000;
// APPLICATION region size in the New 3DS "178 MB" mode (memory type 7), which the CIA requests.
constexpr std::uint32_t DEV1_APP_MEMORY = 0x0B200000;

struct MemoryInfo
{
  bool is_new_3ds = false;
  std::uint32_t app_region_size = 0;  // osGetMemRegionSize(MEMREGION_APPLICATION)
  std::uint32_t app_region_free = 0;
};

MemoryInfo Query();

inline bool HasExtendedMemory(const MemoryInfo& info)
{
  return info.app_region_size >= EXTENDED_APP_MEMORY;
}

std::string Describe(const MemoryInfo& info);
}  // namespace Dolphin3DS::MemoryMode
