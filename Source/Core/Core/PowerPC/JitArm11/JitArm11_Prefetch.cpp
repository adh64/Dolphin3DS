// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Loops that go through a table or an array: each round asks the L1 cache for the data that a later
// round needs. A load that has to wait for its data costs more than all other instructions of such
// a loop together, but the memory can work on several requests while the program goes on.

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <optional>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/PPCAnalyst.h"

namespace
{
// The data should be asked for about as long before it's used as the memory takes. This is that
// time in guest instructions.
constexpr u32 INSTRUCTIONS_AHEAD = 48;
constexpr s32 MAX_DISTANCE = 512;
// Steps from one round to the next that are smaller than this get to a new cache line too rarely to
// be worth an instruction in each round.
constexpr s32 MIN_STEP = 8;
constexpr u32 MAX_PREFETCHES = 4;
}  // namespace

// How much the results of an instruction change from one round of a loop to the next, if its
// operands change by these steps. That's a guess: loads from the same address in each round are
// expected to find the same value there.
std::optional<s32> JitArm11::GetResultStep(UGeckoInstruction inst, const Effects& effects,
                                           const Steps& steps)
{
  const auto add = [](std::optional<s32> a, std::optional<s32> b, u32 factor) {
    using Step = std::optional<s32>;
    return a && b ? Step(static_cast<s32>(static_cast<u32>(*a) + static_cast<u32>(*b) * factor)) :
                    Step();
  };
  switch (inst.OPCD)
  {
  case 7:  // mulli
    return add(0, steps[inst.RA], static_cast<u32>(inst.SIMM_16));
  case 14:  // addi
  case 15:  // addis
    return inst.RA == 0 ? 0 : steps[inst.RA];
  case 21:  // rlwinm
    if (inst.MB == 0 && inst.ME == 31 - inst.SH)
      return add(0, steps[inst.RS], 1U << inst.SH);
    break;
  case 31:
    if (inst.SUBOP10 == 266)  // add
      return add(steps[inst.RA], steps[inst.RB], 1);
    if (inst.SUBOP10 == 40)  // subf
      return add(steps[inst.RB], steps[inst.RA], ~0U);
    if (inst.SUBOP10 == 444 && inst.RS == inst.RB)  // mr
      return steps[inst.RS];
    break;
  default:
    break;
  }
  // The others have the same result if they work with the same values.
  if ((effects.in.regs & ~LIVE_GPRS) != 0)
    return std::nullopt;
  for (u64 rest = effects.in.regs; rest != 0; rest &= rest - 1)
  {
    if (steps[std::countr_zero(rest)] != 0)
      return std::nullopt;
  }
  return 0;
}

void JitArm11::AnalyzePrefetches()
{
  if (m_round_end == NO_LOOP)
    return;

  // Registers that only move by constants have a step. All others that the loop writes don't, until
  // it has written them.
  Steps steps;
  steps.fill(0);
  u32 instructions = 0;
  for (u32 i = 0; i <= m_round_end; ++i)
  {
    const PPCAnalyst::CodeOp& op = m_code_buffer[i];
    const OpInfo& info = m_op_info[i];
    if (op.skip)
      continue;
    ++instructions;
    for (u64 rest = info.effects.out.regs & LIVE_GPRS; rest != 0; rest &= rest - 1)
    {
      const u32 guest = static_cast<u32>(std::countr_zero(rest));
      if (!IsBaseUpdate(op.inst, guest) || info.conditional)
        steps[guest] = std::nullopt;
      else if (steps[guest])
        *steps[guest] += BaseUpdateOffset(op.inst);
    }
  }

  // The loads that are the first to get to new lines.
  struct Prefetch
  {
    u32 index;
    u16 region;
    s32 offset;
    s32 step;
  };
  std::array<Prefetch, MAX_PREFETCHES> prefetches;
  u32 count = 0;
  for (u32 i = 0; i <= m_round_end; ++i)
  {
    const PPCAnalyst::CodeOp& op = m_code_buffer[i];
    const OpInfo& info = m_op_info[i];
    if (op.skip)
      continue;

    const std::optional<s32> step = info.base_region != 0 ? steps[op.inst.RA] : std::nullopt;
    if (step && std::abs(*step) >= MIN_STEP && std::abs(*step) <= MAX_DISTANCE &&
        IsRamArea(info.target) && !IsBaseStore(op.inst) && !info.conditional)
    {
      // Small steps get to each line, so the access that's furthest ahead is enough. (The offsets
      // are from the register's value there, which may have moved in between, but not much.)
      const s32 offset = AccessOffset(op.inst);
      const bool every_line = std::abs(*step) <= static_cast<s32>(CACHE_LINE_SIZE);
      Prefetch* const end = prefetches.data() + count;
      Prefetch* const same = std::find_if(prefetches.data(), end, [&](const Prefetch& other) {
        return other.region == info.base_region &&
               (every_line || std::abs(other.offset - offset) < static_cast<s32>(CACHE_LINE_SIZE));
      });
      if (same != end)
      {
        if (every_line && (*step > 0 ? offset > same->offset : offset < same->offset))
          *same = {i, info.base_region, offset, *step};
      }
      else if (count < prefetches.size())
      {
        prefetches[count++] = {i, info.base_region, offset, *step};
      }
    }

    const std::optional<s32> result =
        info.conditional ? std::nullopt : GetResultStep(op.inst, info.effects, steps);
    for (u64 rest = info.effects.out.regs & LIVE_GPRS; rest != 0; rest &= rest - 1)
    {
      const u32 guest = static_cast<u32>(std::countr_zero(rest));
      if (!IsBaseUpdate(op.inst, guest))
        steps[guest] = result;
    }
  }

  const s32 rounds = static_cast<s32>((INSTRUCTIONS_AHEAD + instructions - 1) / instructions);
  for (u32 n = 0; n < count; ++n)
  {
    const s32 step = prefetches[n].step;
    const s32 distance =
        std::clamp(std::abs(step) * rounds, static_cast<s32>(CACHE_LINE_SIZE), MAX_DISTANCE);
    m_op_info[prefetches[n].index].prefetch = static_cast<s16>(step < 0 ? -distance : distance);
  }
}

// After an access to this host address.
void JitArm11::EmitPrefetch(Reg base, s32 offset)
{
  const s32 ahead = offset + m_info->prefetch;
  if (m_info->prefetch != 0 && std::abs(ahead) < 4096)
    PLD(base, ahead);
}
