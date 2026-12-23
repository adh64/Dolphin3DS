// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>

#include "Common/CommonTypes.h"

namespace PowerPC
{
struct PowerPCState;

// The last exceptions and the returns from them, for the log of a game that has crashed: many
// things that can go wrong do so there.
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
  struct Entry
  {
    bool is_return;
    u32 pc;  // the exception's vector, or where the return is
    u32 srr0;
    u32 srr1;
    u32 lr;
    std::array<u32, 5> gprs;
  };
  std::array<Entry, 16> m_entries{};
  u32 m_count = 0;
};
}  // namespace PowerPC
