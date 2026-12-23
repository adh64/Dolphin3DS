// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include <cstring>
#include "Common/CommonTypes.h"
namespace Memory
{
struct MemoryManager
{
  template <typename T>
  void CopyFromEmuSwapped(T*, u32, size_t) const
  {
  }
};
}  // namespace Memory
