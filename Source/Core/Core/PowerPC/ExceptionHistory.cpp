// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/ExceptionHistory.h"

#include <algorithm>
#include <iterator>
#include <string>

#include <fmt/format.h>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/PowerPC.h"

namespace PowerPC
{
void ExceptionHistory::Add(const PowerPCState& state, bool is_return)
{
  Entry& entry = m_entries[m_count++ % m_entries.size()];
  entry.is_return = is_return;
  entry.pc = state.pc;
  entry.srr0 = SRR0(state);
  entry.srr1 = SRR1(state);
  entry.lr = LR(state);
  for (u32 i = 0; i < entry.gprs.size(); ++i)
    entry.gprs[i] = state.gpr[i];
}

std::string ExceptionHistory::Describe() const
{
  std::string text = "PC, SRR0, SRR1, LR, r0-r4:";
  const u32 size = static_cast<u32>(m_entries.size());
  for (u32 i = m_count - std::min(m_count, size); i != m_count; ++i)
  {
    const Entry& entry = m_entries[i % size];
    fmt::format_to(std::back_inserter(text), "\n {}: {} {:08x} {:08x} {:08x} {:08x}", i + 1,
                   entry.is_return ? "return" : "exception", entry.pc, entry.srr0, entry.srr1,
                   entry.lr);
    for (const u32 gpr : entry.gprs)
      fmt::format_to(std::back_inserter(text), " {:08x}", gpr);
  }
  return text;
}
}  // namespace PowerPC
