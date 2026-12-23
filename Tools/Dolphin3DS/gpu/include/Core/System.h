// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// PC test: only the parts that the renderer uses.
#pragma once
#include "Core/HW/Memmap.h"
#include "VideoCommon/Fifo.h"
class PixelShaderManager;
namespace Core
{
class System
{
public:
  static System& GetInstance();
  Memory::MemoryManager& GetMemory() { return m_memory; }
  PixelShaderManager& GetPixelShaderManager();
  Fifo::FifoManager& GetFifo() { return m_fifo; }
  bool IsWii() const { return false; }
  Fifo::FifoManager m_fifo;
  Memory::MemoryManager m_memory;
};
}  // namespace Core
