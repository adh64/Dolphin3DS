// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Blocks that loop to their start. Every round begins with the same guest registers in the same
// home registers, so between two rounds, nothing has to go through PowerPCState.
//
// Most loops go through memory, with pointers that move a bit in each round. Often the loop needs
// nothing but the host addresses of those. Then that's what their home registers have, even if
// each round gets there by adding other registers.

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <numeric>
#include <utility>
#include <vector>

#include "Common/Assert.h"
#include "Common/CommonTypes.h"
#include "Common/SmallVector.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/JitArm11/JitArm11Offsets.h"
#include "Core/PowerPC/PPCAnalyst.h"
#include "Core/PowerPC/PowerPC.h"

using namespace Arm11Gen;
using namespace JitArm11Offsets;

// Follows the values of the GPRs through a usual round, from where they're computed to what needs
// them: loads and stores that go to where they point, or anything else, which needs the value
// itself.
JitArm11::LoopNeeds JitArm11::FindLoopNeeds() const
{
  struct Value
  {
    // It's the sum of these (indices of others, or -1) and a constant.
    s16 a = -1;
    s16 b = -1;
    bool is_needed = false;   // itself
    bool is_pointer = false;  // for loads and stores
    Target area = Target::Anywhere;
  };
  // The first ones are what the GPRs have when a round starts.
  std::vector<Value> values(32);
  std::array<s16, 32> current;
  std::iota(current.begin(), current.end(), s16{0});

  bool changed = false;
  const auto need = [&](s16 index) {
    if (index < 0 || values[index].is_needed)
      return;
    values[index].is_needed = true;
    changed = true;
  };
  const auto need_pointer = [&](s16 index, Target area) {
    if (index < 0)
      return;
    Value& value = values[index];
    if (value.is_pointer && value.area != area)
      return need(index);
    changed |= !value.is_pointer;
    value.is_pointer = true;
    value.area = area;
  };

  for (u32 i = 0; i <= m_round_end; ++i)
  {
    const PPCAnalyst::CodeOp& op = m_code_buffer[i];
    const OpInfo& info = m_op_info[i];
    if (op.skip)
      continue;
    const UGeckoInstruction inst = op.inst;
    u32 read = static_cast<u32>((info.effects.in.regs | info.kept) & LIVE_GPRS);
    u32 written = static_cast<u32>(info.effects.out.regs & LIVE_GPRS);
    const auto set = [&](u32 guest, const Value& value) {
      written &= ~(1U << guest);
      current[guest] = static_cast<s16>(values.size());
      values.push_back(value);
    };
    if (info.conditional)
    {
      // Such instructions work with values.
    }
    else if (IsBaseAccess(inst))
    {
      const Target area = IsSteady(inst.RA) ? Target::MEM1 : info.target;
      if (info.base_region != 0 && IsRamArea(area))
      {
        need_pointer(current[inst.RA], area);
        if (!ReadsBaseValue(inst))
          read &= ~(1U << inst.RA);
      }
      if (IsBaseUpdate(inst, inst.RA))
        written &= ~(1U << inst.RA);
    }
    else if (IsIndexedAccess(inst))
    {
      if (CanUseFastMemory() && CanTrap(info.target) && !IsIndexedUpdate(inst))
      {
        // One of the registers has to have a host address then, and the other one a value.
        read &= ~(1U << inst.RB) & ~(inst.RA != 0 ? 1U << inst.RA : 0U);
        if (IsIndexedIntegerStore(inst))
          read |= 1U << inst.RS;
        values.push_back({.a = inst.RA != 0 ? current[inst.RA] : s16{-1},
                          .b = current[inst.RB],
                          .is_pointer = true,
                          .area = info.target});
      }
    }
    else if (IsCopyOrSum(inst))
    {
      read = 0;
      if (inst.OPCD == 14 && inst.RD == inst.RA)
        written = 0;
      else if (inst.OPCD == 14)
        set(inst.RD, {.a = current[inst.RA]});
      else if (inst.SUBOP10 == 266)
        set(inst.RD, {.a = current[inst.RA], .b = current[inst.RB]});
      else
        set(inst.RA, {.a = current[inst.RS]});
    }

    for (u32 rest = read; rest != 0; rest &= rest - 1)
      need(current[std::countr_zero(rest)]);
    while (written != 0)
      set(static_cast<u32>(std::countr_zero(written)), {.is_needed = true});
  }

  // What a value is needed for goes for what it's made from, too, and for what it is at the end of
  // the round before.
  const auto is_carried = [this](u32 guest) { return m_first_read.guests[guest] <= m_round_end; };
  changed = true;
  while (changed)
  {
    changed = false;
    const Value* undecided = nullptr;
    for (size_t i = values.size(); i-- > 0;)
    {
      const Value value = values[i];
      const s16 before = i < 32 && is_carried(static_cast<u32>(i)) ? current[i] : s16{-1};
      if (value.is_needed)
      {
        need(before);
        need(value.a);
        need(value.b);
      }
      if (!value.is_pointer)
        continue;
      need_pointer(before, value.area);
      if (value.a < 0 || value.b < 0)
      {
        need_pointer(std::max(value.a, value.b), value.area);
      }
      else if (!value.is_needed)
      {
        // One is the pointer, the other one says how much further on that goes.
        const Value& a = values[value.a];
        const Value& b = values[value.b];
        const bool a_is_pointer = a.is_pointer && !a.is_needed;
        const bool b_is_pointer = b.is_pointer && !b.is_needed;
        if (a_is_pointer)
          need(value.b);
        else if (b_is_pointer)
          need(value.a);
        else if (a.is_needed != b.is_needed)
          need_pointer(a.is_needed ? value.b : value.a, value.area);
        else if (!a.is_needed)
          undecided = &values[i];
      }
    }
    // Mostly it's rA.
    if (!changed && undecided)
      need_pointer(undecided->a, undecided->area);
  }

  LoopNeeds needs;
  for (u32 guest = 0; guest < 32; ++guest)
  {
    const Value& value = values[guest];
    if (!is_carried(guest) || !value.is_pointer || value.is_needed)
      continue;
    needs.pointers |= 1U << guest;
    needs.areas[guest] = value.area;
  }
  return needs;
}

// Before the first round: the registers the loop uses most get loaded, as values or as host
// addresses. Base registers that are needed as both may get a second register for the latter.
// Every round ends with these in the same places (EmitLoopBack). If accesses can't find out
// themselves whether a base register's address is right, that's checked here, unless the loop
// changes the register by more than constants.
void JitArm11::EmitLoopEntry()
{
  if (m_loop_end == NO_LOOP)
    return;

  std::array<u16, GUEST_COUNT> uses{};
  struct LoopBase
  {
    u32 accesses = 0;
    u32 first_access = 0;
    Target area = Target::MEM1;
    bool aligned = false;  // some accesses need that
  };
  std::array<LoopBase, 32> loop_bases{};
  u64 written = 0;
  u64 no_base = 0;
  u32 odd_moves = 0;  // guests that move by something else than multiples of 4
  u32 pipe_writes = 0;
  u32 gqrs_written = 0;
  for (u32 i = 0; i <= m_loop_end; ++i)
  {
    if (m_op_info[i].hooked)
      return;  // m_loop_entry stays unset: the branches back are normal exits
  }
  const LoopNeeds needs = m_is_lazy ? FindLoopNeeds() : LoopNeeds{};
  const auto is_pointer = [&needs](u32 guest) {
    return guest < 32 && ((needs.pointers >> guest) & 1) != 0;
  };
  for (u32 i = 0; i <= m_loop_end; ++i)
  {
    const PPCAnalyst::CodeOp& op = m_code_buffer[i];
    const OpInfo& info = m_op_info[i];
    if (op.skip)
      continue;
    const bool is_usual = i <= m_round_end;
    for (u64 rest = is_usual ? info.effects.in.regs & LIVE_GUESTS : 0; rest != 0; rest &= rest - 1)
      ++uses[std::countr_zero(rest)];
    for (u64 rest = is_usual ? info.effects.out.regs & LIVE_GUESTS : 0; rest != 0; rest &= rest - 1)
      ++uses[std::countr_zero(rest)];
    written |= info.effects.out.regs & LIVE_GUESTS;
    gqrs_written |= WrittenGQRs(op.inst);
    for (u64 rest = info.effects.out.regs & LIVE_GPRS; rest != 0; rest &= rest - 1)
    {
      const u32 guest = static_cast<u32>(std::countr_zero(rest));
      if (!IsBaseUpdate(op.inst, guest))
        no_base |= LiveGuest(guest);
      else if ((BaseUpdateOffset(op.inst) & 3) != 0)
        odd_moves |= 1U << guest;
    }
    if (info.target == Target::GatherPipe && is_usual)
      ++pipe_writes;
    if (info.base_region != 0)
    {
      const u32 ra = op.inst.RA;
      LoopBase& base = loop_bases[ra];
      if (base.first_access == 0)
        base.first_access = op.address;
      base.accesses += is_usual ? 1 : 0;
      base.area = IsSteady(ra) ? Target::MEM1 : info.target;
      base.aligned |= m_base_regions[info.base_region].aligned;
      if (!IsRamArea(base.area))
        no_base |= LiveGuest(ra);
      if (info.base_again && is_usual && !is_pointer(ra))
        --uses[ra];  // served by the base cache
    }
  }

  for (u32 i = 0; i <= m_loop_end; ++i)
  {
    const PPCAnalyst::CodeOp& op = m_code_buffer[i];
    if (m_op_info[i].target == Target::GatherPipe && (written & LiveGuest(op.inst.RA)) == 0 &&
        !IsConstant(op.inst.RA))
    {
      EmitGatherPipeGuard(op.inst, op.address);
    }
    if (const int gqr = op.skip ? -1 : UsedGQR(op.inst);
        gqr >= 0 && ((gqrs_written >> gqr) & 1) == 0)
      PrepareGQR(static_cast<u32>(gqr), op.address);
  }

  LockCacheRegs();
  for (u32 guest = 1; guest < 32; ++guest)
  {
    const LoopBase& base = loop_bases[guest];
    if (base.first_access == 0 || (no_base & LiveGuest(guest)) != 0 || IsConstant(guest))
      continue;
    const bool aligned = base.aligned && ((odd_moves >> guest) & 1) == 0;
    if (!CanTrap(base.area) && GetFacts(guest).area != base.area)
      EmitFactsCheck(guest, base.area, aligned, base.first_access);
  }

  // Values that come into a round from the previous one (or from before the loop): the one that's
  // used most, or 0 if all have a home register.
  const auto find_most_used = [&](u64 guests) {
    u32 best = GUEST_COUNT;
    for (u32 guest = 0; guest < GUEST_COUNT; ++guest)
    {
      if ((guests & LiveGuest(guest)) != 0 && m_first_read.guests[guest] <= m_round_end &&
          m_regs.host[guest] < 0 && uses[guest] != 0 &&
          (best == GUEST_COUNT || uses[guest] > uses[best]))
      {
        best = guest;
      }
    }
    return best;
  };
  const auto load = [&](u32 guest, u32 index) {
    u32 offset = 0;
    if (is_pointer(guest))
    {
      const Target area = needs.areas[guest];
      offset = EmitBaseLookup(HOME_REGS[index], guest, area) - GetRamArea(area).host_offset;
    }
    else
    {
      LDR(HOME_REGS[index], PPC_REG, GuestOffset(guest));
    }
    AttachGuest(guest, index, offset);
  };
  for (u32 k = 0; k < CACHE_SIZE; ++k)
  {
    if (m_guests_in[k] != 0)
      continue;
    const u32 guest = find_most_used(LIVE_GUESTS);
    if (guest == GUEST_COUNT)
      break;
    load(guest, k);
  }

  // r12 and lr are for what saves most instructions in each round.
  for (u32 k = 0; k < m_bases.size() && CanUseFastMemory(); ++k)
  {
    if (!IsBaseRegFree(k))
      continue;
    // Without a register for the gather pipe's pointer, every write has to load and to store it.
    const u32 pipe_gain = pipe_writes * 2;
    // Without the host address, every access has to get it from the value.
    u32 best = 0;
    for (u32 guest = 1; guest < 32; ++guest)
    {
      if ((no_base & LiveGuest(guest)) == 0 && !IsConstant(guest) && !is_pointer(guest) &&
          loop_bases[guest].accesses > loop_bases[best].accesses)
      {
        best = guest;
      }
    }
    const u32 base_gain = loop_bases[best].accesses;
    // What isn't in a register at all has to be loaded, and stored if it changes.
    const auto get_gain = [&](u32 guest) {
      return guest == GUEST_COUNT ?
                 0 :
                 1U + (is_pointer(guest) ? 1 : 0) + ((written & LiveGuest(guest)) != 0 ? 1 : 0);
    };
    const u32 pointer = find_most_used(needs.pointers);
    const u32 value = m_is_lazy ? find_most_used(LIVE_GUESTS & ~u64{needs.pointers}) : GUEST_COUNT;
    const u32 other = get_gain(pointer) >= get_gain(value) ? pointer : value;
    const u32 other_gain = get_gain(other);
    if (pipe_gain != 0 && pipe_gain >= std::max(base_gain, other_gain))
    {
      pipe_writes = 0;
      m_regs.pipe_base = static_cast<s8>(k);
      LDR(BASE_REGS[k], PPC_REG, PPCSTATE_OFF(gather_pipe_ptr));
      m_bases[k] = {.guest = GATHER_PIPE_BASE, .pinned = true};
    }
    else if (other_gain != 0 && other_gain >= base_gain)
    {
      load(other, CACHE_SIZE + k);
    }
    else if (base_gain != 0)
    {
      no_base |= LiveGuest(best);
      const Target area = loop_bases[best].area;
      const u32 offset = EmitBaseLookup(BASE_REGS[k], best, area);
      m_bases[k] = {static_cast<s8>(best), true /* pinned */, area, offset};
      if (m_is_lazy && m_regs.host[best] < 0)
        AttachGuest(best, CACHE_SIZE + k, offset - GetRamArea(area).host_offset);
    }
  }

  // From the second round on, PowerPCState may be behind for everything the loop writes.
  m_regs.dirty = m_regs.loaded & written;
  m_regs.pipe_dirty = m_regs.pipe_base >= 0;
  EmitLoopEntryFPRs();
  m_loop_regs = m_regs;
  m_loop_bases = m_bases;
  m_in_loop = true;
  // If the block gets destroyed while the loop runs, the code goes on through the entry's
  // redirection or stays clear of it.
  constexpr ptrdiff_t REDIRECTED = REDIRECT_WORDS * sizeof(u32);
  while (GetCodePtr() != js.curBlock->checked_entry &&
         GetCodePtr() - js.curBlock->checked_entry < REDIRECTED)
  {
    Write32(NOP_INSTRUCTION);
  }
  m_loop_entry = MarkReturnPoint();
}

// Whether that's where each round starts with the guest register's host address.
bool JitArm11::IsLoopHome(u32 guest, int home) const
{
  if (!m_in_loop)
    return false;
  if (const int index = home - static_cast<int>(CACHE_SIZE); index >= 0 && m_bases[index].pinned)
    return m_bases[index].guest == static_cast<s8>(guest);
  return m_loop_regs.host[guest] == home && IsHostForm(m_loop_regs.offset[guest]);
}

// For such a home register: how much further on it has to be when the next round starts, because of
// the constants that move the guest register until then. 0 if something else changes that, or if
// the accesses until then may not reach that far back.
s32 JitArm11::GetDistanceToNextRound(u32 guest, int home) const
{
  constexpr s32 MAX_DISTANCE = 128;
  if (!m_is_lazy || !IsLoopHome(guest, home) || m_op_index > m_round_end)
    return 0;
  // The guest register's value is so much further on than what the home register has.
  const auto get_offset = [&](const RegState& regs, const std::array<HostBase, 2>& bases) {
    const int index = home - static_cast<int>(CACHE_SIZE);
    if (index >= 0 && bases[index].guest == static_cast<s8>(guest))
      return bases[index].offset - GetRamArea(bases[index].area).host_offset;
    return regs.offset[guest];
  };
  u32 distance = get_offset(m_regs, m_bases) - get_offset(m_loop_regs, m_loop_bases);
  for (u32 i = m_op_index; i <= m_round_end; ++i)
  {
    const UGeckoInstruction inst = m_code_buffer[i].inst;
    if (m_code_buffer[i].skip || (m_op_info[i].effects.out.regs & LiveGuest(guest)) == 0)
      continue;
    if (m_op_info[i].conditional)
      return 0;
    if (IsBaseUpdate(inst, guest))
      distance += static_cast<u32>(BaseUpdateOffset(inst));
    else if (inst.OPCD != 31 || !IsCopyOrSum(inst) || (inst.RA == guest) == (inst.RB == guest))
      return 0;
  }
  const s32 result = static_cast<s32>(distance);
  return std::abs(result) <= MAX_DISTANCE ? result : 0;
}

// What the loop entry has in the home registers goes back there: values, and the host addresses of
// guest registers that have only moved by constants since then. Uses R0.
void JitArm11::EmitLoopBackMoves()
{
  // A register's content there: the guest register's value plus an offset.
  struct Content
  {
    s8 guest = -1;
    u32 offset = 0;
  };
  std::array<Content, HOME_REGS.size()> contents;
  for (u64 rest = m_loop_regs.loaded; rest != 0; rest &= rest - 1)
  {
    const u32 guest = static_cast<u32>(std::countr_zero(rest));
    contents[m_loop_regs.host[guest]] = {static_cast<s8>(guest), 0U - m_loop_regs.offset[guest]};
  }
  for (u32 k = 0; k < m_loop_bases.size(); ++k)
  {
    const HostBase& base = m_loop_bases[k];
    if (base.guest >= 0 && base.guest != GATHER_PIPE_BASE)
      contents[CACHE_SIZE + k] = {base.guest, GetRamArea(base.area).host_offset - base.offset};
  }

  struct Move
  {
    s8 to;
    s8 from;  // -1: R0
    u32 offset;
  };
  Common::SmallVector<Move, HOME_REGS.size()> moves;
  u32 to_load = 0;
  for (u32 index = 0; index < contents.size(); ++index)
  {
    const Content& content = contents[index];
    if (content.guest < 0)
      continue;
    // Both the value and the host address are of use, unless PowerPCState has the value.
    Move best{static_cast<s8>(index), -1, 0};
    u32 best_cost = NEVER;
    const auto consider = [&](int from, u32 offset) {
      const u32 cost = offset != 0                     ? (IsAddImmediate(offset) ? 2 : 4) :
                       from != static_cast<int>(index) ? 1 :
                                                         0;
      if (cost >= best_cost)
        return;
      best.from = static_cast<s8>(from);
      best.offset = offset;
      best_cost = cost;
    };
    if (const int home = m_regs.host[content.guest]; home >= 0)
      consider(home, m_regs.offset[content.guest] + content.offset);
    if (const int k = FindBase(static_cast<u32>(content.guest));
        k >= 0 && IsRamArea(m_bases[k].area))
    {
      consider(static_cast<int>(CACHE_SIZE) + k,
               m_bases[k].offset - GetRamArea(m_bases[k].area).host_offset + content.offset);
    }
    if (best.from < 0)
      to_load |= 1U << index;
    else if (best_cost != 0)
      moves.push_back(best);
  }

  while (!moves.empty())
  {
    // A register only changes once no other move needs what it has.
    auto next = std::find_if(moves.begin(), moves.end(), [&moves](const Move& move) {
      return std::none_of(moves.begin(), moves.end(), [&move](const Move& other) {
        return &other != &move && other.from == move.to;
      });
    });
    if (next == moves.end())
    {
      // They go around in a circle: one of the registers gets free this way.
      next = moves.begin();
      const s8 overwritten = next->to;
      MOV(R0, Op(HOME_REGS[overwritten]));
      for (Move& move : moves)
      {
        if (move.from == overwritten)
          move.from = -1;
      }
    }
    ADDI2R(HOME_REGS[next->to], next->from < 0 ? R0 : HOME_REGS[next->from], next->offset);
    *next = moves[moves.size() - 1];
    moves.pop_back();
  }

  for (u32 rest = to_load; rest != 0; rest &= rest - 1)
  {
    const u32 index = static_cast<u32>(std::countr_zero(rest));
    const u32 guest = static_cast<u32>(contents[index].guest);
    const u32 offset = contents[index].offset;
    if (IsConstant(guest))
    {
      MOVI2R(HOME_REGS[index], ConstantValue(guest) + offset);
      continue;
    }
    if (IsSteady(guest) && guest != 1 && offset == GetRamArea(Target::MEM1).host_offset)
    {
      LDR(HOME_REGS[index], PPC_REG, CTX_OFF(steady_hosts) + SteadyIndex(guest) * 4);
      continue;
    }
    LDR(HOME_REGS[index], PPC_REG, GuestOffset(guest));
    ADDI2R(HOME_REGS[index], HOME_REGS[index], offset);
  }
}

// The branch back to the loop entry, from the state at this point of the main path.
void JitArm11::EmitLoopBack(u32 cycles, const LiveSet& live)
{
  const RegState& entry = m_loop_regs;
  if (!CanLoopBackFPRs(live))
  {
    EmitExit(m_regs, js.blockStart, cycles, live);
    return;
  }

  if (m_regs.pipe_unchecked != 0)
    EmitGatherPipeCheck();
  const bool moves_pipe = m_regs.pipe_base != entry.pipe_base;
  if (moves_pipe && m_regs.pipe_dirty)
    STR(BASE_REGS[m_regs.pipe_base], PPC_REG, PPCSTATE_OFF(gather_pipe_ptr));

  // What has no place in a register at the loop entry goes to PowerPCState.
  EmitGuestStores(m_regs, m_regs.dirty & live.regs & ~entry.loaded);

  EmitLoopBackMoves();
  if (moves_pipe && entry.pipe_base >= 0)
    LDR(BASE_REGS[entry.pipe_base], PPC_REG, PPCSTATE_OFF(gather_pipe_ptr));
  EmitLoopBackFPRs(live);
  EmitSubtractCycles(cycles);
  // Goes around while the timing slice lasts, even if the block was destroyed in the meantime: its
  // code stays until the next block is compiled.
  B(m_loop_entry, CC_GT);
  AddFarCode(B(), [this, regs = m_loop_regs, live, address = js.blockStart] {
    EmitExitStores(regs, live);
    EmitDispatch(address);
  });
}

// --- Loops over the lines of the data cache ---

// The SDK's functions for a range of memory consist of such a loop, and games run them over all
// that they give to the GPU:
//   dcbf 0, rB (or dcbst or dcbi); addi rB, rB, 32; bdnz
// Without an emulated data cache, there's so little to do that C++ takes many lines at once.
bool JitArm11::CompileCacheLoop()
{
  constexpr u32 LAST = 2;
  if (m_is_compatible || !CanUseFastMemory() || m_round_end != LAST || !m_op_info[LAST].loops ||
      bJITOff || bJITLoadStoreOff || bJITIntegerOff || bJITBranchOff)
  {
    return false;
  }
  u32 cycles = 0;
  for (u32 i = 0; i <= LAST; ++i)
  {
    cycles += m_code_buffer[i].opinfo->num_cycles;
    if (m_op_info[i].hooked || m_op_info[i].conditional || m_code_buffer[i].skip)
      return false;
  }

  const UGeckoInstruction first = m_code_buffer[0].inst;
  const UGeckoInstruction second = m_code_buffer[1].inst;
  const UGeckoInstruction last = m_code_buffer[LAST].inst;
  constexpr u32 BDNZ_MASK = BO_DONT_CHECK_CONDITION | BO_DONT_DECREMENT_FLAG | BO_BRANCH_IF_CTR_0;
  const bool is_flush = first.SUBOP10 == 86;
  const bool is_known =
      is_flush || first.SUBOP10 == 54 || (first.SUBOP10 == 470 && IsSupervisorMode());
  if (first.OPCD != 31 || !is_known || first.RA != 0 || first.RB == 0 || second.OPCD != 14 ||
      second.RA != first.RB || second.RD != first.RB || second.SIMM_16 != GUEST_LINE_SIZE ||
      last.OPCD != 16 || (last.BO & BDNZ_MASK) != BO_DONT_CHECK_CONDITION)
  {
    return false;
  }

  LDR(R0, PPC_REG, CTX_OFF(jit));
  MOV(R1, Operand2::Imm(first.RB));
  MOV(R2, Operand2::Imm(cycles));
  MOV(R3, Operand2::Imm(is_flush ? 1 : 0));
  SETEND(false);
  STR(DOWNCOUNT_REG, PPC_REG, PPCSTATE_OFF(downcount));
  QuickCall(reinterpret_cast<const void*>(&JitArm11::RunCacheLoop));
  LDR(DOWNCOUNT_REG, PPC_REG, PPCSTATE_OFF(downcount));
  SETEND(true);
  CMP(R0, Operand2::Imm(0));
  AddFarCode(B(CC_NE), [this] { EmitExit(m_regs, js.blockStart, 0, LIVE_ALL); });
  EmitExit(m_regs, m_code_buffer[LAST].address + 4, 0, LIVE_ALL);
  return true;
}

// Returns CTR: how many rounds are left.
u32 JitArm11::RunCacheLoop(JitArm11* jit, u32 guest, u32 cycles, bool is_flush)
{
  PowerPC::PowerPCState& state = jit->m_ppc_state;
  const u32 address = state.gpr[guest];
  const u32 counter = CTR(state);
  // All rounds that start in this time slice. (If the counter is 0, there are 2^32 of them.)
  const u32 slice = static_cast<u32>(std::max(state.downcount, 1));
  const u32 rounds = std::min(counter - 1, (slice - 1) / cycles) + 1;
  if (is_flush)
    jit->FlushLines(address, rounds);
  state.gpr[guest] = address + rounds * GUEST_LINE_SIZE;
  CTR(state) = counter - rounds;
  state.downcount -= static_cast<int>(rounds * cycles);
  return counter - rounds;
}
