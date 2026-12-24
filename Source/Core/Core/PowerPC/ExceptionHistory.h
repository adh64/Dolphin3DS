// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/BigEndianState.h"

class JitArm11;

namespace PowerPC
{
struct PowerPCState;

// The last exceptions and the returns from them, for the log of a game that has crashed: many
// things that can go wrong do so there. JitArm11's code adds returns by itself, so everything in
// here has the same byte order as in PowerPCState.
class ExceptionHistory
{
public:
  // Right after an exception was taken, or during the instruction that returns from one.
  void Add(const PowerPCState& state, bool is_return);
  // How many there have been so far.
  u32 GetCount() const { return m_count; }
  // One line for each, the last one at the end.
  std::string Describe() const;

private:
  friend class ::JitArm11;

  static constexpr u32 SIZE = 16;
  static constexpr u32 IS_RETURN = 1;
  struct Entry
  {
    // The exception's vector, or where the return is. In that case, it has IS_RETURN set.
    BigEndian<u32> pc_and_kind;
    u32 srr0;
    u32 srr1;
    BigEndian<u32> lr;
    std::array<BigEndian<u32>, 5> gprs;
  };
  std::array<Entry, SIZE> m_entries{};
  BigEndian<u32> m_count{};
};
}  // namespace PowerPC
