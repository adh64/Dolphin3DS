// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// PC test: MEM1 for everything but the vertex arrays, which are in MEM2.
#pragma once
#include <span>
#include "Common/CommonTypes.h"
namespace Memory
{
class MemoryManager
{
public:
  static constexpr u32 SIZE = 24 << 20;
  u8* GetPointerForRange(u32 address, size_t size) const
  {
    address &= 0x1FFFFFFF;
    return address < SIZE && size <= SIZE - address ? m_ram + address : nullptr;
  }
  std::span<u8> GetSpanForAddress(u32 address) const
  {
    address &= 0x1FFFFFFF;
    return address < SIZE ? std::span<u8>(m_ram + address, SIZE - address) : std::span<u8>();
  }
  const u8* GetEXRAM() const { return m_arrays; }
  u32 GetExRamSize() const { return m_arrays_size; }
  u32 GetExRamSizeReal() const { return m_arrays_size; }
  const u8* GetFakeVMEM() const { return nullptr; }
  u32 GetFakeVMemSize() const { return 0; }
  const u8* GetRAM() const { return m_ram; }
  u32 GetRamSize() const { return SIZE; }
  u32 GetRamSizeReal() const { return SIZE; }
  u8* m_ram = nullptr;
  const u8* m_arrays = nullptr;
  u32 m_arrays_size = 0;
};
}  // namespace Memory
