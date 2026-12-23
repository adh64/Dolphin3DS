// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// PC test: only what the renderer uses.
#pragma once
#include "Common/CommonTypes.h"
#include "VideoCommon/LateReadCheck.h"
namespace Fifo
{
struct FifoManager
{
  void OnRamWrite() {}
  void OnRamRead(const u8*, u32, LateReadCheck::Kind) {}
  bool IsGameAhead() const { return false; }
};
}  // namespace Fifo
