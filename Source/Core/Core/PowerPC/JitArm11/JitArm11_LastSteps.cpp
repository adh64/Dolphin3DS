// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What the JIT did last, for the log of a game that has crashed.
//
// Such a game has jumped to an address without code, for example, and that may be a mistake of the
// JIT's. By then it's too late to see which block has done it. So C++ code notes everything that
// it does about the program, and where it left the generated code before that. While a game loads
// and whenever something unusual happens, most blocks go through C++ at least once. For the last
// ones, the log gets the PowerPC code and what became of it.

#include "Core/PowerPC/JitArm11/JitArm11.h"

#include <algorithm>
#include <iterator>
#include <string>
#include <vector>

#include <fmt/format.h>

#include "Common/BitUtils.h"
#include "Common/CommonTypes.h"
#include "Common/Swap.h"
#include "Core/HW/Memmap.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

namespace
{
constexpr size_t MAX_BLOCKS_WITH_CODE = 10;
constexpr u32 WORDS_PER_LINE = 16;
}  // namespace

void JitArm11::AddStep(Step step, u32 from)
{
  m_last_steps[m_step_count++ % m_last_steps.size()] = {
      .step = step,
      .from = from,
      .to = m_ppc_state.pc,
      .lr = LR(m_ppc_state),
      .exceptions = m_system.GetPowerPC().GetExceptionHistory().GetCount(),
      .exit = m_context.exit,
  };
}

const JitBlock* JitArm11::FindBlock(const u8* code) const
{
  // The blocks from `begin` to `end` follow each other in memory.
  const auto find = [code](const u8* begin, const u8* end) -> const JitBlock* {
    while (begin != end)
    {
      const BlockHeader& header = *reinterpret_cast<const BlockHeader*>(begin);
      if (code >= begin && code < header.next)
        return header.block;
      begin = header.next;
    }
    return nullptr;
  };
  for (const CodeRing* const ring : {&m_usual_code, &m_hot_code})
  {
    if (const JitBlock* const block = find(ring->begin, ring->next_block))
      return block;
    if (ring->oldest_block == ring->end)
      continue;
    if (const JitBlock* const block = find(ring->oldest_block, ring->last_block_end))
      return block;
  }
  return nullptr;
}

std::string JitArm11::DescribeLastSteps() const
{
  std::string text = "The JIT's last steps: from, to, LR, exceptions so far, the last block and "
                     "where it was left:";
  std::vector<const JitBlock*> blocks;
  const u32 size = static_cast<u32>(m_last_steps.size());
  for (u32 i = m_step_count - std::min(m_step_count, size); i != m_step_count; ++i)
  {
    const LastStep& step = m_last_steps[i % size];
    const char* const name = step.step == Step::Run       ? "ran" :
                             step.step == Step::Interpret ? "interpreted" :
                             step.step == Step::Watch     ? "watched" :
                             step.step == Step::Compile   ? "compiled" :
                                                            "used again";
    fmt::format_to(std::back_inserter(text), "\n {}: {} {:08x} {:08x} {:08x} {}", i + 1, name,
                   step.from, step.to, step.lr, step.exceptions);
    if (step.step != Step::Run)
      continue;
    const JitBlock* const block = FindBlock(step.exit);
    if (!block)
    {
      text += " unknown";
      continue;
    }
    fmt::format_to(std::back_inserter(text), " {:08x} {:x}", block->effectiveAddress,
                   step.exit - block->near_begin);
    // The last one comes last.
    std::erase(blocks, block);
    blocks.push_back(block);
  }

  const auto& memory = m_system.GetMemory();
  for (size_t i = blocks.size() - std::min(blocks.size(), MAX_BLOCKS_WITH_CODE); i < blocks.size();
       ++i)
  {
    const JitBlock& block = *blocks[i];
    const bool is_hot = block.near_begin >= m_hot_code.begin && block.near_begin < m_hot_code.end;
    fmt::format_to(
        std::back_inserter(text), "\nBlock {:08x}, flags {:x}{}, at {}:", block.effectiveAddress,
        static_cast<u32>(block.feature_flags), is_hot ? ", hot" : "", fmt::ptr(block.near_begin));
    for (const auto& [begin, end] : block.physical_addresses)
    {
      fmt::format_to(std::back_inserter(text), "\n {:08x}:", begin);
      for (u32 address = begin; address < end; address += sizeof(u32))
        fmt::format_to(std::back_inserter(text), " {:08x}", memory.Read_U32(address));
    }
    for (const u8* code = block.near_begin; code < block.near_end; code += sizeof(u32))
    {
      const bool is_new_line = (code - block.near_begin) % (WORDS_PER_LINE * sizeof(u32)) == 0;
      fmt::format_to(std::back_inserter(text), "{}{:08x}", is_new_line ? "\n  " : " ",
                     u32(Common::BitCastPtr<u32>(code)));
    }
  }
  return text;
}
