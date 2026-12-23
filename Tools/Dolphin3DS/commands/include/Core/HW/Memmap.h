// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// PC test: emulated RAM is one block at address 0.
#pragma once
#include <cstdlib>
#include <cstring>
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
  void CopyFromEmu(void* data, u32 address, size_t size) const
  {
    const u8* const pointer = GetPointerForRange(address, size);
    if (!pointer)
      std::abort();
    std::memcpy(data, pointer, size);
  }
  u8* GetRAM() const { return m_ram; }
  u8* GetEXRAM() const { return nullptr; }
  u32 GetRamSizeReal() const { return SIZE; }
  u8* m_ram = nullptr;
};
}  // namespace Memory
