// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The test's sound memory: 16 MB, all of its addresses mirrored like the GameCube's.
#pragma once
#include "Common/CommonTypes.h"
extern u8 g_aram[0x1000000];
extern bool g_no_ranges;
namespace DSP
{
class DSPManager
{
public:
  u8 ReadARAM(u32 address) const { return g_aram[address & 0xffffff]; }
  void WriteARAM(u8 value, u32 address) { g_aram[address & 0xffffff] = value; }
  const u8* GetARAMRange(u32 address, u32 size) const
  {
    const u32 offset = address & 0xffffff;
    return !g_no_ranges && offset + size <= sizeof(g_aram) ? g_aram + offset : nullptr;
  }
};
}  // namespace DSP
