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
  Entry& entry = m_entries[m_count % SIZE];
  m_count += 1;
  entry.pc_and_kind = state.pc | (is_return ? IS_RETURN : 0);
  entry.srr0 = SRR0(state);
  entry.srr1 = SRR1(state);
  entry.lr = LR(state);
  for (u32 i = 0; i < entry.gprs.size(); ++i)
    entry.gprs[i] = state.gpr[i];
}

std::string ExceptionHistory::Describe() const
{
  std::string text = "PC, SRR0, SRR1, LR, r0-r4:";
  const u32 count = m_count;
  for (u32 i = count - std::min(count, SIZE); i != count; ++i)
  {
    const Entry& entry = m_entries[i % SIZE];
    const u32 pc_and_kind = entry.pc_and_kind;
    const u32 lr = entry.lr;
    fmt::format_to(std::back_inserter(text), "\n {}: {} {:08x} {:08x} {:08x} {:08x}", i + 1,
                   (pc_and_kind & IS_RETURN) != 0 ? "return" : "exception",
                   pc_and_kind & ~IS_RETURN, entry.srr0, entry.srr1, lr);
    for (const u32 gpr : entry.gprs)
      fmt::format_to(std::back_inserter(text), " {:08x}", gpr);
  }
  return text;
}
}  // namespace PowerPC
