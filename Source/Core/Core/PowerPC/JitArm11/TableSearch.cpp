// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/JitArm11/TableSearch.h"

#include <algorithm>

#include "Common/CommonTypes.h"
#include "Common/Swap.h"
#include "Core/PowerPC/BigEndianState.h"
#include "Core/PowerPC/ConditionRegister.h"
#include "Core/PowerPC/JitArm11/LoopJobs.h"
#include "Core/PowerPC/JitArm11/LoopStages.h"
#include "Core/PowerPC/PowerPC.h"

using namespace LoopJobs;

namespace
{
constexpr u32 ENTRY_SIZE = 24;
constexpr u32 KEY_OFFSET = 20;
constexpr u32 ENTRY_WORDS = ENTRY_SIZE / sizeof(u32);

// Returns how many of these entries are before the one with this key.
u32 CountOthers(const u32* keys, u32 count, u32 key)
{
  // Four entries are as large as three lines of the cache.
  constexpr u32 STEP = 4;
  constexpr u32 LINE_WORDS = 32 / sizeof(u32);
  constexpr u32 LINES_AHEAD = 4;
  u32 left = count;
  for (; left >= STEP; left -= STEP)
  {
    for (u32 i = 0; i < STEP * ENTRY_WORDS; i += LINE_WORDS)
      __builtin_prefetch(keys + LINES_AHEAD * LINE_WORDS + i);
    const u32 first = keys[0];
    const u32 second = keys[ENTRY_WORDS];
    const u32 third = keys[2 * ENTRY_WORDS];
    const u32 fourth = keys[3 * ENTRY_WORDS];
    if (first == key || second == key || third == key || fourth == key)
      break;
    keys += STEP * ENTRY_WORDS;
  }
  for (; left != 0 && *keys != key; --left)
    keys += ENTRY_WORDS;
  return count - left;
}
}  // namespace

void TableSearch::SetUp(const Runner& runner)
{
  m_jobs.Clear();
  m_jobs.Add(runner.GetEnd(), 0, nullptr, {});
}

Work TableSearch::Prepare(PowerPC::PowerPCState& state, const MemoryAreas& memory,
                          const Cycles& cycles)
{
  // With fewer entries than this, getting here takes longer than the search.
  constexpr u32 MIN_ROUNDS = 16;
  constexpr u32 MAX_ROUNDS = 0x10000;
  const u32 rounds_left = CTR(state);
  if (rounds_left < MIN_ROUNDS)
    return {};
  const auto* const table = GetPointer<PowerPC::BigEndian<u32>>(memory, state.gpr[31]);
  if (!table)
    return {};
  const u32 key = state.gpr[3];
  const u32 first_entry = *table + state.gpr[4];
  const u32 count = GetRoundsInSlice(state, std::min(rounds_left - 1, MAX_ROUNDS), cycles.round);
  const u32 keys =
      GetHostAddress(memory, first_entry + KEY_OFFSET, (count - 1) * ENTRY_SIZE + sizeof(u32));
  if (keys == 0)
    return {};
  const auto* const host_keys = reinterpret_cast<const u32*>(uintptr_t{keys});
  const u32 rounds = CountOthers(host_keys, count, Common::swap32(key));
  if (rounds == 0)
    return {};

  // What the last one of these rounds has left behind.
  const u32 last_key = Common::swap32(host_keys[(rounds - 1) * ENTRY_WORDS]);
  state.gpr[0] = last_key;
  state.gpr[5] = first_entry + (rounds - 1) * ENTRY_SIZE;
  state.cr.SetField(0, (last_key < key ? PowerPC::CR_LT : PowerPC::CR_GT) | state.GetXER_SO());
  state.gpr[4] += rounds * ENTRY_SIZE;
  state.gpr[6] += rounds;
  CTR(state) = rounds_left - rounds;
  state.downcount -= static_cast<int>(rounds * cycles.round);
  return {.jobs = m_jobs.GetFirst(), .rounds = rounds};
}
