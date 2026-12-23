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
// What dolphin.log says when a game reads or writes where there's nothing.
//
// That's nearly always a null pointer, which the game got from a mistake of the emulator's long
// before. On a console without a debugger, the log is all there is to find that mistake. So it gets
// the registers, the calls that led there and the code around them, once for each instruction.
// After that such accesses are only counted: writing a line for each of them takes far more time
// than the game itself.
class BadAccessLog
{
public:
  void Add(Core::System& system, u32 address, bool write);
  u64 GetCount() const { return m_count; }

private:
  // The instructions that have been in the log.
  std::vector<u32> m_reported;
  u64 m_count = 0;
};
}  // namespace PowerPC
