// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Where JitArm11 keeps FPRs while a block runs: in d3-d14, as singles if that's what they are.
//
// Nothing in PowerPC code says whether an FPR has a single or a double, and both are used. So
// PowerPCState has room for either, and a mask that says which one counts (PowerPC::PairedSingles).
// A block is compiled for the formats that it finds there when it runs first. Its entry makes sure
// that the FPRs have those it relies on. From there on, the code knows them: RegState has what the
// block's own stores change.
//
// If the entry finds something else, C++ stores the value in the other format (RepairFormats). When
// that isn't possible, or happens too often, the block is compiled again for what's there now. If
// that doesn't last either, it looks at the format of these FPRs where it needs them, and computes
// with doubles.

#include <algorithm>
#include <array>
#include <bit>
#include <initializer_list>
#include <utility>

#include "Common/Assert.h"
#include "Common/CommonTypes.h"
#include "Core/CoreTiming.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/JitArm11/JitArm11Offsets.h"
#include "Core/PowerPC/PPCAnalyst.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/System.h"

using namespace Arm11Gen;
using namespace JitArm11Offsets;

namespace
{
// d8-d14 first: calls keep them.
constexpr std::array<u8, 12> ALLOCATION_ORDER = {8, 9, 10, 11, 12, 13, 14, 3, 4, 5, 6, 7};

constexpr s32 FPR_DOUBLES = PPCSTATE_OFF(ps.doubles);

// After so many repairs in a short time, a block is compiled again, and after so many of these
// changes for both formats.
constexpr u32 MAX_REPAIRS = 8;
constexpr u32 MAX_CHANGES = 4;
constexpr u32 MAX_RETRY_SHIFT = 6;

// Whether the instruction computes with doubles, even if its operands are singles.
bool ComputesWithDoubles(UGeckoInstruction inst)
{
  if (inst.OPCD != 63)
    return false;
  const u32 op = inst.SUBOP5;
  return op == 18 || op == 20 || op == 21 || op >= 25;
}

// Whether the instruction computes with singles, and takes longer if an operand is a double: single
// arithmetic, and all of paired singles but the loads and stores.
bool ComputesWithSingles(UGeckoInstruction inst)
{
  if (inst.OPCD != 4)
    return inst.OPCD == 59;
  constexpr u32 LOAD = 6;
  constexpr u32 STORE = 7;
  const u32 op = inst.SUBOP6 & 31;
  return op != LOAD && op != STORE;
}

// Whether the bits of its operands that a single has no room for matter to the instruction, even in
// a NaN: that's what fctiw puts its integer in.
bool NeedsAllBits(UGeckoInstruction inst)
{
  switch (inst.OPCD)
  {
  case 4:   // paired singles
  case 52:  // stfs
  case 53:  // stfsu
  case 59:  // arithmetic with singles
  case 60:  // psq_st
  case 61:  // psq_stu
    return false;
  case 31:
    return inst.SUBOP10 != 663 && inst.SUBOP10 != 695;  // stfsx, stfsux
  case 63:
    // fcmpu, fcmpo, frsp, fctiw and fctiwz
    return inst.SUBOP10 != 0 && inst.SUBOP10 != 32 && inst.SUBOP10 != 12 && inst.SUBOP10 != 14 &&
           inst.SUBOP10 != 15;
  default:
    return true;
  }
}

// Returns false if that's not possible.
bool MakeSingle(PowerPC::PairedSingles* ps, u32 fpr, u32 exact_operands)
{
  const bool is_exact = ((exact_operands >> fpr) & 1) != 0;
  return is_exact ? ps->MakePS0Single(fpr) : ps->MakePS0SingleOperand(fpr);
}

// Calls the function with parts of the mask that are immediates for ARM instructions, as few as
// possible.
template <typename F>
void ForEachImmediate(u32 mask, F&& function)
{
  while (mask != 0)
  {
    const u32 part = mask & (0xFFU << (std::countr_zero(mask) & ~1));
    function(part);
    mask &= ~part;
  }
}

u32 CountImmediates(u32 mask)
{
  u32 count = 0;
  ForEachImmediate(mask, [&count](u32) { ++count; });
  return count;
}
}  // namespace

void JitArm11::InitFPRCache()
{
  m_fpr_cache_guest.fill(-1);
  m_fpr_last_use.fill(0);
  m_fpr_cache_locked = 0;
  m_gqr_checked = 0;
  m_checked_fprs = 0;
  const auto it = m_format_notes.find(js.blockStart);
  const FormatNotes notes = it != m_format_notes.end() ? it->second : FormatNotes{};
  m_mixed_fprs = notes.mixed;

  FindSingleOperands();
  auto& ps = m_ppc_state.ps;
  if (m_ppc_state.msr.FP)
  {
    // If one of these is a double now, it's most likely something unusual that the interpreter has
    // just left there.
    for (u32 rest = m_single_operands & ps.doubles & ~notes.given_up; rest != 0; rest &= rest - 1)
      MakeSingle(&ps, static_cast<u32>(std::countr_zero(rest)), m_exact_operands);
  }
  m_entry_doubles = ps.doubles;
}

// The FPRs from before the block that instructions for singles compute with.
void JitArm11::FindSingleOperands()
{
  m_single_operands = 0;
  m_exact_operands = 0;
  u32 written = 0;
  for (u32 i = 0; i < code_block.m_num_instructions; ++i)
  {
    if (m_code_buffer[i].skip)
      continue;
    const UGeckoInstruction inst = m_code_buffer[i].inst;
    const OpInfo& info = m_op_info[i];
    const u64 halves = info.effects.in.fprs;
    // (To get at ps1 in a register, ps0 has to be a single, too.)
    const u32 in = static_cast<u32>(halves | (halves >> 32)) & ~written;
    if (ComputesWithSingles(inst))
      m_single_operands |= in;
    else if (NeedsAllBits(inst))
      m_exact_operands |= in;
    if (!info.conditional)
      written |= static_cast<u32>(info.effects.out.fprs);
  }
  m_exact_operands &= m_single_operands;
}

// --- Allocation ---

// A D register for a value of the FPR: a free one, or that of the FPR that's read furthest from
// here, which goes back to PowerPCState. Of several free ones, it's the one whose last use is the
// longest ago: the scheduler can't move the new value's instructions in front of that.
u32 JitArm11::AllocateFPReg(u32 fpr)
{
  int best = -1;
  u32 best_rank = 0;
  for (const u8 dreg : ALLOCATION_ORDER)
  {
    if ((m_fpr_cache_locked >> dreg) & 1)
      continue;
    const s8 old = m_fpr_cache_guest[dreg];
    // Registers that nothing needs any more are as good as free.
    u32 rank = 3 * NEVER;
    if (old >= 0)
    {
      rank = NextFPRRead(static_cast<u32>(old));
      if (rank == NEVER &&
          (!IsFPRDirty(static_cast<u32>(old)) ||
           !IsFPRLive(HalvesOf(GetForm(static_cast<u32>(old)), static_cast<u32>(old)))))
      {
        rank = 3 * NEVER;
      }
    }
    if (best < 0 || rank > best_rank ||
        (rank == best_rank && m_fpr_last_use[dreg] < m_fpr_last_use[best]))
    {
      best = dreg;
      best_rank = rank;
    }
  }
  ASSERT(best >= 0);
  // In a loop, a value that has to be back in its place at the end is best put there now.
  if (m_in_loop && m_loop_regs.fpr_host[fpr] >= 0 && m_regs.fpr_host[fpr] < 0)
  {
    const s8 home = m_loop_regs.fpr_host[fpr];
    const s8 old = m_fpr_cache_guest[home];
    if (((m_fpr_cache_locked >> home) & 1) == 0 &&
        (old < 0 || NextFPRRead(static_cast<u32>(old)) > NextFPRRead(fpr)))
    {
      best = home;
    }
  }

  if (const s8 old = m_fpr_cache_guest[best]; old >= 0)
  {
    const LiveSet halves = {0, LivePS(static_cast<u32>(old))};
    if (IsNeeded(halves))
      FlushFPRs(halves.fprs);
    ReleaseFPR(static_cast<u32>(old));
  }
  LockFPReg(best);
  return static_cast<u32>(best);
}

void JitArm11::ReleaseFPR(u32 fpr)
{
  const s8 dreg = m_regs.fpr_host[fpr];
  if (dreg < 0)
    return;
  m_fpr_cache_guest[dreg] = -1;
  m_fpr_cache_locked &= ~(1U << dreg);
  m_regs.fpr_host[fpr] = -1;
  m_regs.fpr_form[fpr] = FPForm::None;
  m_regs.fpr_dirty &= ~(1U << fpr);
}

void JitArm11::SetFPReg(u32 fpr, u32 dreg, FPForm form)
{
  m_fpr_cache_guest[dreg] = static_cast<s8>(fpr);
  m_regs.fpr_host[fpr] = static_cast<s8>(dreg);
  m_regs.fpr_form[fpr] = form;
}

// --- Operands ---

bool JitArm11::IsDoubleOperand(u32 fpr)
{
  const FPForm form = GetForm(fpr);
  if (IsSingleForm(form))
    return false;
  // (If PowerPCState has a single, LoadDouble has only converted it.)
  if (form == FPForm::Double && IsFPRDirty(fpr))
    return true;
  return UseFormat(m_regs, fpr) != FPFormat::Single;
}

void JitArm11::EmitLoadAnyAsDouble(const RegState& regs, u32 fpr, u32 half, u32 dreg)
{
  const FPFormat format = half == 1 ? FPFormat::Single : UseFormat(regs, fpr);
  const u32 single = HalfReg(dreg, 0);
  if (format == FPFormat::Single)
  {
    VLDR_S(single, PPC_REG, SingleOffset(fpr, half));
    VCVT_D_from_S(dreg, single);
    return;
  }
  if (format == FPFormat::Unknown)
    LDR(R3, PPC_REG, FPR_DOUBLES);
  VLDR_D(dreg, PPC_REG, PS0DoubleOffset(fpr));
  if (format == FPFormat::Unknown)
  {
    TST(R3, Operand2::Imm(1U << fpr));
    VLDR_S(single, PPC_REG, SingleOffset(fpr, 0), CC_EQ);
    VCVT_D_from_S(dreg, single, CC_EQ);
  }
}

u32 JitArm11::EmitReadStateFPR(const RegState& regs, u32 fpr, u32 half, u32 scratch)
{
  const FPForm form = regs.fpr_form[fpr];
  const u32 dreg = static_cast<u32>(regs.fpr_host[fpr]);
  if (form == FPForm::Double && half == 0)
    return dreg;
  if (IsSingleForm(form) && (half == 0 || HasPS1(form)))
    VCVT_D_from_S(scratch, HalfReg(dreg, form == FPForm::Pair ? half : 0));
  else
    EmitLoadAnyAsDouble(regs, fpr, half, scratch);
  return scratch;
}

void JitArm11::LoadSingle(u32 fpr)
{
  const FPForm form = GetForm(fpr);
  if (IsSingleForm(form))
  {
    LockFPR(fpr);
    return;
  }
  [[maybe_unused]] const FPFormat format = UseFormat(m_regs, fpr);
  DEBUG_ASSERT(format == FPFormat::Single && !IsFPRDirty(fpr));
  // (It may be there as a double that LoadDouble converted.)
  ReleaseFPR(fpr);
  const u32 dreg = AllocateFPReg(fpr);
  VLDR_S(HalfReg(dreg, 0), PPC_REG, SingleOffset(fpr, 0));
  SetFPReg(fpr, dreg, FPForm::Single);
}

void JitArm11::LoadPair(u32 fpr)
{
  const FPForm form = GetForm(fpr);
  if (HasPS1(form))
  {
    LockFPR(fpr);
    return;
  }
  if (form == FPForm::Single)
  {
    LockFPR(fpr);
    VLDR_S(HalfReg(static_cast<u32>(m_regs.fpr_host[fpr]), 1), PPC_REG, SingleOffset(fpr, 1));
    m_regs.fpr_form[fpr] = FPForm::Pair;
    return;
  }
  [[maybe_unused]] const FPFormat format = UseFormat(m_regs, fpr);
  DEBUG_ASSERT(format == FPFormat::Single && !IsFPRDirty(fpr));
  const u32 dreg = DestFPR(fpr);
  VLDR_D(dreg, PPC_REG, SingleOffset(fpr, 0));
  SetFPReg(fpr, dreg, FPForm::Pair);
}

void JitArm11::LoadDouble(u32 fpr)
{
  const FPForm form = GetForm(fpr);
  if (form == FPForm::Double)
  {
    LockFPR(fpr);
    return;
  }
  // Worth converting for good if the next one to read it needs a double too, and PowerPCState has
  // the single.
  const u16 next = NextFPRRead(fpr);
  const bool convert = ComputesWithDoubles(js.op->inst) && next < code_block.m_num_instructions &&
                       ComputesWithDoubles(m_code_buffer[next].inst);
  if (IsSingleForm(form))
  {
    LockFPR(fpr);
    if (!convert || IsFPRDirty(fpr))
      return;
    const u32 dreg = static_cast<u32>(m_regs.fpr_host[fpr]);
    VCVT_D_from_S(dreg, HalfReg(dreg, 0));
    m_regs.fpr_form[fpr] = FPForm::Double;
    return;
  }
  if (!convert && !IsDoubleOperand(fpr))
  {
    LoadSingle(fpr);
    return;
  }
  const u32 dreg = AllocateFPReg(fpr);
  EmitLoadAnyAsDouble(m_regs, fpr, 0, dreg);
  SetFPReg(fpr, dreg, FPForm::Double);
}

u32 JitArm11::DoubleReg(u32 fpr, u32 scratch)
{
  if (GetForm(fpr) == FPForm::Double)
    return static_cast<u32>(m_regs.fpr_host[fpr]);
  VCVT_D_from_S(scratch, SingleReg(fpr));
  return scratch;
}

// --- Results ---

void JitArm11::KeepPS1(u32 fpr)
{
  if (!HasPS1(GetForm(fpr)) || !IsFPRDirty(fpr) || !IsFPRLive(LivePS1(fpr)))
    return;
  FormatChanges none;
  EmitFPRStore(m_regs, fpr, LivePS1(fpr), &none);
}

u32 JitArm11::DestFPR(u32 fpr)
{
  if (m_regs.fpr_host[fpr] < 0)
    return AllocateFPReg(fpr);
  LockFPR(fpr);
  return static_cast<u32>(m_regs.fpr_host[fpr]);
}

u32 JitArm11::DestFPRExcept(u32 fpr, std::initializer_list<u32> sregs)
{
  const s8 dreg = m_regs.fpr_host[fpr];
  if (dreg < 0)
    return AllocateFPReg(fpr);
  LockFPR(fpr);
  for (const u32 sreg : sregs)
  {
    if (sreg / 2 == static_cast<u32>(dreg))
      return AllocateFPReg(fpr);
  }
  return static_cast<u32>(dreg);
}

u32 JitArm11::DestFPRWithCopy(u32 dest, u32 source, bool pair, std::initializer_list<u32> sregs)
{
  const u32 from = static_cast<u32>(m_regs.fpr_host[source]);
  const FPForm form = GetForm(source);
  bool in_place = true;
  for (const u32 sreg : sregs)
    in_place &= sreg / 2 != from;
  if (dest != source)
  {
    // The register can change its owner if this was the last use of what it has.
    in_place &=
        NextFPRRead(source) == NEVER && (!IsFPRDirty(source) || !IsFPRLive(HalvesOf(form, source)));
  }
  const u32 dreg = in_place ? from : DestFPRExcept(dest, sregs);
  if (in_place && dest != source)
  {
    ReleaseFPR(source);
    LockFPReg(dreg);
  }
  if (!in_place && (form == FPForm::Double || (form == FPForm::Pair && pair)))
  {
    VMOV_D(dreg, from);
    return dreg;
  }
  if (!in_place)
    VMOV_S(HalfReg(dreg, 0), HalfReg(from, 0));
  if (pair && form == FPForm::Duplicate)
    VMOV_S(HalfReg(dreg, 1), HalfReg(from, 0));
  return dreg;
}

// The FPR has a new value, in this register: ps0, or both halves, according to the form.
void JitArm11::FinishFPR(u32 fpr, u32 dreg, FPForm form)
{
  if (m_regs.fpr_host[fpr] != static_cast<s8>(dreg))
  {
    ReleaseFPR(fpr);
    LockFPReg(dreg);
  }
  SetFPReg(fpr, dreg, form);
  // If nobody reads the value, there's no need to store it.
  if (IsFPRLive(HalvesOf(form, fpr)))
    m_regs.fpr_dirty |= 1U << fpr;
  else
    m_regs.fpr_dirty &= ~(1U << fpr);
}

void JitArm11::FinishLoadedDouble(u32 fpr, u32 dreg)
{
  ReleaseFPR(fpr);
  FormatChanges changes;
  AddFormatChange(m_regs, fpr, FPFormat::Single, &changes);
  EmitFormatChanges(changes);
  constexpr u32 SINGLE_REG = 5;
  constexpr u32 COPY_REG = 1;
  VCVT_S_from_D(SINGLE_REG, dreg);
  VCVT_D_from_S(COPY_REG, SINGLE_REG);
  VSTR_S(SINGLE_REG, PPC_REG, SingleOffset(fpr, 0));
  // (This compares the bits, not the values: subnormal doubles count as 0 there.)
  VMOV_D_to_RR(R0, R1, dreg);
  VMOV_D_to_RR(R2, R3, COPY_REG);
  CMP(R0, Op(R2));
  CMP(R1, Op(R3), CC_EQ);
  const FixupBranch differs = B(CC_NE);
  AddFarCode(differs, [this, fpr, dreg, done = MarkReturnPoint()] {
    VSTR_D(dreg, PPC_REG, PS0DoubleOffset(fpr));
    EmitFormatChanges({.to_double = 1U << fpr});
    B(done);
  });
  ForgetFormats(1U << fpr);
}

// --- Formats ---

JitArm11::FPFormat JitArm11::PeekFormat(const RegState& regs, u32 fpr) const
{
  const u32 bit = 1U << fpr;
  if ((regs.fpr_single & bit) != 0)
    return FPFormat::Single;
  if ((regs.fpr_double & bit) != 0)
    return FPFormat::Double;
  if ((regs.fpr_unknown & bit) != 0 || (m_checked_fprs & bit) == 0)
    return FPFormat::Unknown;
  return (m_entry_doubles & bit) != 0 ? FPFormat::Double : FPFormat::Single;
}

JitArm11::FPFormat JitArm11::UseFormat(const RegState& regs, u32 fpr)
{
  const u32 bit = 1U << fpr;
  if (((regs.fpr_single | regs.fpr_double | regs.fpr_unknown) & bit) == 0)
    m_checked_fprs |= bit & ~m_mixed_fprs;
  return PeekFormat(regs, fpr);
}

void JitArm11::AddFormatChange(const RegState& regs, u32 fpr, FPFormat format,
                               FormatChanges* changes)
{
  const u32 bit = 1U << fpr;
  // If it's what the FPR had when the block was compiled, having that checked at the entry is
  // better than storing the mask again.
  const bool may_check = ((m_entry_doubles & bit) != 0) == (format == FPFormat::Double);
  if ((may_check ? UseFormat(regs, fpr) : PeekFormat(regs, fpr)) == format)
    return;
  (format == FPFormat::Double ? changes->to_double : changes->to_single) |= bit;
}

void JitArm11::EmitFormatChanges(const FormatChanges& changes)
{
  if ((changes.to_single | changes.to_double) == 0)
    return;
  LDR(R3, PPC_REG, FPR_DOUBLES);
  ForEachImmediate(changes.to_single, [this](u32 part) { BIC(R3, R3, Operand2::Imm(part)); });
  ForEachImmediate(changes.to_double, [this](u32 part) { ORR(R3, R3, Operand2::Imm(part)); });
  STR(R3, PPC_REG, FPR_DOUBLES);
}

void JitArm11::ApplyFormatChanges(RegState* regs, const FormatChanges& changes)
{
  const u32 unchanged = ~(changes.to_single | changes.to_double);
  regs->fpr_single = (regs->fpr_single & unchanged) | changes.to_single;
  regs->fpr_double = (regs->fpr_double & unchanged) | changes.to_double;
  regs->fpr_unknown &= unchanged;
}

void JitArm11::ForgetFormats(u32 fprs)
{
  m_regs.fpr_single &= ~fprs;
  m_regs.fpr_double &= ~fprs;
  m_regs.fpr_unknown |= fprs;
}

void JitArm11::NoteExitFormats(const RegState& regs, u64 halves, JitBlock::LinkData* link)
{
  // What the exit stores comes on top of what the block has changed before.
  u32 stored_doubles = 0;
  const u32 stored = regs.fpr_dirty & static_cast<u32>(halves);
  for (u32 rest = stored; rest != 0; rest &= rest - 1)
  {
    const u32 fpr = static_cast<u32>(std::countr_zero(rest));
    if (regs.fpr_form[fpr] == FPForm::Double)
      stored_doubles |= 1U << fpr;
  }
  const u32 unchanged = ~(stored | regs.fpr_single | regs.fpr_double | regs.fpr_unknown);
  link->known_fprs = ~regs.fpr_unknown | stored;
  link->double_fprs = stored_doubles | (regs.fpr_double & ~stored) | (m_entry_doubles & unchanged);
  m_exit_formats.push_back({js.curBlock->linkData.size(), unchanged});
}

void JitArm11::EmitSingleGuard(u32 fprs, u32 resume_pc, u32 cycles)
{
  u32 guarded = 0;
  for (u32 rest = fprs; rest != 0; rest &= rest - 1)
  {
    const u32 fpr = static_cast<u32>(std::countr_zero(rest));
    const u16 next = NextFPRRead(fpr);
    // (Next comes something in an earlier round if that's the end of a loop.)
    if (next <= m_op_index || next >= code_block.m_num_instructions)
      continue;
    if (ComputesWithSingles(m_code_buffer[next].inst))
      guarded |= 1U << fpr;
  }
  if (guarded == 0)
    return;

  LDR(R3, PPC_REG, FPR_DOUBLES);
  EmitTestAny(R3, guarded);
  const SlowBranch leaves = BranchToSlow(CC_NE);
  AddFarCode(leaves.branch, [this, regs = leaves.regs, compares = m_compares, resume_pc, cycles] {
    EmitPendingCompares(compares, regs);
    EmitExit(regs, resume_pc, cycles, LIVE_ALL);
  });
  ApplyFormatChanges(&m_regs, {.to_single = guarded});
}

// NE if one of these bits is set.
void JitArm11::EmitTestAny(Reg reg, u32 mask)
{
  Cond cond = CC_AL;
  ForEachImmediate(mask, [this, reg, &cond](u32 part) {
    TST(reg, Operand2::Imm(part), std::exchange(cond, CC_EQ));
  });
}

// --- The block's entry ---

void JitArm11::ReserveEntry()
{
  u64 halves = 0;
  for (u32 i = 0; i < code_block.m_num_instructions; ++i)
    halves |= m_op_info[i].effects.in.fprs | m_op_info[i].effects.out.fprs;
  // Any FPRs that get checked are among these, and don't need more immediates.
  const u32 parts = CountImmediates(static_cast<u32>(halves | (halves >> 32)));
  const u32 check_words = parts != 0 ? 2 + 2 * parts : 0;
  // Most time without instructions is spent waiting for the L1 cache. If the entry, as it most
  // likely turns out, is at the start of a cache line, the block needs fewer of them.
  const u32 usual_words = 1 + (parts != 0 ? 2 + parts : 0);
  const u32 used = static_cast<u32>(reinterpret_cast<uintptr_t>(GetCodePtr()) / sizeof(u32)) +
                   (1 + check_words - usual_words);
  const u32 padding = (0 - used) % (CACHE_LINE_SIZE / sizeof(u32));
  for (u32 i = 0; i < padding + 1 + check_words; ++i)
    Write32(NOP_INSTRUCTION);
}

void JitArm11::EmitEntry(JitBlock* b)
{
  b->checked_fprs = m_checked_fprs;
  b->double_fprs = m_checked_fprs & m_entry_doubles;
  b->single_operands = m_checked_fprs & m_single_operands & ~m_entry_doubles;
  b->double_operands = m_single_operands & (b->double_fprs | m_mixed_fprs);
  b->exact_operands = m_exact_operands;
  NoteDoubles(js.blockStart, b->double_operands | m_mixed_fprs);
  b->loops = m_loop_end != NO_LOOP;
  for (const ExitFormats& formats : m_exit_formats)
    b->linkData[formats.link].known_fprs &= ~formats.unchanged_fprs | m_checked_fprs;

  u32 words = 1;
  const u8* const failed = GetCodePtr();
  if (m_checked_fprs != 0)
  {
    BL(m_repair_formats);
    Write32(js.blockStart);
    Write32(b->checked_fprs);
    Write32(b->double_fprs);
    Write32(b->checked_fprs & (b->exact_operands | ~b->single_operands));
    B(b->checked_entry);
    words += 2 + CountImmediates(b->double_fprs) + CountImmediates(b->checked_fprs);
  }
  if (HasWriteFailed())
    return;

  // Everything else goes right in front of the main path.
  u8* const code_ptr = GetWritableCodePtr();
  u8* const code_end = GetWritableCodeEnd();
  u8* const entry = b->checked_entry - words * sizeof(u32);
  ASSERT(entry >= b->near_begin + sizeof(BlockHeader));
  SetCodePtr(entry, b->checked_entry);
  PUSH(CALL_ENTRY_REGS);
  b->normalEntry = GetWritableCodePtr();
  if (m_checked_fprs != 0)
  {
    LDR(R3, PPC_REG, FPR_DOUBLES);
    ForEachImmediate(b->double_fprs, [this](u32 part) { EOR(R3, R3, Operand2::Imm(part)); });
    EmitTestAny(R3, b->checked_fprs);
    B(failed, CC_NE);
  }
  ASSERT(GetCodePtr() == b->checked_entry && !HasWriteFailed());
  SetCodePtr(code_ptr, code_end);
}

// The check at a block's entry failed. Returns whether the block can go on now. If not, it has to
// be compiled again. This happens thousands of times a second, so it only looks for what's known
// about the block when it can't.
bool JitArm11::RepairFormats(const FormatCheck& check)
{
  auto& ps = m_ppc_state.ps;
  const u32 wrong = (ps.doubles ^ check.double_fprs) & check.checked_fprs;
  const u64 now = m_system.GetCoreTiming().GetTicks();
  FormatRepairs& repairs = GetFormatRepairs(check.block_address);
  const JitBlock* block = nullptr;
  u32 given_up = 0;
  if (repairs.recent.Add(now) > MAX_REPAIRS)
  {
    block = m_block_cache.GetBlockFromStartAddress(check.block_address, m_ppc_state.feature_flags);
    if (!block)
      return false;
    // One repair takes less time than all rounds of a loop with doubles.
    given_up = block->loops ? wrong & ~block->single_operands : wrong;
    m_often_repaired = check.block_address;
  }
  ++repairs.total;
  ++m_num_format_repairs;
  for (u32 rest = wrong & ~given_up; rest != 0; rest &= rest - 1)
  {
    const u32 fpr = static_cast<u32>(std::countr_zero(rest));
    const u32 bit = 1U << fpr;
    if ((check.double_fprs & bit) != 0)
      ps.MakePS0Double(fpr);
    else if (!MakeSingle(&ps, fpr, check.exact_fprs))
      given_up |= bit;
  }
  if (given_up == 0)
    return true;

  ++m_num_format_changes;
  FormatNotes& notes = GetFormatNotes(check.block_address);
  notes.given_up |= given_up;
  if (notes.changes.Add(now) > MAX_CHANGES)
  {
    notes.mixed |= given_up;
    notes.retry_time = GetFormatRetryTime(notes.retries);
  }
  repairs.recent = {};
  if (!block)
    block = m_block_cache.GetBlockFromStartAddress(check.block_address, m_ppc_state.feature_flags);
  if (block)
    m_block_cache.EraseSingleBlock(*block);
  return false;
}

JitArm11::FormatRepairs& JitArm11::GetFormatRepairs(u32 address)
{
  const u32 index = (address >> 2) ^ (address >> (2 + FORMAT_REPAIRS_BITS));
  FormatRepairs& repairs = m_format_repairs[index % m_format_repairs.size()];
  if (repairs.address != address)
    repairs = {.address = address};
  return repairs;
}

JitArm11::FormatNotes& JitArm11::GetFormatNotes(u32 address)
{
  constexpr size_t MAX_NOTES = 8192;
  if (m_format_notes.size() >= MAX_NOTES)
    m_format_notes.clear();
  return m_format_notes[address];
}

u64 JitArm11::GetFormatRetryTime(u32 retries) const
{
  return m_system.GetCoreTiming().GetTicks() +
         (m_format_retry_ticks << std::min(retries, MAX_RETRY_SHIFT));
}

// If the block computes with doubles where singles would do, that may only have been necessary for
// a while. So when it's still busy after some time, it's compiled again as if nothing was known
// about it.
void JitArm11::NoteDoubles(u32 address, u32 fprs)
{
  if (fprs == 0)
    return;
  FormatNotes& notes = GetFormatNotes(address);
  if (notes.retry_time == 0)
    notes.retry_time = GetFormatRetryTime(notes.retries);
}

// Returns whether that's so now.
bool JitArm11::RetryFormats(u32 address)
{
  const auto it = m_format_notes.find(address);
  if (it == m_format_notes.end() || it->second.retry_time == 0 ||
      m_system.GetCoreTiming().GetTicks() < it->second.retry_time)
  {
    return false;
  }
  FormatNotes& notes = it->second;
  const JitBlock* const block =
      m_block_cache.GetBlockFromStartAddress(address, m_ppc_state.feature_flags);
  if (!block || (block->double_operands | notes.mixed) == 0)
  {
    notes.retry_time = 0;
    return false;
  }
  const u32 retries = notes.retries + 1;
  notes = {.retry_time = GetFormatRetryTime(retries), .retries = retries};
  m_block_cache.EraseSingleBlock(*block);
  return true;
}

// What a block finds depends on those before it. They may leave doubles whatever they find
// themselves, and if they're short, time slices hardly ever end there.
void JitArm11::RetryFormatsBefore(u32 address)
{
  std::vector<u32> blocks{address};
  while (!blocks.empty())
  {
    const std::vector<u32> sources = m_block_cache.GetSources(blocks.back());
    blocks.pop_back();
    std::ranges::copy_if(sources, std::back_inserter(blocks),
                         [this](u32 source) { return RetryFormats(source); });
  }
}

// --- PowerPCState ---

void JitArm11::EmitFPRStore(const RegState& regs, u32 fpr, u64 halves, FormatChanges* changes)
{
  const u32 dreg = static_cast<u32>(regs.fpr_host[fpr]);
  const FPForm form = regs.fpr_form[fpr];
  const bool has_ps0 = (halves & LivePS0(fpr)) != 0;
  const bool has_ps1 = HasPS1(form) && (halves & LivePS1(fpr)) != 0;
  if (has_ps0)
  {
    AddFormatChange(regs, fpr, form == FPForm::Double ? FPFormat::Double : FPFormat::Single,
                    changes);
  }
  if (form == FPForm::Double)
  {
    if (has_ps0)
      VSTR_D(dreg, PPC_REG, PS0DoubleOffset(fpr));
    return;
  }
  if (form == FPForm::Pair && has_ps0 && has_ps1)
  {
    VSTR_D(dreg, PPC_REG, SingleOffset(fpr, 0));
    return;
  }
  if (has_ps0)
    VSTR_S(HalfReg(dreg, 0), PPC_REG, SingleOffset(fpr, 0));
  if (has_ps1)
    VSTR_S(HalfReg(dreg, form == FPForm::Pair ? 1 : 0), PPC_REG, SingleOffset(fpr, 1));
}

void JitArm11::EmitFPRStores(const RegState& regs, u64 halves)
{
  FormatChanges changes;
  for (u32 rest = regs.fpr_dirty; rest != 0; rest &= rest - 1)
    EmitFPRStore(regs, static_cast<u32>(std::countr_zero(rest)), halves, &changes);
  EmitFormatChanges(changes);
}

// Writes back these FPRs if they changed. They stay in their registers.
void JitArm11::FlushFPRs(u64 halves)
{
  const u64 live = m_info->live_after.fprs | m_info->live_exit.fprs | m_info->effects.in.fprs;
  const u32 flushed = m_regs.fpr_dirty & static_cast<u32>(halves | (halves >> 32));
  FormatChanges changes;
  for (u32 rest = flushed; rest != 0; rest &= rest - 1)
    EmitFPRStore(m_regs, static_cast<u32>(std::countr_zero(rest)), live, &changes);
  EmitFormatChanges(changes);
  ApplyFormatChanges(&m_regs, changes);
  m_regs.fpr_dirty &= ~flushed;
}

// PowerPCState's values of these may have changed.
void JitArm11::ForgetFPRs(u64 halves)
{
  for (u32 rest = static_cast<u32>(halves | (halves >> 32)); rest != 0; rest &= rest - 1)
  {
    const u32 fpr = static_cast<u32>(std::countr_zero(rest));
    DEBUG_ASSERT(!IsFPRDirty(fpr));
    ReleaseFPR(fpr);
  }
  ForgetFormats(static_cast<u32>(halves));
}

// --- Calls ---

// Before something that doesn't keep d3-d7: writes back what the block doesn't read again.
void JitArm11::ForgetUnusedFPRs()
{
  for (u32 dreg = FPR_CACHE_FIRST; dreg < FIRST_KEPT_FPR; ++dreg)
  {
    const s8 fpr = m_fpr_cache_guest[dreg];
    if (fpr < 0 || ((m_fpr_cache_locked >> dreg) & 1) != 0 ||
        NextFPRRead(static_cast<u32>(fpr)) != NEVER)
    {
      continue;
    }
    FlushFPRs(LivePS(static_cast<u32>(fpr)));
    ReleaseFPR(static_cast<u32>(fpr));
  }
}

JitArm11::KeptRegs JitArm11::GetKeptRegs() const
{
  KeptRegs kept;
  kept.pipe_base = m_regs.pipe_base;
  kept.pipe_dirty = m_regs.pipe_dirty;
  kept.bases = HaveBases(true /* except_pipe */);
  for (u32 dreg = FPR_CACHE_FIRST; dreg < FIRST_KEPT_FPR; ++dreg)
  {
    if (m_fpr_cache_guest[dreg] < 0)
      continue;
    if (kept.fpr_count == 0)
      kept.first_fpr = static_cast<u8>(dreg);
    kept.fpr_count = static_cast<u8>(dreg - kept.first_fpr + 1);
  }
  return kept;
}

// --- Loops ---

// Before the first round: loads the FPRs that the loop reads before it writes them, in the form it
// needs them in. Every round ends with the same FPRs in the same registers and forms.
void JitArm11::EmitLoopEntryFPRs()
{
  // Some registers are left for what the loop computes.
  constexpr u32 MAX_LOOP_FPRS = 9;

  std::array<u16, 32> uses{};
  std::array<bool, 32> last_write_double{};
  u64 read = 0;
  u64 written = 0;
  for (u32 i = 0; i <= m_loop_end; ++i)
  {
    if (m_code_buffer[i].skip)
      continue;
    const UGeckoInstruction inst = m_code_buffer[i].inst;
    const Effects& effects = m_op_info[i].effects;
    const u64 both = effects.in.fprs | effects.out.fprs;
    for (u32 rest = static_cast<u32>(both | (both >> 32)); rest != 0; rest &= rest - 1)
      ++uses[std::countr_zero(rest)];
    for (u32 rest = static_cast<u32>(effects.out.fprs); rest != 0; rest &= rest - 1)
    {
      last_write_double[std::countr_zero(rest)] =
          ComputesWithDoubles(inst) || inst.OPCD == 50 || inst.OPCD == 51;
    }
    read |= effects.in.fprs;
    written |= effects.out.fprs;
  }

  for (u32 n = 0; n < MAX_LOOP_FPRS; ++n)
  {
    u32 best = 32;
    for (u32 fpr = 0; fpr < 32; ++fpr)
    {
      const auto& first_read = m_first_read.fprs[fpr];
      if (std::min(first_read[0], first_read[1]) <= m_loop_end && m_regs.fpr_host[fpr] < 0 &&
          uses[fpr] != 0 && (best == 32 || uses[fpr] > uses[best]))
      {
        best = fpr;
      }
    }
    if (best == 32)
      break;
    uses[best] = 0;

    const bool needs_ps1 = (read & LivePS1(best)) != 0;
    const bool is_double = IsDoubleOperand(best) || last_write_double[best];
    if (needs_ps1 && is_double)
      continue;
    if (needs_ps1)
    {
      LoadPair(best);
    }
    else if (!is_double)
    {
      LoadSingle(best);
    }
    else
    {
      const u32 dreg = AllocateFPReg(best);
      EmitLoadAnyAsDouble(m_regs, best, 0, dreg);
      FinishFPR(best, dreg, FPForm::Double);
    }
  }

  // From the second round on, PowerPCState may be behind for everything the loop writes.
  m_regs.fpr_dirty = 0;
  for (u32 fpr = 0; fpr < 32; ++fpr)
  {
    if (m_regs.fpr_host[fpr] >= 0 && (written & LivePS(fpr)) != 0)
      m_regs.fpr_dirty |= 1U << fpr;
  }
}

// Whether the FPRs can be brought back to how the loop entry has them.
bool JitArm11::CanLoopBackFPRs(const LiveSet& live)
{
  for (u32 fpr = 0; fpr < 32; ++fpr)
  {
    const FPForm wanted = m_loop_regs.fpr_form[fpr];
    const FPForm form = GetForm(fpr);
    if (wanted == FPForm::None)
    {
      // The next round finds the value in PowerPCState, and relies on its format.
      const u32 changed = m_regs.fpr_single | m_regs.fpr_double | m_regs.fpr_unknown;
      if ((live.fprs & LivePS0(fpr)) == 0 || (!IsFPRDirty(fpr) && ((changed >> fpr) & 1) == 0))
        continue;
      const FPFormat expected = UseFormat(m_loop_regs, fpr);
      const FPFormat found = !IsFPRDirty(fpr)       ? UseFormat(m_regs, fpr) :
                             form == FPForm::Double ? FPFormat::Double :
                                                      FPFormat::Single;
      if (expected != FPFormat::Unknown && found != expected)
        return false;
    }
    else if (wanted != FPForm::Double && IsDoubleOperand(fpr))
    {
      return false;
    }
  }
  return true;
}

void JitArm11::EmitLoopBackFPRs(const LiveSet& live)
{
  const RegState& entry = m_loop_regs;
  // What has no place in a register at the loop entry goes to PowerPCState.
  FormatChanges changes;
  for (u32 rest = m_regs.fpr_dirty; rest != 0; rest &= rest - 1)
  {
    const u32 fpr = static_cast<u32>(std::countr_zero(rest));
    u64 halves = live.fprs & LivePS(fpr);
    if (entry.fpr_form[fpr] != FPForm::None)
      halves &= ~HalvesOf(entry.fpr_form[fpr], fpr);
    EmitFPRStore(m_regs, fpr, halves, &changes);
  }
  // The next round expects the formats that the FPRs had at the loop entry. (Where one has to be
  // changed back, PowerPCState won't have a value that counts.)
  RegState after = m_regs;
  ApplyFormatChanges(&after, changes);
  for (u32 rest = after.fpr_single | after.fpr_double | after.fpr_unknown; rest != 0;
       rest &= rest - 1)
  {
    const u32 fpr = static_cast<u32>(std::countr_zero(rest));
    if (const FPFormat expected = UseFormat(entry, fpr); expected != FPFormat::Unknown)
      AddFormatChange(after, fpr, expected, &changes);
  }

  // Values that are in the wrong register, once theirs is free.
  std::array<s8, 16> cache_guest = m_fpr_cache_guest;
  std::array<s8, 32> host = m_regs.fpr_host;
  u32 to_place = 0;
  for (u32 fpr = 0; fpr < 32; ++fpr)
  {
    if (entry.fpr_host[fpr] >= 0 && host[fpr] >= 0 && host[fpr] != entry.fpr_host[fpr])
      to_place |= 1U << fpr;
  }
  const auto move = [&](u32 fpr, s8 to) {
    VMOV_D(static_cast<u32>(to), static_cast<u32>(host[fpr]));
    cache_guest[host[fpr]] = -1;
    host[fpr] = to;
  };
  while (to_place != 0)
  {
    bool progress = false;
    for (u32 rest = to_place; rest != 0; rest &= rest - 1)
    {
      const u32 fpr = static_cast<u32>(std::countr_zero(rest));
      const s8 occupant = cache_guest[entry.fpr_host[fpr]];
      if (occupant >= 0 && ((to_place >> occupant) & 1) != 0)
        continue;
      move(fpr, entry.fpr_host[fpr]);
      to_place &= ~(1U << fpr);
      progress = true;
    }
    // A cycle: one of its values goes by way of d0.
    if (!progress)
      move(static_cast<u32>(std::countr_zero(to_place)), 0);
  }

  // Then the forms.
  for (u32 fpr = 0; fpr < 32; ++fpr)
  {
    const FPForm wanted = entry.fpr_form[fpr];
    if (wanted == FPForm::None)
      continue;
    const u32 dreg = static_cast<u32>(entry.fpr_host[fpr]);
    const FPForm form = GetForm(fpr);
    if (wanted == FPForm::Double)
    {
      if (form == FPForm::None)
        EmitLoadAnyAsDouble(after, fpr, 0, dreg);
      else if (form != FPForm::Double)
        VCVT_D_from_S(dreg, HalfReg(dreg, 0));
    }
    else if (!IsSingleForm(form))
    {
      if (wanted == FPForm::Pair)
        VLDR_D(dreg, PPC_REG, SingleOffset(fpr, 0));
      else
        VLDR_S(HalfReg(dreg, 0), PPC_REG, SingleOffset(fpr, 0));
    }
    else if (wanted == FPForm::Pair && form == FPForm::Duplicate)
    {
      VMOV_S(HalfReg(dreg, 1), HalfReg(dreg, 0));
    }
    else if (wanted == FPForm::Pair && form == FPForm::Single)
    {
      VLDR_S(HalfReg(dreg, 1), PPC_REG, SingleOffset(fpr, 1));
    }
  }
  // (The loads may still have needed the old ones.)
  EmitFormatChanges(changes);
}
