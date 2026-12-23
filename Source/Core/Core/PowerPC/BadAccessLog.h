// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>

#include "Common/CommonTypes.h"

namespace Core
{
class System;
}

namespace PowerPC
{
// What dolphin.log says when a game reads, writes or goes on where there's nothing.
//
// That's nearly always a null pointer, which the game got from a mistake of the emulator's long
// before. On a console without a debugger, the log is all there is to find that mistake. So it gets
// the registers, the calls that led there and the code around them, once for each instruction.
// After that such accesses are only counted: writing a line for each of them takes far more time
// than the game itself.
//
// When a game goes on where there's no code, its registers don't say how it got there. So the log
// also gets the last exceptions, and what the JIT did last.
class BadAccessLog
{
public:
  void Add(Core::System& system, u32 address, bool write);
  // Comes before the exception that this raises.
  void AddJump(Core::System& system, u32 address);
  u64 GetCount() const { return m_count; }
  bool IsEmpty() const { return m_count == 0 && m_jumps == 0; }

private:
  // The instructions that have been in the log.
  std::vector<u32> m_reported;
  u64 m_count = 0;
  u32 m_jumps = 0;
};
}  // namespace PowerPC
