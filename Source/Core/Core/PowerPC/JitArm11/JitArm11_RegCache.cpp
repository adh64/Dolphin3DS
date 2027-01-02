// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Where JitArm11 keeps guest registers while a block runs: values in r6-r11 (the register cache),
// host addresses of base registers in r12 and lr (the base cache), and what's known about the
// addresses in them. Values go to r12 and lr, too, if they're needed sooner than what's there.
//
// Most of what compilers add to pointers costs nothing here: it's only noted how far a guest
// register is from what its home register has, and the offsets of loads and stores do the rest. A
// host address is just the value with a larger offset, so each can stand in for the other.

#include <algorithm>
#include <array>
#include <bit>
#include <utility>

#include "Common/Assert.h"
#include "Common/CommonTypes.h"
#include "Common/Swap.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/JitArm11/JitArm11Offsets.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PPCAnalyst.h"
#include "Core/PowerPC/PowerPC.h"

using namespace Arm11Gen;
using namespace JitArm11Offsets;

namespace
{
// How many times a program may point one of the steady guest registers away from MEM1 before the
// JIT gives up on that one.
constexpr u32 MAX_STEADY_LOSSES = 4;

// Farther than programs go within an object in one step.
constexpr u32 MAX_OBJECT_OFFSET = 0x8000;

// How many instructions ahead the uses of a host address are looked for.
constexpr u32 MAX_BASE_DISTANCE = 64;

// How far the offsets of ARM's loads and stores reach, for what an instruction accesses.
s32 GetReach(UGeckoInstruction inst)
{
  if (inst.OPCD >= 48)
    return 1020;                                             // the VFP's
  return inst.OPCD >= 40 && inst.OPCD <= 45 ? 0xFF : 0xFFF;  // halfwords, or anything else
}
}  // namespace

// --- The register cache ---

void JitArm11::InitRegCache()
{
  m_regs = RegState{};
  m_guests_in.fill(0);
  m_last_use.fill(0);
  m_is_lazy = !m_is_compatible;
  m_cache_locked = 0;
  m_values_in_use = 0;
  m_dest = {};
  m_op_index = 0;
  m_info = m_op_info.data();
  m_resume = {js.blockStart, 0};
  m_next_read = m_first_read;
  m_steady_written = 0;
  m_bases = {};
  m_compares = {};
  m_compare_flags_valid = false;
  m_carry_in_flags = false;
  m_stored_constant_end = nullptr;
  MarkReturnPoint();
  m_in_loop = false;
  m_loop_entry = nullptr;
  InitFPRCache();
}

void JitArm11::BeginOp(u32 index)
{
  m_op_index = index;
  m_info = &m_op_info[index];
  m_regs.call = m_info->call;
  m_cache_locked = 0;
  m_values_in_use = 0;
  m_dest = {};
  m_fpr_cache_locked = 0;

  const u64 guests = (m_info->effects.in | m_info->effects.out).regs & LIVE_GUESTS;
  if (m_info->guest_count <= m_info->guests.size())
  {
    for (u32 n = 0; n < m_info->guest_count; ++n)
      m_next_read.guests[m_info->guests[n]] = m_info->next_read[n];
  }
  else
  {
    // An instruction with many registers (lmw and the like): look for the next use of each.
    const u32 end = std::min<u32>(index + 40, code_block.m_num_instructions);
    for (u64 rest = guests; rest != 0; rest &= rest - 1)
    {
      const u32 guest = static_cast<u32>(std::countr_zero(rest));
      u16 next = NEVER;
      for (u32 i = index + 1; i < end; ++i)
      {
        const Effects& later = m_op_info[i].effects;
        if ((later.in.regs & LiveGuest(guest)) != 0)
          next = static_cast<u16>(i);
        if (((later.in.regs | later.out.regs) & LiveGuest(guest)) != 0)
          break;
      }
      m_next_read.guests[guest] = next;
    }
  }

  // The registers this instruction uses don't make room for each other.
  for (u32 k = 0; k < HOME_REGS.size(); ++k)
  {
    if ((m_guests_in[k] & guests) == 0)
      continue;
    m_cache_locked |= 1U << k;
    m_last_use[k] = index;
  }
  for (u32 n = 0; n < m_info->fpr_count; ++n)
  {
    const u32 fpr = m_info->fprs[n];
    m_next_read.fprs[fpr] = m_info->fpr_next_read[n];
    if (m_regs.fpr_host[fpr] >= 0)
      LockFPR(fpr);
  }

  if (m_in_loop && index > m_loop_end)
  {
    m_in_loop = false;
    for (HostBase& base : m_bases)
      base.pinned = false;
  }
}

u16 JitArm11::GetDistance(u32 guest, u16 next_read) const
{
  if (!m_in_loop || next_read == NEVER || next_read <= m_round_end || m_op_index > m_round_end)
    return next_read;
  const u32 round = m_round_end + 1;
  const u16 first_read = m_first_read.guests[guest];
  return static_cast<u16>(first_read < round ? round + first_read : 2 * round + next_read);
}

// Whatever is read furthest from here makes room for others. Among those that the block doesn't
// read again, the ones that needn't be stored go first.
u32 JitArm11::GetHomeRank(u32 index) const
{
  u32 rank = NEVER + 2;
  if (index >= CACHE_SIZE && m_bases[index - CACHE_SIZE].guest >= 0)
  {
    const HostBase& base = m_bases[index - CACHE_SIZE];
    const bool is_pipe = base.guest == GATHER_PIPE_BASE;
    const u16 next = base.pinned ? 0 : NextUseOfBaseReg(index - CACHE_SIZE, true);
    if (base.pinned || (is_pipe && next != NEVER))
      return 0;
    rank = next != NEVER ? next : is_pipe && m_regs.pipe_dirty ? NEVER : NEVER + 1;
  }
  for (u64 rest = m_guests_in[index]; rest != 0; rest &= rest - 1)
  {
    const u32 guest = static_cast<u32>(std::countr_zero(rest));
    const u64 bit = LiveGuest(guest);
    u16 next = NextRead(guest);
    if (IsHostForm(m_regs.offset[guest]))
      next = std::min(next, NextBaseUse(guest));
    if (next != NEVER)
      rank = std::min<u32>(rank, GetDistance(guest, next));
    else
      rank =
          std::min<u32>(rank, (m_regs.dirty & bit) != 0 && IsNeeded({bit, 0}) ? NEVER : NEVER + 1);
  }
  return rank;
}

// Whether the current instruction is the last one that needs something the home register has, and
// has read that once it writes its result.
bool JitArm11::IsLastUse(u32 index, u32 result) const
{
  const u64 needed = m_info->live_after.regs | m_info->live_exit.regs;
  if (!m_is_lazy || m_info->conditional ||
      (m_guests_in[index] & needed & ~LiveGuest(result)) != 0 ||
      (m_info->effects.out.regs & LIVE_GUESTS) != LiveGuest(result))
  {
    return false;
  }
  switch (js.op->opinfo->type)
  {
  case OpType::Store:
  case OpType::StoreFP:
  case OpType::StorePS:
    return false;  // these may change rA first
  default:
    break;
  }
  if (index < CACHE_SIZE)
    return true;
  const HostBase& base = m_bases[index - CACHE_SIZE];
  return !base.pinned && base.guest != GATHER_PIPE_BASE &&
         (base.guest < 0 || base.guest == static_cast<s8>(result) ||
          NextUseOfBaseReg(index - CACHE_SIZE, true) == NEVER);
}

// Finds a home register for the guest register, if it's worth one. What the register had goes back
// to PowerPCState. (For the choice between free ones, see AllocateFPReg.)
int JitArm11::AllocateHome(u32 guest, u16 next_use, bool is_result, bool is_address)
{
  if (next_use == NEVER)
    return -1;
  const auto get_fit = [this, guest](u32 k) {
    if (guest >= 32 || (k & 1) != (guest & 1))
      return 0;
    const u64 neighbors = m_guests_in[k ^ 1];
    return (neighbors & LiveGuest(guest ^ 1)) != 0 ? 2 : neighbors == 0 ? 1 : 0;
  };
  constexpr u32 FREE = NEVER + 2;  // (see GetHomeRank)
  const auto get_rank = [&](u32 k) {
    if (((m_cache_locked | m_values_in_use) >> k) & 1)
      return is_result && IsLastUse(k, guest) ? FREE : 0;
    return GetHomeRank(k);
  };
  const u32 distance = GetDistance(guest, next_use);
  int best = -1;
  u32 best_rank = distance;
  const auto is_better = [&](u32 k) {
    const int fit = get_fit(k);
    const int best_fit = get_fit(static_cast<u32>(best));
    return fit > best_fit || (fit == best_fit && m_last_use[k] < m_last_use[best]);
  };
  for (u32 k = 0; k < CACHE_SIZE; ++k)
  {
    const u32 rank = get_rank(k);
    if (rank > best_rank || (best >= 0 && rank == best_rank && is_better(k)))
    {
      best = static_cast<int>(k);
      best_rank = rank;
    }
  }
  // Calls don't keep r12 and lr, and host addresses may need them.
  for (u32 k = CACHE_SIZE; k < HOME_REGS.size() && m_is_lazy; ++k)
  {
    if (best_rank >= NEVER && !is_address)
      break;
    const u32 rank = get_rank(k);
    if (rank > best_rank || (rank == FREE && best < static_cast<int>(CACHE_SIZE)))
    {
      best = static_cast<int>(k);
      best_rank = rank;
    }
  }
  if (best < 0)
    return -1;
  // In a loop, a register that has to be back in its place at the end is best put there now.
  if (m_in_loop && m_loop_regs.host[guest] >= 0)
  {
    const u32 home = static_cast<u32>(m_loop_regs.host[guest]);
    if ((home < CACHE_SIZE || m_is_lazy) && get_rank(home) > distance)
      best = static_cast<int>(home);
  }

  const u32 index = static_cast<u32>(best);
  m_last_use[index] = m_op_index;
  if (((m_cache_locked | m_values_in_use) >> index) & 1)
    return best;  // (FinishGuest makes room.)
  if (index < CACHE_SIZE)
    EvictGuests(index);
  else
    ReleaseBase(index - CACHE_SIZE);
  m_cache_locked |= 1U << index;
  return best;
}

void JitArm11::EvictGuests(u32 index)
{
  const u64 guests = m_guests_in[index];
  if (guests == 0)
    return;
  const LiveSet needed = m_info->effects.in | m_info->live_after | m_info->live_exit;
  m_regs.dirty &= ~guests | needed.regs;
  FlushGuests(guests & ~m_regs.constant);
  DetachGuests(guests);

  // The host address of one of them is as good as the values.
  for (u32 k = 0; m_is_lazy && k < m_bases.size(); ++k)
  {
    const HostBase& base = m_bases[k];
    if (base.guest < 0 || base.guest == GATHER_PIPE_BASE || !IsRamArea(base.area) ||
        index == CACHE_SIZE + k || (guests & LiveGuest(static_cast<u32>(base.guest))) == 0)
    {
      continue;
    }
    const u32 distance =
        base.offset - GetRamArea(base.area).host_offset - m_regs.offset[base.guest];
    for (u64 rest = guests & needed.regs & ~m_regs.constant; rest != 0; rest &= rest - 1)
    {
      const u32 guest = static_cast<u32>(std::countr_zero(rest));
      if (const u32 offset = m_regs.offset[guest] + distance; IsLazyOffset(offset))
        AttachGuest(guest, CACHE_SIZE + k, offset);
    }
  }
}

void JitArm11::AttachGuest(u32 guest, u32 index, u32 offset)
{
  DetachGuest(guest);
  m_guests_in[index] |= LiveGuest(guest);
  m_regs.host[guest] = static_cast<s8>(index);
  m_regs.offset[guest] = offset;
  m_regs.loaded |= LiveGuest(guest);
}

void JitArm11::DetachGuest(u32 guest)
{
  if (const s8 index = m_regs.host[guest]; index >= 0)
    m_guests_in[index] &= ~LiveGuest(guest);
  m_regs.host[guest] = -1;
  m_regs.loaded &= ~LiveGuest(guest);
}

void JitArm11::DetachGuests(u64 guests)
{
  for (u64 rest = guests; rest != 0; rest &= rest - 1)
    DetachGuest(static_cast<u32>(std::countr_zero(rest)));
}

bool JitArm11::LoadGuestPair(u32 guest)
{
  constexpr u32 MAX_DISTANCE = 16;
  if (!m_has_pairs || guest >= 32 || m_in_loop || IsConditional() || NextRead(guest) == NEVER)
    return false;
  const u32 other = guest ^ 1;
  if (((m_regs.loaded | m_regs.constant) & LiveGuest(other)) != 0 ||
      NextRead(other) > m_op_index + MAX_DISTANCE)
  {
    return false;
  }
  const auto is_free = [this](u32 k) {
    return (((m_cache_locked | m_values_in_use) >> k) & 1) == 0 && GetHomeRank(k) > NEVER;
  };
  for (u32 k = 0; k < CACHE_SIZE; k += 2)
  {
    if (!is_free(k) || !is_free(k + 1))
      continue;
    EvictGuests(k);
    EvictGuests(k + 1);
    AttachGuest(guest, k + (guest & 1), 0);
    AttachGuest(other, k + (other & 1), 0);
    m_cache_locked |= 1U << (k + (guest & 1));
    LDRD(HOME_REGS[k], PPC_REG, GuestOffset(guest & ~1U));
    return true;
  }
  return false;
}

bool JitArm11::IsLazyOffset(u32 offset) const
{
  if (offset == 0)
    return true;
  if (!m_is_lazy)
    return false;
  // Loads and stores reach this by themselves, and one instruction adds it.
  if (!IsHostForm(offset))
    return IsAddImmediate(offset);
  // The home register has a host address.
  return std::any_of(m_ram_areas.begin(), m_ram_areas.end(), [offset](const RamArea& area) {
    return area.usable && IsPlaceOffset(offset + area.host_offset);
  });
}

void JitArm11::MoveHome(u32 index, u32 amount)
{
  if (amount == 0)
    return;
  ASSERT(!IsConditional());
  ADDI2R(HOME_REGS[index], HOME_REGS[index], amount);
  OnHomeMoved(index, amount);
}

void JitArm11::OnHomeMoved(u32 index, u32 amount)
{
  for (u64 rest = m_guests_in[index]; rest != 0; rest &= rest - 1)
    m_regs.offset[std::countr_zero(rest)] -= amount;
  if (index >= CACHE_SIZE && m_bases[index - CACHE_SIZE].guest >= 0)
    m_bases[index - CACHE_SIZE].offset -= amount;
}

// Whether a home register's content can be replaced as far as the current instruction and the base
// cache are concerned.
bool JitArm11::CanChangeHome(u32 index) const
{
  if (((m_values_in_use >> index) & 1) != 0)
    return false;
  if (index < CACHE_SIZE)
    return true;
  const HostBase& base = m_bases[index - CACHE_SIZE];
  return m_is_lazy && !base.pinned &&
         (base.guest < 0 || NextUseOfBaseReg(index - CACHE_SIZE, true) == NEVER);
}

bool JitArm11::CacheGuest(u32 guest)
{
  const u64 bit = LiveGuest(guest);
  if ((m_regs.loaded & bit) == 0)
  {
    const bool constant = IsConstant(guest);
    if (!constant && LoadGuestPair(guest))
      return true;
    const int index = constant && IsOneInstruction(ConstantValue(guest)) ? -1 : AllocateHome(guest);
    if (index < 0)
      return false;
    ReadGuestOnce(guest, HOME_REGS[index]);
    AttachGuest(guest, static_cast<u32>(index), 0);
    return true;
  }

  const u32 offset = m_regs.offset[guest];
  if (offset == 0)
    return true;
  if (IsConditional())
    return false;
  u32 index = static_cast<u32>(m_regs.host[guest]);
  const u64 others = m_guests_in[index] & ~bit;
  if (!CanChangeHome(index) || IsNeeded({others, 0}))
  {
    const int free_index = AllocateHome(guest);
    if (free_index < 0)
      return false;
    index = static_cast<u32>(free_index);
    ReadGuestOnce(guest, HOME_REGS[index]);
  }
  else
  {
    m_regs.dirty &= ~others;
    DetachGuests(others);
    if (index >= CACHE_SIZE)
      m_bases[index - CACHE_SIZE] = {};
    ADDI2R(HOME_REGS[index], HOME_REGS[index], offset);
  }
  AttachGuest(guest, index, 0);
  return true;
}

Reg JitArm11::ReadGuest(u32 guest, Reg scratch)
{
  CacheGuest(guest);
  return ReadGuestOnce(guest, scratch);
}

Reg JitArm11::ReadGuestOnce(u32 guest, Reg scratch)
{
  if ((m_regs.loaded & LiveGuest(guest)) != 0 && m_regs.offset[guest] == 0)
    m_values_in_use |= 1U << m_regs.host[guest];
  return ReadStateGuest(m_regs, guest, scratch);
}

JitArm11::LazyValue JitArm11::ReadLazyGuest(u32 guest, Reg scratch)
{
  if ((m_regs.loaded & LiveGuest(guest)) == 0 && !CacheGuest(guest))
    return {ReadGuestOnce(guest, scratch), 0};
  m_values_in_use |= 1U << m_regs.host[guest];
  return {HOME_REGS[m_regs.host[guest]], m_regs.offset[guest]};
}

Reg JitArm11::ReadStateGuest(const RegState& regs, u32 guest, Reg scratch)
{
  const u64 bit = LiveGuest(guest);
  const u32 offset = regs.offset[guest];
  // (If PowerPCState has the value, too, that's as fast as one addition.)
  if ((regs.loaded & bit) != 0 && ((regs.dirty & bit) != 0 || IsAddImmediate(offset)))
  {
    const Reg reg = HOME_REGS[regs.host[guest]];
    if (offset == 0)
      return reg;
    ADDI2R(scratch, reg, offset);
  }
  else if ((regs.constant & bit) != 0)
  {
    MOVI2R(scratch, regs.value[guest]);
  }
  else
  {
    LDR(scratch, PPC_REG, GuestOffset(guest));
  }
  return scratch;
}

Operand2 JitArm11::ReadOperand(u32 guest, Reg scratch)
{
  Operand2 op2;
  if (IsConstant(guest) && Operand2::TryImm(ConstantValue(guest), &op2))
    return op2;
  return Op(ReadGuest(guest, scratch));
}

Reg JitArm11::DestGuest(u32 guest, Reg scratch)
{
  if (m_dest.guest != static_cast<s8>(guest))
    PrepareDest(guest);
  return m_dest.index < 0 ? scratch : HOME_REGS[m_dest.index];
}

void JitArm11::PrepareDest(u32 guest, bool is_address)
{
  // The same register again, unless it has something else that's needed after the instruction.
  int index = m_regs.host[guest];
  if (index >= static_cast<int>(CACHE_SIZE))
  {
    const HostBase& base = m_bases[index - static_cast<int>(CACHE_SIZE)];
    if (!m_is_lazy || base.pinned || (base.guest >= 0 && base.guest != static_cast<s8>(guest)))
      index = -1;
  }
  if (index >= 0)
  {
    const u64 others =
        m_guests_in[index] & ~LiveGuest(guest) & (m_info->live_after.regs | m_info->live_exit.regs);
    if (others != 0)
    {
      // In a loop, whatever has its place there keeps it.
      const int to = m_in_loop && m_loop_regs.host[guest] == index ?
                         AllocateHome(static_cast<u32>(std::countr_zero(others))) :
                         -1;
      if (to >= 0)
      {
        MOV(HOME_REGS[to], Op(HOME_REGS[index]));
        for (u64 rest = others; rest != 0; rest &= rest - 1)
        {
          const u32 other = static_cast<u32>(std::countr_zero(rest));
          AttachGuest(other, static_cast<u32>(to), m_regs.offset[other]);
        }
      }
      else
      {
        index = -1;
      }
    }
  }
  if (index < 0)
    index = AllocateHome(guest, NextRead(guest), true /* is_result */, is_address);
  m_dest = {static_cast<s8>(guest), static_cast<s8>(index)};
}

// The guest register has a new value, which isn't anywhere yet.
void JitArm11::MarkWritten(u32 guest)
{
  const u64 bit = LiveGuest(guest);
  DetachGuest(guest);
  m_regs.constant &= ~bit;
  // If nobody reads the value, there's no need to store it.
  if (((m_info->live_after.regs | m_info->live_exit.regs) & bit) != 0)
    m_regs.dirty |= bit;
  else
    m_regs.dirty &= ~bit;
  SetFacts(guest, {});
  if (const int index = SteadyIndex(guest); index >= 0)
    m_steady_written |= 1U << index;
}

void JitArm11::FinishGuest(u32 guest, Reg reg, bool keep_base)
{
  ASSERT(m_dest.guest == static_cast<s8>(guest));
  const int index = std::exchange(m_dest, {}).index;
  const u64 bit = LiveGuest(guest);
  if (!keep_base)
    ForgetBase(guest);
  MarkWritten(guest);
  if (index < 0)
  {
    if ((m_regs.dirty & bit) != 0)
      STR(reg, PPC_REG, GuestOffset(guest));
    m_regs.dirty &= ~bit;
    return;
  }
  if (reg != HOME_REGS[index])
    MOV(HOME_REGS[index], Op(reg));
  // (See PrepareDest: if it had others, they aren't needed any more.)
  if (index >= static_cast<int>(CACHE_SIZE))
    m_bases[index - static_cast<int>(CACHE_SIZE)] = {};
  const u64 others = m_guests_in[index];
  m_regs.dirty &= ~others;
  DetachGuests(others);
  AttachGuest(guest, static_cast<u32>(index), 0);
}

void JitArm11::FinishGuestInState(u32 guest)
{
  ForgetBase(guest);
  MarkWritten(guest);
  m_regs.dirty &= ~LiveGuest(guest);
}

void JitArm11::FinishConstant(u32 guest, u32 value, bool keep_base)
{
  if (IsConditional())
  {
    // Then it isn't known afterwards.
    const Reg reg = DestGuest(guest, R0);
    MOVI2R(reg, value);
    FinishGuest(guest, reg, keep_base);
    return;
  }
  if (!keep_base)
    ForgetBase(guest);
  MarkWritten(guest);
  if ((m_regs.dirty & LiveGuest(guest)) != 0)
    SetConstant(&m_regs, guest, value);
}

void JitArm11::CopyGuest(u32 dest, u32 source, u32 offset, bool keep_base)
{
  if (dest == source && offset == 0)
    return;
  if (IsConstant(source))
  {
    FinishConstant(dest, ConstantValue(source) + offset, keep_base);
    return;
  }

  const Facts facts = MoveFacts(GetFacts(source), offset);
  const auto finish = [&] { SetFacts(dest, facts); };
  if (m_is_compatible || IsConditional())
  {
    const Reg from = ReadGuest(source, R0);
    const Reg to = DestGuest(dest, R0);
    if (offset != 0)
      ADDI2R(to, from, offset);
    FinishGuest(dest, offset != 0 ? to : from, keep_base);
    return finish();
  }

  // For a global variable's address, one of the host addresses will do if only loads and stores
  // need it.
  if (IsSteady(source) && source != 1 && dest != source &&
      (m_regs.loaded & LiveGuest(source)) == 0 && FindNeed(dest, m_op_index) == Need::Address &&
      !IsNeededAtEnd(dest))
  {
    constexpr u32 STEP = JitArm11Context::GLOBALS_STEP;
    const u32 host_offset =
        (offset + STEP / 2) / STEP * STEP + GetRamArea(Target::MEM1).host_offset;
    const std::optional<s32> place = FindGlobals(source, host_offset);
    PrepareDest(dest, true /* is_address */);
    const Reg to = DestGuest(dest, R0);
    if (place && m_dest.index >= 0)
    {
      LDR(to, PPC_REG, *place);
      FinishGuest(dest, to, keep_base);
      m_regs.offset[dest] = offset - host_offset;
      return finish();
    }
  }

  // Nobody needs the source itself any more if it's in PowerPCState and won't be cached.
  const u64 source_bit = LiveGuest(source);
  if ((m_regs.loaded & source_bit) == 0 && (dest == source || !CacheGuest(source)))
  {
    const Reg to = DestGuest(dest, R0);
    const bool is_lazy = m_dest.index >= 0 && IsLazyOffset(offset);
    LDR(to, PPC_REG, GuestOffset(source));
    if (!is_lazy)
      ADDI2R(to, to, offset);
    FinishGuest(dest, to, keep_base);
    if (is_lazy)
      m_regs.offset[dest] = offset;
    return finish();
  }

  const u32 index = static_cast<u32>(m_regs.host[source]);
  const u32 total_offset = m_regs.offset[source] + offset;
  if (IsLazyOffset(total_offset))
  {
    if (!keep_base)
      ForgetBase(dest);
    MarkWritten(dest);
    AttachGuest(dest, index, total_offset);
    return finish();
  }
  // (What's made from a host address becomes another one.)
  const u32 host_offset = IsHostForm(m_regs.offset[source]) ? m_regs.offset[source] : 0;
  const Reg to = DestGuest(dest, R0);
  const u32 kept_offset = m_dest.index >= 0 ? host_offset : 0;
  ADDI2R(to, HOME_REGS[index], total_offset - kept_offset);
  FinishGuest(dest, to, keep_base);
  if (kept_offset != 0)
    m_regs.offset[dest] = kept_offset;
  finish();
}

void JitArm11::SetConstant(RegState* regs, u32 guest, u32 value)
{
  const u64 bit = LiveGuest(guest);
  regs->host[guest] = -1;
  regs->loaded &= ~bit;
  regs->constant |= bit;
  regs->dirty |= bit;
  regs->value[guest] = value;
}

void JitArm11::EmitStores(const RegState& regs, const LiveSet& live)
{
  EmitGuestStores(regs, regs.dirty & live.regs);
  EmitFPRStores(regs, live.fprs);
}

void JitArm11::EmitGuestStores(const RegState& regs, u64 guests)
{
  static_assert(HOME_REGS[0] % 2 == 0);
  while (guests != 0)
  {
    const u32 guest = static_cast<u32>(std::countr_zero(guests));
    const u64 pair = LiveGuest(guest) | LiveGuest(guest + 1);
    if (m_has_pairs && guest < 31 && (guests & regs.loaded & pair) == pair &&
        regs.host[guest] % 2 == 0 && regs.host[guest + 1] == regs.host[guest] + 1 &&
        regs.host[guest] < static_cast<int>(CACHE_SIZE) &&
        (regs.offset[guest] | regs.offset[guest + 1]) == 0)
    {
      STRD(HOME_REGS[regs.host[guest]], PPC_REG, GuestOffset(guest));
      guests &= ~pair;
      continue;
    }
    STR(ReadStateGuest(regs, guest, R3), PPC_REG, GuestOffset(guest));
    guests &= ~LiveGuest(guest);
  }
}

// In far code on its way back to the main path, with everything stored in PowerPCState: loads
// the registers that aren't as the main path (regs) has them. They were as in before; the values
// of changed guest registers aren't right any more.
void JitArm11::EmitReload(const RegState& regs, const RegState& before, u64 changed)
{
  u32 is_right = 0;
  std::array<s8, HOME_REGS.size()> guest_in;
  guest_in.fill(-1);
  for (u64 rest = regs.loaded; rest != 0; rest &= rest - 1)
  {
    const u32 guest = static_cast<u32>(std::countr_zero(rest));
    const s8 index = regs.host[guest];
    guest_in[index] = static_cast<s8>(guest);
    if ((before.loaded & ~changed & LiveGuest(guest)) != 0 && before.host[guest] == index &&
        before.offset[guest] == regs.offset[guest])
    {
      is_right |= 1U << index;
    }
  }
  for (u32 index = 0; index < HOME_REGS.size(); ++index)
  {
    if (guest_in[index] < 0 || ((is_right >> index) & 1) != 0)
      continue;
    const u32 guest = static_cast<u32>(guest_in[index]);
    LDR(HOME_REGS[index], PPC_REG, GuestOffset(guest));
    if (regs.offset[guest] != 0)
      ADDI2R(HOME_REGS[index], HOME_REGS[index], 0U - regs.offset[guest]);
  }
}

void JitArm11::FlushRegs(const LiveSet& set)
{
  FlushGuests(set.regs);
  FlushFPRs(set.fprs);
}

void JitArm11::FlushGuests(u64 guests)
{
  EmitGuestStores(m_regs, m_regs.dirty & guests);
  m_regs.dirty &= ~guests;
}

void JitArm11::ForgetRegs(const LiveSet& set)
{
  const u64 guests = set.regs & LIVE_GUESTS;
  DEBUG_ASSERT((m_regs.dirty & guests) == 0);
  m_regs.constant &= ~guests;
  for (u64 rest = guests; rest != 0; rest &= rest - 1)
  {
    const u32 guest = static_cast<u32>(std::countr_zero(rest));
    ForgetBase(guest);
    DetachGuest(guest);
    SetFacts(guest, {});
    if (const int index = SteadyIndex(guest); index >= 0)
      m_steady_written |= 1U << index;
  }
  if (set.fprs != 0)
    ForgetFPRs(set.fprs);
}

// --- The base cache ---

int JitArm11::FindBase(u32 guest) const
{
  for (u32 k = 0; k < m_bases.size(); ++k)
  {
    if (m_bases[k].guest == static_cast<s8>(guest))
      return static_cast<int>(k);
  }
  return -1;
}

// The index of the next instruction that goes through one of the guest registers, or NEVER.
u16 JitArm11::NextBaseUse(u64 guests) const
{
  const u32 end = std::min<u32>(m_op_index + MAX_BASE_DISTANCE, code_block.m_num_instructions);
  for (u32 i = m_op_index + 1; i < end && guests != 0; ++i)
  {
    if (m_op_info[i].hooked)
      break;
    if (m_code_buffer[i].skip)
      continue;
    const UGeckoInstruction inst = m_code_buffer[i].inst;
    const OpInfo& info = m_op_info[i];
    if (IsBaseAccess(inst) ?
            (guests & LiveGuest(inst.RA)) != 0 :
            info.base_uses != 0 &&
                (guests & LiveGuest(info.goes_through_rb ? inst.RB : inst.RA)) != 0)
    {
      return static_cast<u16>(i);
    }
    for (u64 rest = guests & m_op_info[i].effects.out.regs; rest != 0; rest &= rest - 1)
    {
      const u32 guest = static_cast<u32>(std::countr_zero(rest));
      if (!IsBaseUpdate(inst, guest))
        guests &= ~LiveGuest(guest);
    }
  }
  return NEVER;
}

u16 JitArm11::NextGatherPipeUse() const
{
  const u32 end = std::min<u32>(m_op_index + MAX_BASE_DISTANCE, code_block.m_num_instructions);
  for (u32 i = m_op_index + 1; i < end && !m_op_info[i].hooked; ++i)
  {
    if (!m_code_buffer[i].skip && m_op_info[i].target == Target::GatherPipe)
      return static_cast<u16>(i);
  }
  return NEVER;
}

JitArm11::Need JitArm11::FindNeed(u32 guest, u32 index, u32 depth) const
{
  const u64 bit = LiveGuest(guest);
  const u32 end = std::min<u32>(index + MAX_BASE_DISTANCE, code_block.m_num_instructions);
  Need need = Need::Nothing;
  for (u32 i = index + 1; i < end && !m_op_info[i].hooked; ++i)
  {
    if (m_in_loop && i > m_loop_end)
    {
      // The next round wants it like this one did.
      if (m_loop_regs.host[guest] >= 0)
        need = IsHostForm(m_loop_regs.offset[guest]) ? Need::Address : Need::Value;
      break;
    }
    if (m_code_buffer[i].skip)
      continue;
    const UGeckoInstruction inst = m_code_buffer[i].inst;
    const Effects& effects = m_op_info[i].effects;
    if ((effects.in.regs & bit) != 0)
    {
      if (NeedsOnlyAddress(i, guest))
      {
        need = Need::Address;
      }
      else if (!IsBaseUpdate(inst, guest) || inst.OPCD != 14)
      {
        const u32 dest = inst.OPCD == 31 && inst.SUBOP10 == 444 ? inst.RA : inst.RD;
        if (depth == 0 || !IsCopyOrSum(inst) || FindNeed(dest, i, depth - 1) != Need::Address)
          return Need::Value;
        need = Need::Address;
      }
      if (IsBaseUpdate(inst, guest))
        continue;
    }
    if ((effects.out.regs & bit) != 0)
      break;
  }
  return need;
}

// Whether the guest register's value, changed only by constants, has to be stored when the block or
// the round of a loop ends the usual way.
bool JitArm11::IsNeededAtEnd(u32 guest) const
{
  const u64 bit = LiveGuest(guest);
  const bool ends_with_round = m_in_loop && m_op_index <= m_round_end;
  const u32 last = ends_with_round ? m_round_end : code_block.m_num_instructions - 1;
  for (u32 i = m_op_index + 1; i <= last; ++i)
  {
    const OpInfo& info = m_op_info[i];
    if (info.hooked)
      return true;
    if (!m_code_buffer[i].skip && !info.conditional && (info.effects.out.regs & bit) != 0 &&
        !IsBaseUpdate(m_code_buffer[i].inst, guest))
    {
      return false;
    }
  }
  const LiveSet live = m_op_info[last].live_after | m_op_info[last].live_exit;
  return (live.regs & bit) != 0;
}

// When something next goes through a base register or (unless only_addresses) reads a value that's
// in there.
u16 JitArm11::NextUseOfBaseReg(u32 index, bool only_addresses) const
{
  const s8 owner = m_bases[index].guest;
  if (owner == GATHER_PIPE_BASE)
    return NextGatherPipeUse();
  u64 guests = m_guests_in[CACHE_SIZE + index];
  u16 next = NEVER;
  for (u64 rest = only_addresses ? 0 : guests; rest != 0; rest &= rest - 1)
    next = std::min(next, NextRead(static_cast<u32>(std::countr_zero(rest))));
  if (owner >= 0)
  {
    guests |= LiveGuest(static_cast<u32>(owner));
    if (const s8 home = m_regs.host[owner]; home >= 0)
      guests |= m_guests_in[home];
  }
  return std::min(next, NextBaseUse(guests));
}

std::optional<JitArm11::HostPlace> JitArm11::FindPlace(u32 guest, Target area) const
{
  if (const int index = FindBase(guest); index >= 0 && m_bases[index].area == area)
    return HostPlace{BASE_REGS[index], m_bases[index].offset, static_cast<int>(CACHE_SIZE) + index};
  const int home = m_regs.host[guest];
  if (home < 0 || !IsRamArea(area))
    return std::nullopt;
  const bool has_globals =
      area == Target::MEM1 && FindGlobals(guest, 0U - m_regs.offset[guest]).has_value();
  if (const u32 offset = m_regs.offset[guest] + GetRamArea(area).host_offset;
      has_globals || IsPlaceOffset(offset))
  {
    return HostPlace{HOME_REGS[home], offset, home};
  }
  // Or one that's near has it.
  for (u32 k = 0; k < m_bases.size(); ++k)
  {
    const HostBase& base = m_bases[k];
    if (base.guest < 0 || base.guest == GATHER_PIPE_BASE || base.area != area ||
        m_regs.host[base.guest] != home)
    {
      continue;
    }
    const u32 offset = base.offset + m_regs.offset[guest] - m_regs.offset[base.guest];
    if (IsPlaceOffset(offset))
      return HostPlace{BASE_REGS[k], offset, static_cast<int>(CACHE_SIZE + k)};
  }
  return std::nullopt;
}

std::optional<JitArm11::HostPlace> JitArm11::TakePlace(u32 guest, Target area)
{
  if (const auto place = FindPlace(guest, area))
    return place;
  if (m_same_addresses && IsRamArea(area) && !IsConstant(guest) &&
      (m_regs.loaded & LiveGuest(guest)) == 0 &&
      !(area == Target::MEM1 && IsSteady(guest) && guest != 1))
  {
    // The value itself will do.
    CacheGuest(guest);
    if (const auto place = FindPlace(guest, area))
      return place;
  }
  if (m_info->base_uses < 2)
    return std::nullopt;
  if (const int old_base = FindBase(guest); old_base >= 0)
  {
    // It was made for another part of the RAM.
    if (m_bases[old_base].pinned)
      return std::nullopt;
    ReleaseBase(static_cast<u32>(old_base));
  }

  // If nothing reads the value itself, the register that has it can have the host address instead.
  const u64 bit = LiveGuest(guest);
  // (In a loop, it would have to become what it was again, if the next round expects it there.)
  const bool can_convert = m_is_lazy && !m_same_addresses &&
                           (!m_in_loop || m_loop_regs.host[guest] < 0) && IsRamArea(area) &&
                           !IsConstant(guest) && FindNeed(guest, m_op_index) != Need::Value;
  const auto convert = [&] {
    const u32 home = static_cast<u32>(m_regs.host[guest]);
    const u64 others = m_guests_in[home] & ~bit;
    if (!CanChangeHome(home) || IsNeeded({others, 0}))
      return false;
    m_regs.dirty &= ~others;
    DetachGuests(others);
    if (home >= CACHE_SIZE)
      m_bases[home - CACHE_SIZE] = {};
    MoveHome(home, GetRamArea(area).host_offset);
    return true;
  };
  const bool is_loaded = (m_regs.loaded & bit) != 0;
  if (can_convert && is_loaded && ((m_regs.dirty & bit) == 0 || !IsNeededAtEnd(guest)) && convert())
    return FindPlace(guest, area);

  if (const int index = AllocateBase(guest); index >= 0)
  {
    u32 offset = 0;
    if (can_convert && !is_loaded && m_in_loop && !IsSteady(guest))
    {
      // The value isn't worth a register of its own. (Outside of loops, it may be: if the block
      // changes it, it has to store that at its end.)
      LDR(BASE_REGS[index], PPC_REG, GuestOffset(guest));
      EmitHostAddress(BASE_REGS[index], BASE_REGS[index], area);
    }
    else
    {
      offset = EmitBaseLookup(BASE_REGS[index], guest, area);
    }
    m_bases[index] = {static_cast<s8>(guest), false, area, offset};
    // Then the value needs no register of its own.
    if (m_is_lazy && IsRamArea(area) && !IsConstant(guest) && (m_regs.loaded & bit) == 0)
      AttachGuest(guest, CACHE_SIZE + index, offset - GetRamArea(area).host_offset);
    return HostPlace{BASE_REGS[index], offset, static_cast<int>(CACHE_SIZE) + index};
  }

  if (!can_convert)
    return std::nullopt;
  if (!is_loaded)
  {
    const int index = AllocateHome(guest, NextBaseUse(guest));
    if (index < 0)
      return std::nullopt;
    LDR(HOME_REGS[index], PPC_REG, GuestOffset(guest));
    AttachGuest(guest, static_cast<u32>(index), 0);
  }
  return convert() ? FindPlace(guest, area) : std::nullopt;
}

void JitArm11::EmitRamCheck(Reg address, Target area, bool aligned, u32 access_pc)
{
  // What's right behind the area may pass if it has to be aligned. There's memory, too.
  const RamArea& ram = GetRamArea(area);
  if (area == Target::MEM1)
  {
    // These are the lowest signed numbers.
    CMP(address, Operand2::Imm(ram.address + ram.size));
    if (aligned)
      TST(address, Operand2::Imm(3), CC_LT);
    AddSpeculationExit(BranchToSlow(aligned ? CC_NE : CC_GE), Speculation::Address, access_pc);
  }
  else
  {
    SUB(R1, address, Operand2::Imm(ram.address));
    CMP(R1, Operand2::Imm(ram.size));
    if (aligned)
      TST(address, Operand2::Imm(3), CC_LO);
    AddSpeculationExit(BranchToSlow(aligned ? CC_NE : CC_HS), Speculation::Address, access_pc);
  }
}

// Uses R3, if the offset isn't an immediate.
void JitArm11::EmitHostAddress(Reg host, Reg address, Target area)
{
  ADDI2R(host, address, GetRamArea(area).host_offset, R3);
}

void JitArm11::EmitCheckedHostAddress(Reg host, Reg address, Target area)
{
  // EmitRamCheck has already subtracted the start of MEM2.
  const RamArea& ram = GetRamArea(area);
  if (area == Target::MEM1)
    EmitHostAddress(host, address, area);
  else
    ADDI2R(host, R1, ram.address + ram.host_offset, R3);
}

u32 JitArm11::EmitBaseLookup(Reg host, u32 guest, Target area)
{
  if (IsConstant(guest))
  {
    // (GetAddress only asks for this if it's in RAM.)
    MOVI2R(host, HostAddress(ConstantValue(guest)));
    return 0;
  }
  // (Sums with a steady guest register may be expected elsewhere than in MEM1.)
  if (area == Target::MEM1 && IsSteady(guest) && guest != 1 &&
      (m_regs.loaded & LiveGuest(guest)) == 0)
  {
    const u32 distance = static_cast<u32>(ChooseGlobals(guest));
    LDR(host, PPC_REG, *FindGlobals(guest, distance + GetRamArea(area).host_offset));
    return 0U - distance;
  }

  const LazyValue value = ReadLazyGuest(guest, host);
  const u32 offset = IsPlaceOffset(value.offset) ? value.offset : 0;
  ADDI2R(host, value.reg, GetRamArea(area).host_offset + value.offset - offset);
  return offset;
}

void JitArm11::EmitFactsCheck(u32 guest, Target area, bool aligned, u32 access_pc)
{
  const Facts facts = GetFacts(guest);
  const bool checks_alignment = aligned && !facts.aligned;
  // (A home register that has the host address keeps it.)
  const bool has_address =
      (m_regs.loaded & LiveGuest(guest)) != 0 && IsHostForm(m_regs.offset[guest]);
  const auto read = [&] { return has_address ? ReadGuestOnce(guest, R0) : ReadGuest(guest, R0); };
  if (facts.area != area)
  {
    EmitRamCheck(read(), area, checks_alignment, access_pc);
  }
  else if (checks_alignment)
  {
    TST(read(), Operand2::Imm(3));
    AddSpeculationExit(BranchToSlow(CC_NE), Speculation::Address, access_pc);
  }
  SetFacts(guest, {area, facts.aligned || checks_alignment});
}

void JitArm11::EmitGatherPipeGuard(UGeckoInstruction inst, u32 access_pc)
{
  const u32 guest = inst.RA;
  const u32 value = GATHER_PIPE_ADDRESS - static_cast<u32>(AccessOffset(inst));
  const Reg reg = ReadGuestOnce(guest, R0);
  if (value == GATHER_PIPE_ADDRESS + 0x8000)
  {
    // lis rX, 0xCC01, as compilers address it.
    SUB(R1, reg, Operand2::Imm(value & 0xFF000000));
    CMP(R1, Operand2::Imm(value & 0x00FFFFFF));
  }
  else
  {
    CMPI2R(reg, value, R1);
  }
  AddSpeculationExit(BranchToSlow(CC_NE), Speculation::Address, access_pc);
  m_regs.constant |= LiveGuest(guest);
  m_regs.value[guest] = value;
}

// Something the block was compiled for turned out not to be so: notes that, and goes on at the
// resume point with new code.
void JitArm11::AddSpeculationExit(const SlowBranch& failed, Speculation speculation, u32 pc)
{
  AddFarCode(failed.branch,
             [this, regs = failed.regs, compares = m_compares, speculation, pc, resume = m_resume] {
               EmitSpeculationExit(regs, compares, speculation, pc, resume);
             });
}

void JitArm11::EmitSpeculationExit(const RegState& regs, const Compares& compares,
                                   Speculation speculation, u32 pc, const ResumePoint& resume)
{
  EmitPendingCompares(compares, regs);
  EmitExitStores(regs, LIVE_ALL);
  u32 cycles = resume.cycles;
  if ((m_guest.feature_flags & FEATURE_FLAG_PERFMON) != 0 && cycles != 0)
    EmitSubtractCycles(std::exchange(cycles, 0));
  BL(m_speculation_failed);
  static_assert(sizeof(SpeculationExit) == 4 * sizeof(u32));
  Write32(pc);
  Write32(js.blockStart);
  Write32(resume.pc);
  Write32((cycles << 8) | static_cast<u32>(speculation));
}

// A free base register, or the one needed last, if that's later than the guest register's. -1 if
// there's none.
int JitArm11::AllocateBase(u32 guest)
{
  // To get back what the register had takes one or two instructions.
  constexpr u16 MIN_USES = 3;
  int index = -1;
  u16 furthest = 0;
  for (u32 k = 0; k < m_bases.size(); ++k)
  {
    if (m_bases[k].pinned || (((m_cache_locked | m_values_in_use) >> (CACHE_SIZE + k)) & 1) != 0)
      continue;
    const u16 next = IsBaseRegFree(k) ? NEVER : NextUseOfBaseReg(k, false);
    if (index < 0 || next > furthest ||
        (next == furthest && IsBaseRegFree(k) && !IsBaseRegFree(static_cast<u32>(index))))
    {
      index = static_cast<int>(k);
      furthest = next;
    }
  }
  const u16 next_use = guest == GATHER_PIPE_BASE ? NextGatherPipeUse() : NextBaseUse(guest);
  if (index < 0 || furthest < next_use ||
      (m_is_lazy && guest != GATHER_PIPE_BASE && furthest != NEVER && m_info->base_uses < MIN_USES))
  {
    return -1;
  }
  ReleaseBase(static_cast<u32>(index));
  m_cache_locked |= 1U << (CACHE_SIZE + static_cast<u32>(index));
  return index;
}

// Before the register is used for something else.
void JitArm11::ReleaseBase(u32 index)
{
  if (m_bases[index].guest == GATHER_PIPE_BASE)
  {
    if (m_regs.pipe_dirty)
      STR(BASE_REGS[index], PPC_REG, PPCSTATE_OFF(gather_pipe_ptr));
    m_regs.pipe_base = -1;
    m_regs.pipe_dirty = false;
  }
  m_bases[index] = {};
  EvictGuests(CACHE_SIZE + index);
}

// Another guest register that's near this one takes the host address over, if it's of use there.
void JitArm11::ForgetBase(u32 guest)
{
  const int index = FindBase(guest);
  if (index < 0)
    return;
  const HostBase base = std::exchange(m_bases[index], {});
  const int home = m_regs.host[guest];
  if (home < 0)
    return;
  u16 first_use = NEVER;
  for (u64 rest = m_guests_in[home] & ~LiveGuest(guest); rest != 0; rest &= rest - 1)
  {
    const u32 other = static_cast<u32>(std::countr_zero(rest));
    const u32 offset = base.offset + m_regs.offset[other] - m_regs.offset[guest];
    if (const u16 next = NextBaseUse(other);
        next < first_use && IsPlaceOffset(offset) && FindBase(other) < 0)
    {
      first_use = next;
      m_bases[index] = {static_cast<s8>(other), false, base.area, offset};
    }
  }
}

bool JitArm11::HaveBases(bool except_pipe) const
{
  for (u32 k = 0; k < m_bases.size(); ++k)
  {
    const s8 guest = m_bases[k].guest;
    if ((guest >= 0 && !(except_pipe && guest == GATHER_PIPE_BASE)) ||
        m_guests_in[CACHE_SIZE + k] != 0)
    {
      return true;
    }
  }
  return false;
}

// Before something that doesn't keep r12 and lr: forgets the bases that have no more uses.
void JitArm11::ForgetUnusedBases()
{
  for (u32 k = 0; k < m_bases.size(); ++k)
  {
    if (!m_bases[k].pinned && NextUseOfBaseReg(k, true) == NEVER)
      ReleaseBase(k);
  }
}

void JitArm11::ForgetBases()
{
  for (u32 k = 0; k < m_bases.size(); ++k)
    ReleaseBase(k);
}

// --- What's known about addresses ---

JitArm11::Facts JitArm11::GetFacts(u32 guest) const
{
  if (IsConstant(guest))
    return {FindRamArea(ConstantValue(guest)), (ConstantValue(guest) & 3) == 0};
  if (IsSteady(guest))
    return {Target::MEM1, true};
  Facts facts;
  if (guest >= 32)
    return facts;
  const u32 bit = 1U << guest;
  for (u32 i = 0; i < RAM_AREAS; ++i)
  {
    if ((m_regs.in_ram[i] & bit) != 0)
      facts.area = static_cast<Target>(i);
  }
  facts.aligned = (m_regs.aligned & bit) != 0;
  return facts;
}

void JitArm11::SetFacts(u32 guest, const Facts& facts)
{
  if (guest >= 32)
    return;
  const auto set = [bit = 1U << guest](u32* mask, bool value) {
    *mask = value ? *mask | bit : *mask & ~bit;
  };
  for (u32 i = 0; i < RAM_AREAS; ++i)
    set(&m_regs.in_ram[i], facts.area == static_cast<Target>(i));
  set(&m_regs.aligned, facts.aligned);
}

JitArm11::Facts JitArm11::MoveFacts(const Facts& facts, u32 offset)
{
  return {offset + MAX_OBJECT_OFFSET <= 2 * MAX_OBJECT_OFFSET ? facts.area : Target::Anywhere,
          facts.aligned && (offset & 3) == 0};
}

JitArm11::Target JitArm11::FindTarget(UGeckoInstruction inst, u32 ra_value, u32 rb_value) const
{
  u32 address = ra_value;
  if (IsIndexedAccess(inst))
    address = (inst.RA != 0 ? ra_value : 0) + rb_value;
  else if (IsBaseStore(inst) && IsGatherPipe(ra_value + static_cast<u32>(AccessOffset(inst))))
    return Target::GatherPipe;
  return (address & 3) != 0 && NeedsAlignment(inst) ? Target::Anywhere : FindRamArea(address);
}

void JitArm11::OnSpeculationFailed(const SpeculationExit& exit)
{
  CompleteJob();
  ReadGuestState();
  constexpr size_t MAX_NOTES = 8192;
  switch (static_cast<Speculation>(exit.cycles_and_speculation & 0xFF))
  {
  case Speculation::Address:
  {
    if (m_access_targets.size() >= MAX_NOTES)
      m_access_targets.clear();
    Target target = Target::Anywhere;
    if (const auto result = m_mmu.TryReadInstruction(exit.pc); result.valid)
    {
      const UGeckoInstruction inst = result.hex;
      target = FindTarget(inst, m_ppc_state.gpr[inst.RA], m_ppc_state.gpr[inst.RB]);
    }
    // Code that works on objects in different places is compiled for any.
    if (const auto [it, is_new] = m_access_targets.try_emplace(exit.pc, target); !is_new)
      it->second = Target::Anywhere;
    break;
  }
  case Speculation::GQR:
    if (m_gqr_failures.size() >= MAX_NOTES)
      m_gqr_failures.clear();
    ++m_gqr_failures[exit.pc];
    break;
  }

  // Compiled again without the assumption. (The running block's code stays until then.)
  if (JitBlock* const block =
          m_block_cache.GetBlockFromStartAddress(exit.block_address, m_ppc_state.feature_flags))
  {
    m_block_cache.EraseSingleBlock(*block);
  }
}

// --- The steady guest registers: r1, r2 and r13 ---

bool JitArm11::IsSteady(u32 guest) const
{
  const int index = SteadyIndex(guest);
  return index >= 0 && (((m_steady & ~m_steady_written) >> index) & 1) != 0;
}

std::optional<s32> JitArm11::FindGlobals(u32 guest, u32 offset) const
{
  if (SteadyIndex(guest) < 1)
    return std::nullopt;
  const u32 distance =
      offset - GetRamArea(Target::MEM1).host_offset + JitArm11Context::GLOBALS_START;
  const u32 index = distance / JitArm11Context::GLOBALS_STEP;
  if (distance % JitArm11Context::GLOBALS_STEP != 0 || index >= JitArm11Context::Globals{}.size())
    return std::nullopt;
  return CTX_OFF(globals) +
         static_cast<s32>((SteadyIndex(guest) - 1) * sizeof(JitArm11Context::Globals) +
                          index * sizeof(u32));
}

s32 JitArm11::ChooseGlobals(u32 guest) const
{
  constexpr s32 STEP = JitArm11Context::GLOBALS_STEP;
  constexpr s32 START = JitArm11Context::GLOBALS_START;
  constexpr s32 COUNT = 2 * START / STEP;
  std::array<u8, COUNT> uses{};
  std::optional<s32> first_place;  // from the start of the global variables on
  s32 first_reach = 0;
  const u32 end = std::min<u32>(m_op_index + MAX_BASE_DISTANCE, code_block.m_num_instructions);
  for (u32 i = m_op_index; i < end && !m_op_info[i].hooked; ++i)
  {
    if (m_code_buffer[i].skip)
      continue;
    const UGeckoInstruction inst = m_code_buffer[i].inst;
    if (inst.RA == guest && (inst.OPCD == 14 || IsBaseAccess(inst)))
    {
      const s32 place = BaseUpdateOffset(inst) + START;
      const s32 reach = GetReach(inst);
      for (s32 k = 0; k < COUNT; ++k)
        uses[k] += std::abs(k * STEP - place) <= reach;
      if (!first_place)
      {
        first_place = place;
        first_reach = reach;
      }
    }
    if ((m_op_info[i].effects.out.regs & LiveGuest(guest)) != 0)
      break;
  }

  s32 best = COUNT / 2;
  if (first_place)
  {
    best = std::min((*first_place + STEP / 2) / STEP, COUNT - 1);
    for (s32 k = 0; k < COUNT; ++k)
    {
      if (uses[k] > uses[best] && std::abs(k * STEP - *first_place) <= first_reach)
        best = k;
    }
  }
  return best * STEP - START;
}

void JitArm11::EmitSteadyGuestUpdates(u32 resume_pc, u32 cycles)
{
  m_unchecked_guests |= m_steady_written & ~m_steady;
  for (u32 index = 0; index < STEADY_GUESTS.size(); ++index)
  {
    if (((m_steady & m_steady_written) >> index & 1) == 0)
      continue;
    const u32 guest = STEADY_GUESTS[index];
    if (guest == 1)
    {
      const Facts facts = GetFacts(guest);
      if (facts.area == Target::MEM1 && facts.aligned)
        continue;
      const RamArea& ram = GetRamArea(Target::MEM1);
      const Reg reg = ReadGuestOnce(guest, R0);
      CMP(reg, Operand2::Imm(ram.address + ram.size));
      TST(reg, Operand2::Imm(3), CC_LT);
    }
    else
    {
      // The others are the same for all of a program's threads.
      const u32 host_offset = GetRamArea(Target::MEM1).host_offset;
      EmitHostAddress(R1, ReadGuestOnce(guest, R0), Target::MEM1);
      LDR(R2, PPC_REG, *FindGlobals(guest, host_offset));
      CMP(R1, Op(R2));
    }
    // C++ gets to know that from UpdateSteadyGuests.
    const SlowBranch lost = BranchToSlow(CC_NE);
    AddFarCode(lost.branch, [this, regs = lost.regs, compares = m_compares, resume_pc, cycles] {
      EmitPendingCompares(compares, regs);
      EmitSlowExit(regs, resume_pc, cycles);
    });
  }
  m_steady_written = 0;
}

// Before generated code runs: anything may have changed the registers.
void JitArm11::UpdateSteadyGuests()
{
  const RamArea& ram = GetRamArea(Target::MEM1);
  if (!ram.usable)
  {
    // (All code has to go for this reason already.)
    if (m_steady != 0)
      DropJob();
    m_assumptions_changed |= std::exchange(m_steady, 0) != 0;
    return;
  }
  for (u32 index = 0; index < STEADY_GUESTS.size(); ++index)
  {
    const u32 bit = 1U << index;
    const u32 address = m_ppc_state.gpr[STEADY_GUESTS[index]];
    const bool is_steady = FindRamArea(address) == Target::MEM1 && (address & 3) == 0;
    if (is_steady && index != 0)
    {
      const u32 first = address + ram.host_offset - JitArm11Context::GLOBALS_START;
      JitArm11Context::Globals& globals = m_context.globals[index - 1];
      for (u32 i = 0; i < globals.size() && globals[i] != first + i * JitArm11Context::GLOBALS_STEP;
           ++i)
      {
        globals[i] = first + i * JitArm11Context::GLOBALS_STEP;
      }
    }
    if (is_steady == ((m_steady & bit) != 0))
      continue;
    CompleteJob();
    if (!is_steady)
    {
      ++m_steady_losses[index];
      m_steady &= ~bit;
      m_clear_requested = true;
    }
    else if (m_steady_losses[index] < MAX_STEADY_LOSSES)
    {
      // Blocks that change it without a check have to go first.
      m_steady |= bit;
      m_assumptions_changed = true;
      if ((m_steady_unchecked & bit) != 0)
        m_clear_requested = true;
    }
  }
}
