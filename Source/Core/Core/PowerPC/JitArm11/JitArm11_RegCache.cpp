// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Where JitArm11 keeps guest registers while a block runs: values in r6-r11 (the register cache),
// host addresses of base registers in r12 and lr (the base cache), what's known about the addresses
// in them, and what happens to all that in blocks that loop.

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
}  // namespace

// --- The register cache ---

void JitArm11::InitRegCache()
{
  m_regs = RegState{};
  m_cache_guest.fill(-1);
  m_cache_locked = 0;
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
  for (u32 k = 0; k < CACHE_REGS.size(); ++k)
  {
    if (m_cache_guest[k] >= 0 && (guests & LiveGuest(static_cast<u32>(m_cache_guest[k]))) != 0)
      m_cache_locked |= 1U << k;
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

// Finds a cache register for the guest register, if it's worth one. The register's old guest
// goes back to PowerPCState.
int JitArm11::AllocateCacheReg(u32 guest)
{
  if (NextRead(guest) == NEVER)
    return -1;
  // Whatever is read furthest from here makes room, if that's later than this register. Among those
  // that the block doesn't read again, the ones that needn't be stored go first.
  const auto get_rank = [this](s8 old) -> u32 {
    if (old < 0)
      return NEVER + 2;
    const u32 old_guest = static_cast<u32>(old);
    const u64 bit = LiveGuest(old_guest);
    if (NextRead(old_guest) != NEVER)
      return NextRead(old_guest);
    return (m_regs.dirty & bit) != 0 && IsNeeded({bit, 0}) ? NEVER : NEVER + 1;
  };
  int best = -1;
  u32 best_rank = NextRead(guest);
  for (u32 k = 0; k < CACHE_REGS.size(); ++k)
  {
    if ((m_cache_locked >> k) & 1)
      continue;
    const u32 rank = get_rank(m_cache_guest[k]);
    if (rank > best_rank)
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
    const int home = m_loop_regs.host[guest];
    const s8 old = m_cache_guest[home];
    if (((m_cache_locked >> home) & 1) == 0 &&
        (old < 0 || NextRead(static_cast<u32>(old)) > NextRead(guest)))
    {
      best = home;
    }
  }

  if (const s8 old = m_cache_guest[best]; old >= 0)
  {
    const u64 bit = LiveGuest(static_cast<u32>(old));
    if (!IsNeeded({bit, 0}))
      m_regs.dirty &= ~bit;
    else if (!IsConstant(static_cast<u32>(old)))
      FlushGuests(bit);
    ReleaseCacheReg(static_cast<u32>(old));
  }
  m_cache_guest[best] = static_cast<s8>(guest);
  m_regs.host[guest] = static_cast<s8>(best);
  m_cache_locked |= 1U << best;
  return best;
}

void JitArm11::ReleaseCacheReg(u32 guest)
{
  const u64 bit = LiveGuest(guest);
  if (const s8 index = m_regs.host[guest]; index >= 0)
  {
    m_cache_guest[index] = -1;
    m_cache_locked &= ~(1U << index);
    m_regs.host[guest] = -1;
  }
  m_regs.loaded &= ~bit;
}

Reg JitArm11::ReadGuest(u32 guest, Reg scratch)
{
  const u64 bit = LiveGuest(guest);
  if ((m_regs.loaded & bit) != 0)
    return CACHE_REGS[m_regs.host[guest]];

  const bool constant = IsConstant(guest);
  int index = m_regs.host[guest];
  if (index < 0 && !(constant && IsOneInstruction(ConstantValue(guest))))
    index = AllocateCacheReg(guest);
  const Reg reg = index < 0 ? scratch : CACHE_REGS[index];
  if (constant)
    MOVI2R(reg, ConstantValue(guest));
  else
    LDR(reg, PPC_REG, GuestOffset(guest));
  if (index >= 0)
    m_regs.loaded |= bit;
  return reg;
}

Reg JitArm11::ReadGuestOnce(u32 guest, Reg scratch)
{
  if ((m_regs.loaded & LiveGuest(guest)) != 0)
    return ReadGuest(guest, scratch);
  if (IsConstant(guest))
    MOVI2R(scratch, ConstantValue(guest));
  else
    LDR(scratch, PPC_REG, GuestOffset(guest));
  return scratch;
}

Reg JitArm11::ReadStateGuest(const RegState& regs, u32 guest, Reg scratch)
{
  const u64 bit = LiveGuest(guest);
  if ((regs.loaded & bit) != 0)
    return CACHE_REGS[regs.host[guest]];
  if ((regs.constant & bit) != 0)
    MOVI2R(scratch, regs.value[guest]);
  else
    LDR(scratch, PPC_REG, GuestOffset(guest));
  return scratch;
}

Reg JitArm11::ReadGuestOrZero(u32 guest, Reg scratch)
{
  if (guest != 0)
    return ReadGuest(guest, scratch);
  MOV(scratch, Operand2::Imm(0));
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
  int index = m_regs.host[guest];
  if (index < 0)
    index = AllocateCacheReg(guest);
  return index < 0 ? scratch : CACHE_REGS[index];
}

// The guest register has a new value, which isn't anywhere yet.
void JitArm11::MarkWritten(u32 guest)
{
  const u64 bit = LiveGuest(guest);
  m_regs.loaded &= ~bit;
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
  const u64 bit = LiveGuest(guest);
  if (!keep_base)
    ForgetBase(guest);
  MarkWritten(guest);
  const int index = m_regs.host[guest];
  if (index < 0)
  {
    if ((m_regs.dirty & bit) != 0)
      STR(reg, PPC_REG, GuestOffset(guest));
    m_regs.dirty &= ~bit;
    return;
  }
  const Reg cached = CACHE_REGS[index];
  if (reg != cached)
    MOV(cached, Op(reg));
  m_regs.loaded |= bit;
}

void JitArm11::FinishGuestInState(u32 guest)
{
  ForgetBase(guest);
  MarkWritten(guest);
  ReleaseCacheReg(guest);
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
  ReleaseCacheReg(guest);
  if ((m_regs.dirty & LiveGuest(guest)) != 0)
    SetConstant(&m_regs, guest, value);
}

// mr, and moves from and to CTR and LR.
void JitArm11::CopyGuestToGuest(u32 dest, u32 source)
{
  if (dest == source)
    return;
  if (IsConstant(source))
  {
    FinishConstant(dest, ConstantValue(source));
    return;
  }

  const u64 source_bit = LiveGuest(source);
  const u64 dest_bit = LiveGuest(dest);
  const Facts facts = GetFacts(source);
  const bool loaded = (m_regs.loaded & source_bit) != 0;
  const bool source_done = NextRead(source) == NEVER &&
                           ((m_regs.dirty & source_bit) == 0 ||
                            ((m_info->live_after.regs | m_info->live_exit.regs) & source_bit) == 0);
  if (loaded && source_done && NextRead(dest) != NEVER && !IsConditional() &&
      (!m_in_loop || m_loop_regs.host[dest] < 0 || m_loop_regs.host[dest] == m_regs.host[source]))
  {
    // The register changes its owner.
    const s8 index = m_regs.host[source];
    m_regs.dirty &= ~source_bit;
    ReleaseCacheReg(source);
    ForgetBase(dest);
    MarkWritten(dest);
    ReleaseCacheReg(dest);
    m_cache_guest[index] = static_cast<s8>(dest);
    m_cache_locked |= 1U << index;
    m_regs.host[dest] = index;
    m_regs.loaded |= dest_bit;
    SetFacts(dest, facts);
    return;
  }

  const Reg s = ReadGuest(source, R0);
  DestGuest(dest, s);
  FinishGuest(dest, s);
  SetFacts(dest, facts);
}

void JitArm11::SetConstant(RegState* regs, u32 guest, u32 value)
{
  const u64 bit = LiveGuest(guest);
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
  for (; guests != 0; guests &= guests - 1)
  {
    const u32 guest = static_cast<u32>(std::countr_zero(guests));
    STR(ReadStateGuest(regs, guest, R3), PPC_REG, GuestOffset(guest));
  }
}

// In far code on its way back to the main path, with everything stored in PowerPCState: loads
// the registers that aren't as the main path (regs) has them. They were as in before; the values
// of changed guest registers aren't right any more.
void JitArm11::EmitReload(const RegState& regs, const RegState& before, u64 changed)
{
  for (u64 rest = regs.loaded; rest != 0; rest &= rest - 1)
  {
    const u32 guest = static_cast<u32>(std::countr_zero(rest));
    const u64 bit = LiveGuest(guest);
    if ((before.loaded & bit & ~changed) == 0 || before.host[guest] != regs.host[guest])
      LDR(CACHE_REGS[regs.host[guest]], PPC_REG, GuestOffset(guest));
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
    ReleaseCacheReg(guest);
    ForgetBase(guest);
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

// The index of the next instruction that goes through the guest register's base, or NEVER.
u16 JitArm11::NextBaseUse(u32 guest) const
{
  const u32 end = std::min<u32>(m_op_index + 64, code_block.m_num_instructions);
  for (u32 i = m_op_index + 1; i < end; ++i)
  {
    const UGeckoInstruction inst = m_code_buffer[i].inst;
    if (m_op_info[i].hooked)
      break;
    if (m_code_buffer[i].skip)
      continue;
    if (guest == GATHER_PIPE_BASE)
    {
      if (m_op_info[i].target == Target::GatherPipe)
        return static_cast<u16>(i);
      continue;
    }
    if (IsBaseAccess(inst) && inst.RA == guest)
      return static_cast<u16>(i);
    if ((m_op_info[i].effects.out.regs & LiveGuest(guest)) != 0 && !IsBaseUpdate(inst, guest))
      break;
  }
  return NEVER;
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

void JitArm11::EmitBaseLookup(Reg host, u32 guest, Target area, bool aligned, u32 access_pc,
                              bool trap)
{
  if (IsConstant(guest))
  {
    // (GetAddress only asks for this if it's in RAM.)
    MOVI2R(host, HostAddress(ConstantValue(guest)));
    return;
  }
  if (IsSteady(guest) && guest != 1 && (m_regs.loaded & LiveGuest(guest)) == 0)
  {
    LDR(host, PPC_REG, CTX_OFF(steady_hosts) + SteadyIndex(guest) * 4);
    return;
  }

  const Facts facts = GetFacts(guest);
  const Reg reg = ReadGuest(guest, R0);
  if (facts.area == area || trap)
  {
    EmitHostAddress(host, reg, area);
    return;
  }
  EmitRamCheck(reg, area, aligned && !facts.aligned, access_pc);
  EmitCheckedHostAddress(host, reg, area);
  SetFacts(guest, {area, aligned || facts.aligned});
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
  if ((m_ppc_state.feature_flags & FEATURE_FLAG_PERFMON) != 0 && cycles != 0)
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
  int index = -1;
  u16 furthest = 0;
  for (u32 k = 0; k < m_bases.size(); ++k)
  {
    if (m_bases[k].pinned)
      continue;
    const u16 next = m_bases[k].guest < 0 ? NEVER : NextBaseUse(static_cast<u32>(m_bases[k].guest));
    if (index < 0 || next > furthest)
    {
      index = static_cast<int>(k);
      furthest = next;
    }
  }
  if (index < 0 || furthest < NextBaseUse(guest))
    return -1;
  ReleaseBase(index);
  return index;
}

// Before the register is used for something else.
void JitArm11::ReleaseBase(int index)
{
  if (m_bases[index].guest == GATHER_PIPE_BASE)
  {
    if (m_regs.pipe_dirty)
      STR(BASE_REGS[index], PPC_REG, PPCSTATE_OFF(gather_pipe_ptr));
    m_regs.pipe_base = -1;
    m_regs.pipe_dirty = false;
  }
  m_bases[index] = {};
}

int JitArm11::UseBase(u32 guest, Target area, bool trap)
{
  if (const int found = FindBase(guest); found >= 0)
    return found;
  if (m_info->base_uses < 2)
    return -1;
  const int index = AllocateBase(guest);
  if (index < 0)
    return -1;
  EmitBaseLookup(BASE_REGS[index], guest, area, m_base_regions[m_info->base_region].aligned,
                 js.compilerPC, trap);
  m_bases[index].guest = static_cast<s8>(guest);
  m_bases[index].area = IsConstant(guest) ? FindRamArea(ConstantValue(guest)) : area;
  return index;
}

void JitArm11::MoveBase(int index, s32 offset)
{
  if (offset != 0)
    ADDI2R(BASE_REGS[index], BASE_REGS[index], static_cast<u32>(offset), R1);
}

void JitArm11::ForgetBase(u32 guest)
{
  if (const int index = FindBase(guest); index >= 0)
    m_bases[index] = {};
}

// Before something that doesn't keep r12 and lr: forgets the bases that have no more uses.
void JitArm11::ForgetUnusedBases()
{
  for (u32 k = 0; k < m_bases.size(); ++k)
  {
    const HostBase& base = m_bases[k];
    if (base.guest >= 0 && !base.pinned && NextBaseUse(static_cast<u32>(base.guest)) == NEVER)
      ReleaseBase(static_cast<int>(k));
  }
}

void JitArm11::ForgetBases()
{
  for (u32 k = 0; k < m_bases.size(); ++k)
    ReleaseBase(static_cast<int>(k));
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

void JitArm11::EmitSteadyGuestUpdates(u32 resume_pc, u32 cycles)
{
  m_steady_unchecked |= m_steady_written & ~m_steady;
  for (u32 index = 0; index < STEADY_GUESTS.size(); ++index)
  {
    if (((m_steady & m_steady_written) >> index & 1) == 0)
      continue;
    const u32 guest = STEADY_GUESTS[index];
    const Facts facts = GetFacts(guest);
    const bool is_known = facts.area == Target::MEM1 && facts.aligned;
    if (is_known && guest == 1)
      continue;
    const Reg reg = ReadGuestOnce(guest, R0);
    if (!is_known)
    {
      // C++ gets to know that from UpdateSteadyGuests.
      const RamArea& ram = GetRamArea(Target::MEM1);
      CMP(reg, Operand2::Imm(ram.address + ram.size));
      TST(reg, Operand2::Imm(3), CC_LT);
      const SlowBranch lost = BranchToSlow(CC_NE);
      AddFarCode(lost.branch, [this, regs = lost.regs, compares = m_compares, resume_pc, cycles] {
        EmitPendingCompares(compares, regs);
        EmitSlowExit(regs, resume_pc, cycles);
      });
    }
    if (guest != 1)
    {
      EmitHostAddress(R1, reg, Target::MEM1);
      STR(R1, PPC_REG, CTX_OFF(steady_hosts) + static_cast<s32>(index * 4));
    }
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
    m_steady = 0;
    return;
  }
  for (u32 index = 0; index < STEADY_GUESTS.size(); ++index)
  {
    const u32 bit = 1U << index;
    const u32 address = m_ppc_state.gpr[STEADY_GUESTS[index]];
    const bool is_steady = FindRamArea(address) == Target::MEM1 && (address & 3) == 0;
    if (is_steady)
      m_context.steady_hosts[index] = address + ram.host_offset;
    if (is_steady == ((m_steady & bit) != 0))
      continue;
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
      if ((m_steady_unchecked & bit) != 0)
        m_clear_requested = true;
    }
  }
}

// --- Loops ---

// Before the first round: the registers the loop uses most get loaded, and the host addresses for
// two of the base registers that only move by constants looked up. Every round ends with these in
// the same places (EmitLoopBack). If accesses can't find out themselves whether such a base
// register's address is right, that's checked here.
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
  u64 values_read = 0;  // for something else than the address of a memory access with a base
  u64 no_base = 0;
  u32 odd_moves = 0;  // guests that move by something else than multiples of 4
  u32 pipe_writes = 0;
  u32 gqrs_written = 0;
  for (u32 i = 0; i <= m_loop_end; ++i)
  {
    const PPCAnalyst::CodeOp& op = m_code_buffer[i];
    const OpInfo& info = m_op_info[i];
    if (info.hooked)
      return;  // m_loop_entry stays unset: the branches back are normal exits
    if (op.skip)
      continue;
    for (u64 rest = info.effects.in.regs & LIVE_GUESTS; rest != 0; rest &= rest - 1)
      ++uses[std::countr_zero(rest)];
    for (u64 rest = info.effects.out.regs & LIVE_GUESTS; rest != 0; rest &= rest - 1)
      ++uses[std::countr_zero(rest)];
    written |= info.effects.out.regs & LIVE_GUESTS;
    values_read |= info.base_region != 0 && ReadsOnlyAddress(op.inst) ?
                       info.effects.in.regs & ~LiveGuest(op.inst.RA) :
                       info.effects.in.regs;
    gqrs_written |= WrittenGQRs(op.inst);
    for (u64 rest = info.effects.out.regs & LIVE_GPRS; rest != 0; rest &= rest - 1)
    {
      const u32 guest = static_cast<u32>(std::countr_zero(rest));
      if (!IsBaseUpdate(op.inst, guest))
        no_base |= LiveGuest(guest);
      else if ((BaseUpdateOffset(op.inst) & 3) != 0)
        odd_moves |= 1U << guest;
    }
    if (info.target == Target::GatherPipe)
      ++pipe_writes;
    if (info.base_region != 0)
    {
      const u32 ra = op.inst.RA;
      LoopBase& base = loop_bases[ra];
      if (base.accesses++ == 0)
        base.first_access = op.address;
      base.area = IsSteady(ra) ? Target::MEM1 : info.target;
      base.aligned |= m_base_regions[info.base_region].aligned;
      if (!IsRamArea(base.area))
        no_base |= LiveGuest(ra);
      if (info.base_again)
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

  // Values that come into a round from the previous one (or from before the loop).
  const auto load_values = [&](u64 guests) {
    for (u32 k = 0; k < CACHE_REGS.size(); ++k)
    {
      if (m_cache_guest[k] >= 0)
        continue;
      u32 best = GUEST_COUNT;
      for (u32 guest = 0; guest < GUEST_COUNT; ++guest)
      {
        if ((guests & LiveGuest(guest)) != 0 && m_first_read.guests[guest] <= m_loop_end &&
            m_regs.host[guest] < 0 && uses[guest] != 0 &&
            (best == GUEST_COUNT || uses[guest] > uses[best]))
        {
          best = guest;
        }
      }
      if (best == GUEST_COUNT)
        break;
      LDR(CACHE_REGS[k], PPC_REG, GuestOffset(best));
      m_cache_guest[k] = static_cast<s8>(best);
      m_regs.host[best] = static_cast<s8>(k);
      m_regs.loaded |= LiveGuest(best);
    }
  };
  // (What's only read for addresses can do without the value, if its base gets a register.)
  load_values(values_read | written);

  // The most used bases first. What isn't checked here is checked in every round.
  LockCacheRegs();
  while (CanUseFastMemory())
  {
    u32 best = 0;
    for (u32 guest = 1; guest < 32; ++guest)
    {
      if ((no_base & LiveGuest(guest)) == 0 && !IsConstant(guest) &&
          loop_bases[guest].accesses > loop_bases[best].accesses)
      {
        best = guest;
      }
    }
    HostBase* const unused = m_bases[0].guest < 0 ? &m_bases[0] :
                             m_bases[1].guest < 0 ? &m_bases[1] :
                                                    nullptr;
    // The gather pipe's pointer is worth more: without a register for it, every write has to load
    // and to store it.
    if (unused && pipe_writes != 0 && pipe_writes * 2 >= loop_bases[best].accesses)
    {
      pipe_writes = 0;
      m_regs.pipe_base = static_cast<s8>(unused - m_bases.data());
      LDR(BASE_REGS[m_regs.pipe_base], PPC_REG, PPCSTATE_OFF(gather_pipe_ptr));
      *unused = {.guest = GATHER_PIPE_BASE, .pinned = true};
      continue;
    }
    if (best == 0)
      break;
    no_base |= LiveGuest(best);
    const LoopBase& base = loop_bases[best];
    const bool aligned = base.aligned && ((odd_moves >> best) & 1) == 0;
    const bool trap = CanTrap(base.area);
    if (unused)
    {
      EmitBaseLookup(BASE_REGS[unused - m_bases.data()], best, base.area, aligned,
                     base.first_access, trap);
      *unused = {.guest = static_cast<s8>(best), .pinned = true, .area = base.area};
      if (((values_read | written) & LiveGuest(best)) == 0)
      {
        ReleaseCacheReg(best);
        uses[best] = 0;
      }
    }
    else if (!trap && GetFacts(best).area != base.area)
    {
      EmitRamCheck(ReadGuest(best, R0), base.area, aligned, base.first_access);
      SetFacts(best, {base.area, aligned});
    }
  }

  load_values(~0ULL);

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
  if (m_regs.pipe_base != entry.pipe_base)
  {
    if (m_regs.pipe_dirty)
      STR(BASE_REGS[m_regs.pipe_base], PPC_REG, PPCSTATE_OFF(gather_pipe_ptr));
    if (entry.pipe_base >= 0)
      LDR(BASE_REGS[entry.pipe_base], PPC_REG, PPCSTATE_OFF(gather_pipe_ptr));
  }

  // What has no place in a register at the loop entry goes to PowerPCState.
  EmitGuestStores(m_regs, m_regs.dirty & live.regs & ~entry.loaded);

  // Values that are in the wrong register, once theirs is free.
  std::array<s8, CACHE_REGS.size()> cache_guest = m_cache_guest;
  u64 to_place = 0;
  u64 to_load = 0;
  for (u64 rest = entry.loaded; rest != 0; rest &= rest - 1)
  {
    const u32 guest = static_cast<u32>(std::countr_zero(rest));
    const u64 bit = LiveGuest(guest);
    if ((m_regs.loaded & bit) == 0)
      to_load |= bit;
    else if (m_regs.host[guest] != entry.host[guest])
      to_place |= bit;
  }
  const auto place = [&](u32 guest) {
    MOV(CACHE_REGS[entry.host[guest]], Op(CACHE_REGS[m_regs.host[guest]]));
    cache_guest[m_regs.host[guest]] = -1;
    to_place &= ~LiveGuest(guest);
  };
  while (to_place != 0)
  {
    bool progress = false;
    for (u64 rest = to_place; rest != 0; rest &= rest - 1)
    {
      const u32 guest = static_cast<u32>(std::countr_zero(rest));
      const s8 occupant = cache_guest[entry.host[guest]];
      if (occupant >= 0 && (to_place & LiveGuest(static_cast<u32>(occupant))) != 0)
        continue;
      place(guest);
      progress = true;
    }
    if (progress)
      continue;
    // A cycle: one of its values goes by way of PowerPCState.
    const u32 guest = static_cast<u32>(std::countr_zero(to_place));
    EmitGuestStores(m_regs, LiveGuest(guest));
    cache_guest[m_regs.host[guest]] = -1;
    to_place &= ~LiveGuest(guest);
    to_load |= LiveGuest(guest);
  }
  for (u64 rest = to_load; rest != 0; rest &= rest - 1)
  {
    const u32 guest = static_cast<u32>(std::countr_zero(rest));
    const Reg reg = CACHE_REGS[entry.host[guest]];
    if ((m_regs.loaded & LiveGuest(guest)) == 0 && IsConstant(guest))
      MOVI2R(reg, m_regs.value[guest]);
    else
      LDR(reg, PPC_REG, GuestOffset(guest));
  }

  EmitLoopBackFPRs(live);

  // Bases that got lost on the way (an interpreter call changed their registers). Those have only
  // moved by constants, so what's known at the entry, if anything, is still true.
  for (u32 k = 0; k < BASE_REGS.size(); ++k)
  {
    const HostBase& wanted = m_loop_bases[k];
    if (wanted.guest < 0 || wanted.guest == GATHER_PIPE_BASE || m_bases[k].guest == wanted.guest)
      continue;
    const RegState regs = std::exchange(m_regs, m_loop_regs);
    const u32 locked = std::exchange(m_cache_locked, 0);
    LockCacheRegs();
    EmitBaseLookup(BASE_REGS[k], static_cast<u32>(wanted.guest), wanted.area, false, js.blockStart,
                   CanTrap(wanted.area));
    m_cache_locked = locked;
    m_regs = regs;
  }

  EmitSubtractCycles(cycles);
  // Goes around while the timing slice lasts, even if the block was destroyed in the meantime: its
  // code stays until the next block is compiled.
  B(m_loop_entry, CC_GT);
  AddFarCode(B(), [this, regs = m_loop_regs, live, address = js.blockStart] {
    EmitExitStores(regs, live);
    EmitDispatch(address);
  });
}
