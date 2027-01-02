// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What JitArm11 finds out about a block before compiling it: which registers and flags are still
// needed at every point, which compares can be done at the branch that tests them, whether the
// block is a loop, and which loads and stores share a base register.

#include <algorithm>
#include <array>
#include <bit>
#include <vector>

#include "Common/BitUtils.h"
#include "Common/CommonTypes.h"
#include "Common/Swap.h"
#include "Core/HLE/HLE.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/JitArm11/JitArm11Offsets.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PPCAnalyst.h"
#include "Core/PowerPC/PPCTables.h"
#include "Core/PowerPC/PowerPC.h"

using namespace JitArm11Offsets;

namespace
{
constexpr u32 MAX_COMPARE_DISTANCE = 20;
constexpr u32 MAX_LIVENESS_PASSES = 8;

// bc, bclr and bcctr have the BO and BI fields in the same place.
bool IsConditionalForm(UGeckoInstruction inst)
{
  return inst.OPCD == 16 || (inst.OPCD == 19 && (inst.SUBOP10 == 16 || inst.SUBOP10 == 528));
}

bool ChecksCondition(UGeckoInstruction inst)
{
  return (inst.BO & BO_DONT_CHECK_CONDITION) == 0;
}

bool DecrementsCounter(UGeckoInstruction inst)
{
  return (inst.BO & BO_DONT_DECREMENT_FLAG) == 0;
}

// A branch that depends on nothing but one CR bit.
bool IsPlainConditionalBranch(UGeckoInstruction inst)
{
  return IsConditionalForm(inst) && ChecksCondition(inst) && !DecrementsCounter(inst);
}

// cror EQ, LT or GT, EQ in one CR field, how compilers test floating point values for <= and >=.
// Returns the bit (0 or 1), or -1 if it's something else.
s8 DecodeOrToEqual(UGeckoInstruction inst, u32 field)
{
  if (inst.OPCD != 19 || inst.SUBOP10 != 449)
    return -1;
  const u32 equal = field * 4 + 2;
  if (inst.CRBD != equal || (inst.CRBA != equal && inst.CRBB != equal))
    return -1;
  const u32 other = inst.CRBA == equal ? inst.CRBB : inst.CRBA;
  return other / 4 == field && (other & 3) <= 1 ? static_cast<s8>(other & 3) : s8{-1};
}

// The FP loads and stores of opcode 31.
bool IsIndexedFloatAccess(UGeckoInstruction inst)
{
  switch (inst.SUBOP10)
  {
  case 535:  // lfsx
  case 567:  // lfsux
  case 599:  // lfdx
  case 631:  // lfdux
  case 663:  // stfsx
  case 695:  // stfsux
  case 727:  // stfdx
  case 759:  // stfdux
  case 983:  // stfiwx
    return true;
  default:
    return false;
  }
}

// What the instruction gets from memory or, if that's a special register, from a GPR. Compilers
// don't load what isn't used. If a function does, it's one that gives a thread its registers back.
JitArm11::LiveSet GetLoads(const PPCAnalyst::CodeOp& op, const JitArm11::Effects& effects)
{
  JitArm11::LiveSet loads;
  switch (op.opinfo->type)
  {
  case OpType::Load:
  case OpType::LoadFP:
  case OpType::LoadPS:
    loads = effects.out;
    if ((op.opinfo->flags & FL_OUT_A) != 0)
      loads.regs &= ~JitArm11::LiveGPR(op.inst.RA);
    break;
  case OpType::SPR:     // mtspr
  case OpType::System:  // mtcrf
    loads.regs = effects.out.regs & ~JitArm11::LIVE_GPRS;
    break;
  default:
    break;
  }
  return loads;
}
}  // namespace

JitArm11::Effects JitArm11::GetEffects(UGeckoInstruction inst, const GekkoOPInfo* info)
{
  Effects e;
  if (inst.hex == 0x60000000)  // nop: ori r0, r0, 0
    return e;
  const u64 flags = info->flags;

  // GPRs. (This looks at every instruction a few times, so the usual ones have to be quick.)
  u32 gprs_in = 0;
  u32 gprs_out = 0;
  if ((flags & FL_IN_A) != 0 || ((flags & FL_IN_A0) != 0 && inst.RA != 0))
    gprs_in |= 1U << inst.RA;
  if ((flags & FL_IN_B) != 0)
    gprs_in |= 1U << inst.RB;
  if ((flags & FL_IN_C) != 0)
    gprs_in |= 1U << inst.RC;
  if ((flags & FL_IN_S) != 0)
    gprs_in |= 1U << inst.RS;
  if ((flags & FL_OUT_A) != 0)
    gprs_out |= 1U << inst.RA;
  if ((flags & FL_OUT_D) != 0)
    gprs_out |= 1U << inst.RD;
  e.in.regs = gprs_in;
  e.out.regs = gprs_out;

  if ((flags & (FL_READ_CRx | FL_SET_CRx | FL_READ_CA | FL_SET_CA)) != 0 ||
      ((flags & (FL_RC_BIT | FL_RC_BIT_F)) != 0 && inst.Rc) || info->type == OpType::CR)
  {
    AddFlagEffects(inst, info, &e);
  }

  switch (inst.OPCD)
  {
  case 16:  // bc
    if (DecrementsCounter(inst))
    {
      e.in.regs |= LiveGuest(GUEST_CTR);
      e.out.regs |= LiveGuest(GUEST_CTR);
    }
    if (inst.LK)
      e.out.regs |= LiveGuest(GUEST_LR);
    break;
  case 18:  // b
    if (inst.LK)
      e.out.regs |= LiveGuest(GUEST_LR);
    break;
  case 19:
    if (IsConditionalForm(inst))  // bclr, bcctr
    {
      e.in.regs |= LiveGuest(inst.SUBOP10 == 16 ? GUEST_LR : GUEST_CTR);
      if (DecrementsCounter(inst))
      {
        e.in.regs |= LiveGuest(GUEST_CTR);
        e.out.regs |= LiveGuest(GUEST_CTR);
      }
      if (inst.LK_3)
        e.out.regs |= LiveGuest(GUEST_LR);
    }
    break;
  case 31:
    switch (inst.SUBOP10)
    {
    case 20:  // lwarx: doesn't really set CR0
      e.out.regs &= ~LiveCR(0);
      break;
    case 144:  // mtcrf
      e.in.regs &= ~(LiveCR(0) * 0xFF);
      for (u32 field = 0; field < 8; ++field)
      {
        if ((inst.CRM & (0x80 >> field)) == 0)
          e.out.regs &= ~LiveCR(field);
      }
      break;
    case 339:  // mfspr
      if (GetSPR(inst) == SPR_LR)
        e.in.regs |= LiveGuest(GUEST_LR);
      else if (GetSPR(inst) == SPR_CTR)
        e.in.regs |= LiveGuest(GUEST_CTR);
      else if (GetSPR(inst) == SPR_XER)
        e.in.regs |= LIVE_CA;
      break;
    case 467:  // mtspr
      if (GetSPR(inst) == SPR_LR)
        e.out.regs |= LiveGuest(GUEST_LR);
      else if (GetSPR(inst) == SPR_CTR)
        e.out.regs |= LiveGuest(GUEST_CTR);
      else if (GetSPR(inst) == SPR_XER)
        e.out.regs |= LIVE_CA;
      break;
    case 533:  // lswx
    case 597:  // lswi
    case 661:  // stswx
    case 725:  // stswi
      // These move as many registers as the byte count says: assume the worst.
      e.in.regs = LIVE_ALL_REGS;
      e.out.regs = inst.SUBOP10 <= 597 ? LIVE_GPRS : 0;
      break;
    }
    break;
  case 46:  // lmw
    e.out.regs |= ~0U << inst.RD;
    break;
  case 47:  // stmw
    e.in.regs |= ~0U << inst.RS;
    break;
  }

  if ((flags & FL_USE_FPU) != 0)
    AddFloatEffects(inst, &e);
  return e;
}

// Which halves of the FPRs an instruction reads and overwrites.
// The CR fields and the carry.
void JitArm11::AddFlagEffects(UGeckoInstruction inst, const GekkoOPInfo* info, Effects* effects)
{
  const u64 flags = info->flags;
  u64& in = effects->in.regs;
  u64& out = effects->out.regs;
  if ((flags & FL_READ_ALL_CR) != 0)
    in |= LiveCR(0) * 0xFF;
  if ((flags & FL_READ_CRn) != 0)
    in |= LiveCR(inst.CRFS);
  if ((flags & FL_READ_CR_BI) != 0 && ChecksCondition(inst))
    in |= LiveCR(inst.BI >> 2);
  if ((flags & FL_SET_ALL_CR) != 0)
    out |= LiveCR(0) * 0xFF;
  if ((flags & FL_SET_CRn) != 0)
    out |= LiveCR(inst.CRFD);
  if ((flags & FL_SET_CR0) != 0 || ((flags & FL_RC_BIT) != 0 && inst.Rc))
    out |= LiveCR(0);
  if ((flags & FL_SET_CR1) != 0 || ((flags & FL_RC_BIT_F) != 0 && inst.Rc))
    out |= LiveCR(1);
  if (info->type == OpType::CR)
  {
    // These change one bit of a field, so the rest of it counts as read.
    in |= LiveCR(inst.CRBA >> 2) | LiveCR(inst.CRBB >> 2) | LiveCR(inst.CRBD >> 2);
    out |= LiveCR(inst.CRBD >> 2);
  }
  if ((flags & FL_READ_CA) != 0)
    in |= LIVE_CA;
  if ((flags & FL_SET_CA) != 0)
    out |= LIVE_CA;
}

void JitArm11::AddFloatEffects(UGeckoInstruction inst, Effects* effects)
{
  u64& in = effects->in.fprs;
  u64& out = effects->out.fprs;
  const u32 a = inst.FA;
  const u32 b = inst.FB;
  const u32 c = inst.FC;
  const u32 d = inst.FD;
  switch (inst.OPCD)
  {
  case 48:  // lfs
  case 49:  // lfsu
  case 56:  // psq_l
  case 57:  // psq_lu
    out = LivePS(d);
    return;
  case 50:  // lfd
  case 51:  // lfdu
    out = LivePS0(d);
    return;
  case 52:  // stfs
  case 53:  // stfsu
  case 54:  // stfd
  case 55:  // stfdu
    in = LivePS0(d);
    return;
  case 60:  // psq_st
  case 61:  // psq_stu
    in = inst.W ? LivePS0(d) : LivePS(d);
    return;

  case 31:
    switch (inst.SUBOP10)
    {
    case 535:  // lfsx
    case 567:  // lfsux
      out = LivePS(d);
      return;
    case 599:  // lfdx
    case 631:  // lfdux
      out = LivePS0(d);
      return;
    case 663:  // stfsx
    case 695:  // stfsux
    case 727:  // stfdx
    case 759:  // stfdux
    case 983:  // stfiwx
      in = LivePS0(d);
      return;
    }
    return;

  case 59:
    out = LivePS(d);
    switch (inst.SUBOP5)
    {
    case 24:  // fres
      in = LivePS0(b);
      return;
    case 25:  // fmuls
      in = LivePS0(a) | LivePS0(c);
      return;
    case 18:  // fdivs
    case 20:  // fsubs
    case 21:  // fadds
      in = LivePS0(a) | LivePS0(b);
      return;
    default:
      in = LivePS0(a) | LivePS0(b) | LivePS0(c);
      return;
    }

  case 63:
    switch (inst.SUBOP10)
    {
    case 0:   // fcmpu
    case 32:  // fcmpo
      in = LivePS0(a) | LivePS0(b);
      return;
    case 12:  // frsp
      in = LivePS0(b);
      out = LivePS(d);
      return;
    case 14:   // fctiw
    case 15:   // fctiwz
    case 40:   // fneg
    case 72:   // fmr
    case 136:  // fnabs
    case 264:  // fabs
      in = LivePS0(b);
      out = LivePS0(d);
      return;
    case 583:  // mffs
      out = LivePS0(d);
      return;
    case 711:  // mtfsf
      in = LivePS0(b);
      return;
    case 38:   // mtfsb1
    case 64:   // mcrfs
    case 70:   // mtfsb0
    case 134:  // mtfsfi
      return;
    }
    out = LivePS0(d);
    switch (inst.SUBOP5)
    {
    case 26:  // frsqrte
      in = LivePS0(b);
      return;
    case 25:  // fmul
      in = LivePS0(a) | LivePS0(c);
      return;
    case 18:  // fdiv
    case 20:  // fsub
    case 21:  // fadd
      in = LivePS0(a) | LivePS0(b);
      return;
    default:
      in = LivePS0(a) | LivePS0(b) | LivePS0(c);
      return;
    }

  case 4:
    switch (inst.SUBOP10)
    {
    case 0:   // ps_cmpu0
    case 32:  // ps_cmpo0
      in = LivePS0(a) | LivePS0(b);
      return;
    case 64:  // ps_cmpu1
    case 96:  // ps_cmpo1
      in = LivePS1(a) | LivePS1(b);
      return;
    case 40:   // ps_neg
    case 72:   // ps_mr
    case 136:  // ps_nabs
    case 264:  // ps_abs
      in = LivePS(b);
      out = LivePS(d);
      return;
    case 528:  // ps_merge00
      in = LivePS0(a) | LivePS0(b);
      out = LivePS(d);
      return;
    case 560:  // ps_merge01
      in = LivePS0(a) | LivePS1(b);
      out = LivePS(d);
      return;
    case 592:  // ps_merge10
      in = LivePS1(a) | LivePS0(b);
      out = LivePS(d);
      return;
    case 624:  // ps_merge11
      in = LivePS1(a) | LivePS1(b);
      out = LivePS(d);
      return;
    case 1014:  // dcbz_l
      return;
    }
    switch (inst.SUBOP6)
    {
    case 6:   // psq_lx
    case 38:  // psq_lux
      out = LivePS(d);
      return;
    case 7:   // psq_stx
    case 39:  // psq_stux
      in = inst.Wx ? LivePS0(d) : LivePS(d);
      return;
    }
    out = LivePS(d);
    switch (inst.SUBOP5)
    {
    case 10:  // ps_sum0
      in = LivePS0(a) | LivePS1(b) | LivePS1(c);
      return;
    case 11:  // ps_sum1
      in = LivePS0(a) | LivePS1(b) | LivePS0(c);
      return;
    case 12:  // ps_muls0
      in = LivePS(a) | LivePS0(c);
      return;
    case 13:  // ps_muls1
      in = LivePS(a) | LivePS1(c);
      return;
    case 14:  // ps_madds0
      in = LivePS(a) | LivePS(b) | LivePS0(c);
      return;
    case 15:  // ps_madds1
      in = LivePS(a) | LivePS(b) | LivePS1(c);
      return;
    case 24:  // ps_res
    case 26:  // ps_rsqrte
      in = LivePS(b);
      return;
    case 25:  // ps_mul
      in = LivePS(a) | LivePS(c);
      return;
    case 18:  // ps_div
    case 20:  // ps_sub
    case 21:  // ps_add
      in = LivePS(a) | LivePS(b);
      return;
    default:
      in = LivePS(a) | LivePS(b) | LivePS(c);
      return;
    }
  }
}

bool JitArm11::IsBaseAccess(UGeckoInstruction inst)
{
  // lwz to stmw, the FP loads and stores, psq_l and psq_st: rA plus a constant.
  const u32 op = inst.OPCD;
  return inst.RA != 0 && ((op >= 32 && op <= 57) || op == 60 || op == 61);
}

// Whether a base access stores rA itself.
bool JitArm11::ReadsBaseValue(UGeckoInstruction inst)
{
  switch (inst.OPCD)
  {
  case 36:  // stw
  case 37:  // stwu
  case 38:  // stb
  case 39:  // stbu
  case 44:  // sth
  case 45:  // sthu
    return inst.RS == inst.RA;
  case 47:  // stmw
    return inst.RS <= inst.RA;
  default:
    return false;
  }
}

// Whether a base access needs nothing from rA but the address (which the base cache has).
bool JitArm11::ReadsOnlyAddress(UGeckoInstruction inst)
{
  // The odd ones are update forms, which also change rA, but for stmw.
  const bool update = (inst.OPCD & 1) != 0 && inst.OPCD != 47;
  return !update && !ReadsBaseValue(inst);
}

// Whether a base access is a store.
bool JitArm11::IsBaseStore(UGeckoInstruction inst)
{
  const u32 op = inst.OPCD;
  return (op >= 36 && op <= 39) || op == 44 || op == 45 || op == 47 || (op >= 52 && op <= 55) ||
         op >= 60;
}

bool JitArm11::IsIndexedAccess(UGeckoInstruction inst)
{
  if (inst.OPCD == 4)
  {
    const u32 op = inst.SUBOP6;
    return op == 6 || op == 7 || op == 38 || op == 39;  // psq_lx, psq_stx, psq_lux, psq_stux
  }
  if (inst.OPCD != 31)
    return false;
  if (IsIndexedFloatAccess(inst))
    return true;
  switch (inst.SUBOP10)
  {
  case 23:    // lwzx
  case 55:    // lwzux
  case 87:    // lbzx
  case 119:   // lbzux
  case 279:   // lhzx
  case 311:   // lhzux
  case 343:   // lhax
  case 375:   // lhaux
  case 151:   // stwx
  case 183:   // stwux
  case 215:   // stbx
  case 247:   // stbux
  case 407:   // sthx
  case 439:   // sthux
  case 534:   // lwbrx
  case 790:   // lhbrx
  case 662:   // stwbrx
  case 918:   // sthbrx
  case 1014:  // dcbz
    return true;
  default:
    return false;
  }
}

// Whether an indexed access also changes rA.
bool JitArm11::IsIndexedUpdate(UGeckoInstruction inst)
{
  if (inst.OPCD == 4)
    return (inst.SUBOP6 & 32) != 0;
  return (inst.SUBOP10 & 32) != 0 && inst.SUBOP10 != 1014;  // dcbz
}

// Whether an indexed access stores rS.
bool JitArm11::IsIndexedIntegerStore(UGeckoInstruction inst)
{
  if (inst.OPCD != 31)
    return false;
  switch (inst.SUBOP10)
  {
  case 151:  // stwx
  case 183:  // stwux
  case 215:  // stbx
  case 247:  // stbux
  case 407:  // sthx
  case 439:  // sthux
  case 662:  // stwbrx
  case 918:  // sthbrx
    return true;
  default:
    return false;
  }
}

// Instructions whose results are as far from what they should be as their operands together: mr,
// addi and add.
bool JitArm11::IsCopyOrSum(UGeckoInstruction inst)
{
  if (inst.OPCD == 14)
    return inst.RA != 0;
  return inst.OPCD == 31 && !inst.Rc &&
         (inst.SUBOP10 == 266 || (inst.SUBOP10 == 444 && inst.RS == inst.RB));
}

bool JitArm11::NeedsAlignment(UGeckoInstruction inst) const
{
  const u32 op = inst.OPCD;
  if (const int gqr = UsedGQR(inst); gqr >= 0)
  {
    // Only those that don't convert from or to integers.
    const UGQR value(m_guest.gqrs[gqr]);
    const bool store = op == 60 || op == 61 || (op == 4 && (inst.SUBOP6 & 1) != 0);
    return (store ? value.st_type : value.ld_type) == QUANTIZE_FLOAT;
  }
  // lmw, stmw, and the FP loads and stores.
  return op == 31 ? IsIndexedFloatAccess(inst) : op >= 46 && op <= 55;
}

s32 JitArm11::AccessOffset(UGeckoInstruction inst)
{
  // psq_l and psq_st have 12 bits for it.
  return inst.OPCD >= 56 ? inst.SIMM_12 : inst.SIMM_16;
}

s32 JitArm11::BaseUpdateOffset(UGeckoInstruction inst)
{
  return inst.OPCD == 14 ? inst.SIMM_16 : AccessOffset(inst);
}

// Whether the instruction changes the guest register by a constant, so that a host address made
// from it can follow.
bool JitArm11::IsBaseUpdate(UGeckoInstruction inst, u32 guest)
{
  if (inst.OPCD == 14)  // addi
    return inst.RA == guest && inst.RD == guest && guest != 0;
  // The update forms of the loads and stores above.
  if (!IsBaseAccess(inst) || inst.RA != guest)
    return false;
  switch (inst.OPCD)
  {
  case 33:                    // lwzu
  case 35:                    // lbzu
  case 41:                    // lhzu
  case 43:                    // lhau
    return inst.RD != guest;  // a load into its own base register is invalid
  case 37:                    // stwu
  case 39:                    // stbu
  case 45:                    // sthu
  case 49:                    // lfsu
  case 51:                    // lfdu
  case 53:                    // stfsu
  case 55:                    // stfdu
  case 57:                    // psq_lu
  case 61:                    // psq_stu
    return true;
  default:
    return false;
  }
}

bool JitArm11::DecodeCompare(UGeckoInstruction inst, Compare* compare)
{
  *compare = {};
  compare->is_signed = true;
  switch (inst.OPCD)
  {
  case 10:  // cmpli
  case 11:  // cmpi
    compare->is_signed = inst.OPCD == 11;
    compare->field = static_cast<u8>(inst.CRFD);
    compare->a = static_cast<u8>(inst.RA);
    compare->imm =
        compare->is_signed ? static_cast<u32>(static_cast<s32>(inst.SIMM_16)) : inst.UIMM;
    return true;
  case 13:  // addic.
    compare->a = static_cast<u8>(inst.RD);
    return true;
  case 28:  // andi.
  case 29:  // andis.
    compare->a = static_cast<u8>(inst.RA);
    return true;
  case 20:  // rlwimi
  case 21:  // rlwinm
  case 23:  // rlwnm
    compare->a = static_cast<u8>(inst.RA);
    return inst.Rc != 0;
  case 4:   // ps_cmpu0, ps_cmpo0, ps_cmpu1, ps_cmpo1
  case 63:  // fcmpu, fcmpo
    if ((inst.SUBOP10 & ~32U) != 0 && (inst.OPCD != 4 || (inst.SUBOP10 & ~32U) != 64))
      return false;
    compare->is_float = true;
    compare->field = static_cast<u8>(inst.CRFD);
    compare->a = static_cast<u8>(inst.FA);
    compare->b = static_cast<s8>(inst.FB);
    compare->half = (inst.SUBOP10 & 64) != 0 ? 1 : 0;
    return true;
  case 31:
    break;
  default:
    return false;
  }

  switch (inst.SUBOP10)
  {
  case 0:   // cmp
  case 32:  // cmpl
    compare->is_signed = inst.SUBOP10 == 0;
    compare->field = static_cast<u8>(inst.CRFD);
    compare->a = static_cast<u8>(inst.RA);
    compare->b = static_cast<s8>(inst.RB);
    return true;
  case 266:  // add
  case 10:   // addc
  case 138:  // adde
  case 40:   // subf
  case 8:    // subfc
  case 136:  // subfe
  case 235:  // mullw
  case 75:   // mulhw
  case 11:   // mulhwu
  case 491:  // divw
  case 459:  // divwu
  case 202:  // addze
  case 234:  // addme
  case 200:  // subfze
  case 232:  // subfme
  case 104:  // neg
    compare->a = static_cast<u8>(inst.RD);
    return inst.Rc != 0;
  case 28:   // and
  case 60:   // andc
  case 444:  // or
  case 412:  // orc
  case 316:  // xor
  case 124:  // nor
  case 476:  // nand
  case 284:  // eqv
  case 24:   // slw
  case 536:  // srw
  case 792:  // sraw
  case 824:  // srawi
  case 26:   // cntlzw
  case 954:  // extsb
  case 922:  // extsh
    compare->a = static_cast<u8>(inst.RA);
    return inst.Rc != 0;
  default:
    return false;
  }
}

// What must keep its value for the compare to be done later.
JitArm11::LiveSet JitArm11::CompareOperands(const Compare& compare)
{
  if (compare.is_float)
  {
    const u32 shift = compare.half * 32;
    return {0, (LivePS0(compare.a) | LivePS0(static_cast<u32>(compare.b))) << shift};
  }
  return {LiveGuest(compare.a) | (compare.b >= 0 ? LiveGuest(static_cast<u32>(compare.b)) : 0), 0};
}

bool JitArm11::MaySetSummaryOverflow(UGeckoInstruction inst)
{
  if (inst.OPCD != 31)
    return false;
  if (inst.SUBOP10 == 467)  // mtspr
    return GetSPR(inst) == SPR_XER;
  // The arithmetic instructions with OE set.
  switch (inst.SUBOP10 ^ 0x200)
  {
  case 266:  // add
  case 10:   // addc
  case 138:  // adde
  case 40:   // subf
  case 8:    // subfc
  case 136:  // subfe
  case 235:  // mullw
  case 491:  // divw
  case 459:  // divwu
  case 202:  // addze
  case 234:  // addme
  case 200:  // subfze
  case 232:  // subfme
  case 104:  // neg
    return true;
  default:
    return false;
  }
}

// Whether the block, or what comes after it, may still read what the guest register has after this
// instruction. Only once it's known what's needed at the block's exits.
bool JitArm11::IsReadAfter(u32 index, u32 guest) const
{
  const u64 bit = LiveGuest(guest);
  for (u32 i = index + 1; i < code_block.m_num_instructions; ++i)
  {
    const OpInfo& info = m_op_info[i];
    if (info.hooked || info.loops || ((info.effects.in.regs | info.live_target.regs) & bit) != 0)
      return true;
    if (!info.conditional && (info.effects.out.regs & bit) != 0)
      return false;
  }
  return m_loops_at_end || (m_live_at_end.regs & bit) != 0;
}

// mfcr and a rlwinm that takes one bit of it: how compilers make a number of a comparison. Only
// that bit is read then.
void JitArm11::FindCRBitRead(u32 index)
{
  constexpr u32 MAX_DISTANCE = 4;
  const UGeckoInstruction inst = m_code_buffer[index].inst;
  if (inst.OPCD != 31 || inst.SUBOP10 != 19 || m_code_buffer[index].skip ||
      m_op_info[index].hooked || bJITOff || bJITIntegerOff)
  {
    return;
  }
  const u64 copy = LiveGuest(inst.RD);
  const u32 end = std::min(code_block.m_num_instructions, index + 1 + MAX_DISTANCE);
  for (u32 i = index + 1; i < end; ++i)
  {
    const PPCAnalyst::CodeOp& op = m_code_buffer[i];
    OpInfo& info = m_op_info[i];
    if (op.skip || info.hooked || info.conditional)
      return;
    if (op.inst.OPCD == 21 && op.inst.RS == inst.RD)
    {
      if (op.inst.MB != 31 || op.inst.ME != 31)
        return;
      if (op.inst.RA != inst.RD && IsReadAfter(i, inst.RD))
        return;
      info.cr_bit = static_cast<s8>((op.inst.SH + 31) & 31);
      info.effects.in.regs = LiveCR(static_cast<u32>(info.cr_bit) / 4);
      m_op_info[index].merged = true;
      m_op_info[index].effects = {};
      return;
    }
    // Whatever is in between must neither leave the block, where the whole CR would be missing, nor
    // change the CR.
    if (op.opinfo->type != OpType::Integer || MaySetSummaryOverflow(op.inst) ||
        ((info.effects.in.regs | info.effects.out.regs) & copy) != 0 ||
        (info.effects.out.regs & (LiveCR(0) * 0xFF | STEADY_GUEST_MASK)) != 0)
    {
      return;
    }
  }
}

// If the next use of the compare's result is a conditional branch, and its operands stay as they
// are until then, the compare is left to the branch: it then costs one instruction, and the CR
// field is only stored where something else reads it.
void JitArm11::FindCompareBranch(u32 index)
{
  const UGeckoInstruction inst = m_code_buffer[index].inst;
  Compare compare;
  if (!DecodeCompare(inst, &compare))
    return;
  // In case the instruction isn't compiled natively.
  if (bJITOff || bJITBranchOff || IsBranchWatchEnabled())
    return;
  if (compare.is_float ? bJITFloatingPointOff || bJITPairedOff || m_fprf ||
                             ShouldHandleFPExceptionForInstruction(&m_code_buffer[index]) :
                         bJITIntegerOff)
  {
    return;
  }

  const u32 count = code_block.m_num_instructions;
  const u64 field = LiveCR(compare.field);
  const LiveSet operands = CompareOperands(compare);
  const auto tests_field = [&](u32 i) {
    const UGeckoInstruction branch_inst = m_code_buffer[i].inst;
    return IsPlainConditionalBranch(branch_inst) && (branch_inst.BI >> 2) == compare.field &&
           (compare.is_float || (branch_inst.BI & 3) != 3) && !m_op_info[i].hooked &&
           m_code_buffer[i].canEndBlock;
  };

  u32 branch = index + 1;
  u32 or_index = 0;
  for (;; ++branch)
  {
    if (branch >= count || branch > index + MAX_COMPARE_DISTANCE)
      return;
    if (m_code_buffer[branch].skip)
      continue;
    if (tests_field(branch))
      break;
    const OpInfo& info = m_op_info[branch];
    if (compare.is_float && or_index == 0 && !info.hooked)
    {
      compare.or_bit = DecodeOrToEqual(m_code_buffer[branch].inst, compare.field);
      if (compare.or_bit >= 0)
      {
        or_index = branch;
        continue;
      }
    }
    const UGeckoInstruction between = m_code_buffer[branch].inst;
    const bool changes_so =  // which a CR field gets a copy of
        MaySetSummaryOverflow(between) || (between.OPCD == 31 && between.SUBOP10 == 512);  // mcrxr
    if (info.hooked || info.can_leave || changes_so ||
        ((info.effects.in.regs | info.effects.out.regs) & field) != 0 ||
        !(info.effects.out & operands).IsEmpty())
    {
      return;
    }
  }

  m_op_info[index].compare_distance = static_cast<u8>(branch - index);
  m_op_info[index].compare_or = compare.or_bit;
  if (or_index != 0)
  {
    m_op_info[or_index].merged = true;
    m_op_info[or_index].effects = {};
  }
  const bool only_compares = compare.is_float || inst.OPCD == 10 || inst.OPCD == 11 ||
                             (inst.OPCD == 31 && (inst.SUBOP10 == 0 || inst.SUBOP10 == 32));
  if (only_compares)
    m_op_info[index].effects.in = {};
  // The branch works on the operands instead of the CR field.
  const auto use_operands = [&](Effects* effects) {
    effects->in.regs &= ~field;
    effects->in |= operands;
  };
  use_operands(&m_op_info[branch].effects);

  // Branches that follow directly and test the same field use the same flags.
  while (branch + 1 < count && !m_code_buffer[branch + 1].skip && tests_field(branch + 1))
  {
    m_op_info[branch].compare_again = true;
    ++branch;
    use_operands(&m_op_info[branch].effects);
  }
}

// Where a branch to a known address leaves the block.
u32 JitArm11::ExitAddress(const PPCAnalyst::CodeOp& op)
{
  return op.branchAction == PPCAnalyst::BranchAction::FollowConditional ? op.address + 4 :
                                                                          op.branchTo;
}

// Whether the program usually takes a branch that goes back. If it hasn't been watched there,
// that's what the instruction says to expect.
bool JitArm11::IsWayBackUsual(const PPCAnalyst::CodeOp& op) const
{
  if (op.inst.OPCD != 16)
    return true;
  if (const auto guess = m_branch_history.Find(op.address))
    return guess->next == op.branchTo;
  // The CPU expects branches to lower addresses to be taken, and others not to be, unless this bit
  // says the opposite.
  const bool is_reversed = (op.inst.BO & 1) != 0;
  return (op.branchTo <= op.address) != is_reversed;
}

// Comes before the block is analyzed, while nothing adds to what's known about branches.
void JitArm11::FindUnusualWaysBack()
{
  m_unusual_ways_back.clear();
  for (u32 i = 0; i < code_block.m_num_instructions; ++i)
  {
    const PPCAnalyst::CodeOp& op = m_code_buffer[i];
    if (op.inst.OPCD == 16 && op.branchTo == code_block.m_address && !IsWayBackUsual(op))
      m_unusual_ways_back.push_back(op.address);
  }
}

void JitArm11::AnalyzeLoop(u32 next_pc)
{
  m_loop_end = NO_LOOP;
  m_round_end = NO_LOOP;
  m_loops_at_end = false;
  if (IsDebuggingEnabled() || !jo.enableBlocklink || m_op_info[0].hooked)
    return;
  for (u32 i = 0; i < code_block.m_num_instructions; ++i)
  {
    const PPCAnalyst::CodeOp& op = m_code_buffer[i];
    // (A function that calls itself isn't a loop: each call needs an entry for its return.)
    if ((op.inst.OPCD != 16 && op.inst.OPCD != 18) || op.inst.LK || !m_op_info[i].can_leave ||
        m_op_info[i].call != NO_CALL || op.branchTo != code_block.m_address ||
        op.branchAction != PPCAnalyst::BranchAction::Normal)
    {
      continue;
    }
    m_op_info[i].loops = true;
    m_loop_end = i;
    if (m_round_end == NO_LOOP && !m_is_compatible &&
        !std::ranges::contains(m_unusual_ways_back, op.address))
    {
      m_round_end = i;
    }
  }
  const u32 last = code_block.m_num_instructions - 1;
  if (next_pc == code_block.m_address && m_call_at_end == NO_CALL && !m_op_info[last].always_leaves)
  {
    m_loops_at_end = true;
    m_loop_end = last;
  }
  if (m_round_end == NO_LOOP)
    m_round_end = m_loop_end;
}

void JitArm11::UpdateHints(UGeckoInstruction inst, const Effects& effects, ValueHints* hints) const
{
  const u32 ra = inst.RA;
  const bool a_known = ra == 0 || hints->IsKnown(ra);
  const u32 a = ra == 0 ? 0 : hints->value[ra];
  const auto read = [&](u32 address, u32* value) {
    const u32 host = CanUseFastMemory() ? HostAddress(address) : 0;
    if (host != 0)
      *value = Common::swap32(reinterpret_cast<const u8*>(host));
    return host != 0;
  };

  u32 dest = 0;
  u32 value = 0;
  bool known = false;
  switch (inst.OPCD)
  {
  case 14:  // addi
  case 15:  // addis
  {
    const u32 imm = static_cast<u32>(static_cast<s32>(inst.SIMM_16));
    dest = inst.RD;
    value = a + (inst.OPCD == 15 ? imm << 16 : imm);
    known = a_known;
    break;
  }
  case 24:  // ori
  case 25:  // oris
    dest = ra;
    value = hints->value[inst.RS] | (inst.OPCD == 25 ? inst.UIMM << 16 : inst.UIMM);
    known = hints->IsKnown(inst.RS);
    break;
  case 32:  // lwz
  case 33:  // lwzu
    dest = inst.RD;
    known = a_known && read(a + static_cast<u32>(static_cast<s32>(inst.SIMM_16)), &value);
    break;
  case 31:
    switch (inst.SUBOP10)
    {
    case 23:  // lwzx
      dest = inst.RD;
      known = a_known && hints->IsKnown(inst.RB) && read(a + hints->value[inst.RB], &value);
      break;
    case 266:  // add
      dest = inst.RD;
      value = hints->value[ra] + hints->value[inst.RB];
      known = hints->IsKnown(ra) && hints->IsKnown(inst.RB);
      break;
    case 444:  // or
      dest = ra;
      value = hints->value[inst.RS] | hints->value[inst.RB];
      known = hints->IsKnown(inst.RS) && hints->IsKnown(inst.RB);
      break;
    }
    break;
  }

  const u32 written = static_cast<u32>(effects.out.regs & LIVE_GPRS);
  u32 moved = 0;
  if (((written >> ra) & 1) != 0 && inst.OPCD != 14 && IsBaseUpdate(inst, ra) && hints->IsKnown(ra))
  {
    hints->value[ra] += static_cast<u32>(BaseUpdateOffset(inst));
    moved = 1U << ra;
  }
  hints->known &= ~written | moved;
  if (known)
  {
    hints->value[dest] = value;
    hints->known |= 1U << dest;
  }
}

// Without a hint, it's MEM1.
JitArm11::Target JitArm11::GuessTarget(UGeckoInstruction inst, const ValueHints& hints) const
{
  const bool indexed = IsIndexedAccess(inst);
  if ((inst.RA == 0 || hints.IsKnown(inst.RA)) && (!indexed || hints.IsKnown(inst.RB)))
  {
    const u32 a = inst.RA != 0 ? hints.value[inst.RA] : 0;
    const u32 b = indexed ? hints.value[inst.RB] : 0;
    const Target target = FindTarget(inst, a, b);
    const u32 mapping = m_mmu.GetDBATTable()[(a + b) >> PowerPC::BAT_INDEX_SHIFT];
    if (target != Target::Anywhere || (mapping & PowerPC::BAT_MAPPED_BIT) != 0)
      return target;
  }
  return GetRamArea(Target::MEM1).usable ? Target::MEM1 : Target::Anywhere;
}

// For an lfd: whether the value isn't a single's, if it's like the one that's there now.
bool JitArm11::GuessLoadsDouble(UGeckoInstruction inst, const ValueHints& hints) const
{
  const bool indexed = IsIndexedAccess(inst);
  if ((inst.RA == 0 || hints.IsKnown(inst.RA)) && (!indexed || hints.IsKnown(inst.RB)))
  {
    const u32 offset =
        indexed ? hints.value[inst.RB] : static_cast<u32>(static_cast<s32>(inst.SIMM_16));
    const u32 address = (inst.RA != 0 ? hints.value[inst.RA] : 0) + offset;
    const u32 host = HostAddress(address);
    if (host != 0 && HostAddress(address + 7) != 0)
      return !PowerPC::PairedSingles::IsSingle(Common::swap64(reinterpret_cast<const u8*>(host)));
  }
  // f0-f13 are for computing, often to convert an integer. The others get restored.
  constexpr u32 FIRST_SAVED_FPR = 14;
  return inst.FD < FIRST_SAVED_FPR;
}

// Finds out where loads and stores go, and numbers the regions: runs of loads and stores through
// the same guest register, during which it changes by constants only.
void JitArm11::AnalyzeBases()
{
  m_base_regions.assign(1, {});  // region 0: not an access
  if (!CanUseFastMemory())
    return;

  std::array<u16, 32> region_of{};
  std::array<u16, 32> first_access_done{};
  ValueHints hints;
  hints.value = m_guest.gprs;
  hints.known = 0xFFFFFFFF;
  for (u32 i = 0; i < code_block.m_num_instructions; ++i)
  {
    const PPCAnalyst::CodeOp& op = m_code_buffer[i];
    OpInfo& info = m_op_info[i];
    if (info.hooked)
    {
      region_of.fill(0);
      hints.known = 0;
    }
    if (op.skip)
      continue;
    const u32 ra = op.inst.RA;
    const bool has_base = IsBaseAccess(op.inst) && !info.restores_return_address;
    if (has_base || IsIndexedAccess(op.inst))
    {
      const auto noted = m_access_targets.find(op.address);
      const bool is_noted = noted != m_access_targets.end();
      info.target = is_noted ? noted->second : GuessTarget(op.inst, hints);
      info.loads_double = GuessLoadsDouble(op.inst, hints);
      if (has_base)
      {
        // All of a region goes to the same part of the RAM. A store to the gather pipe checks for
        // itself that it still goes there.
        const Target target = info.target == Target::GatherPipe ? Target::Anywhere : info.target;
        if (region_of[ra] == 0)
        {
          region_of[ra] = static_cast<u16>(m_base_regions.size());
          m_base_regions.push_back({.target = target});
        }
        BaseRegion& base = m_base_regions[region_of[ra]];
        if (is_noted)
        {
          base.target = base.is_guess || base.target == target ? target : Target::Anywhere;
          base.is_guess = false;
        }
        if (IsRamArea(target) && NeedsAlignment(op.inst))
          base.aligned = true;
        info.base_region = region_of[ra];
        info.base_again = first_access_done[ra] == region_of[ra];
        first_access_done[ra] = region_of[ra];
      }
    }
    UpdateHints(op.inst, info.effects, &hints);
    for (u32 written = static_cast<u32>(info.effects.out.regs & LIVE_GPRS); written != 0;
         written &= written - 1)
    {
      const u32 guest = static_cast<u32>(std::countr_zero(written));
      if (!IsBaseUpdate(op.inst, guest))
        region_of[guest] = 0;
    }
  }

  // The regions' targets, and the accesses that are left through each register. The gather pipe's
  // are the same for all registers.
  u16 pipe_uses = 0;
  std::array<u16, 32> uses{};
  for (u32 i = code_block.m_num_instructions; i-- > 0;)
  {
    const UGeckoInstruction inst = m_code_buffer[i].inst;
    OpInfo& info = m_op_info[i];
    if (info.hooked)
      uses.fill(0);
    if (m_code_buffer[i].skip)
      continue;
    for (u32 written = static_cast<u32>(info.effects.out.regs & LIVE_GPRS); written != 0;
         written &= written - 1)
    {
      const u32 guest = static_cast<u32>(std::countr_zero(written));
      if (!IsBaseUpdate(inst, guest))
        uses[guest] = 0;
    }
    if (info.target == Target::GatherPipe)
    {
      info.base_uses = ++pipe_uses;
    }
    else if (info.base_region != 0)
    {
      info.target = m_base_regions[info.base_region].target;
      if (IsRamArea(info.target))
        info.base_uses = ++uses[inst.RA];
    }
    else if (IsRamArea(info.target) && CanTrap(info.target) && !IsIndexedUpdate(inst) &&
             inst.RA != 0 && inst.RA != inst.RB)
    {
      info.goes_through_rb = uses[inst.RB] > uses[inst.RA];
      info.base_uses = ++uses[info.goes_through_rb ? inst.RB : inst.RA];
    }
  }
}

// Whether the instruction reads the guest register, and needs nothing but a host address from it.
bool JitArm11::NeedsOnlyAddress(u32 index, u32 guest) const
{
  const UGeckoInstruction inst = m_code_buffer[index].inst;
  if (IsBaseAccess(inst))
    return inst.RA == guest && !ReadsBaseValue(inst);
  const OpInfo& info = m_op_info[index];
  return info.base_uses != 0 && (info.goes_through_rb ? inst.RB : inst.RA) == guest &&
         !(IsIndexedIntegerStore(inst) && inst.RS == guest);
}

// One backward pass over the block. loop_live and loop_next_read are what the previous pass found
// for the start of the block. Returns what's live there.
JitArm11::LiveSet JitArm11::AnalyzeLiveness(const LiveSet& loop_live,
                                            const NextReads& loop_next_read, NextReads* next_read)
{
  const u32 count = code_block.m_num_instructions;
  *next_read = NextReads{};
  // Where the block loops, reads in the next round count too.
  const auto add_loop_reads = [&](u32 next_index) {
    const auto add = [next_index](u16* next, u16 in_loop) {
      if (in_loop != NEVER)
        *next = std::min<u16>(*next, static_cast<u16>(next_index + in_loop));
    };
    for (u32 guest = 0; guest < GUEST_COUNT; ++guest)
      add(&next_read->guests[guest], loop_next_read.guests[guest]);
    for (u32 fpr = 0; fpr < 32; ++fpr)
    {
      for (u32 half = 0; half < 2; ++half)
        add(&next_read->fprs[fpr][half], loop_next_read.fprs[fpr][half]);
    }
  };
  if (m_loops_at_end)
  {
    m_live_at_end = loop_live;
    add_loop_reads(count);
  }
  LiveSet live = m_live_at_end;
  // For the parts of short skips: the guest registers that are needed after one if it doesn't run,
  // and at the start of an else part if that does.
  u64 live_without = 0;
  u64 live_in_else = 0;
  for (u32 i = count; i-- > 0;)
  {
    const PPCAnalyst::CodeOp& op = m_code_buffer[i];
    OpInfo& info = m_op_info[i];
    info.live_exit = info.loops ? loop_live : info.live_target;
    info.live_after = info.always_leaves ? LiveSet{} : live;
    if (info.hooked && !op.skip)
      info.live_after = info.live_exit = LIVE_ALL;
    if (info.loops)
      add_loop_reads(i + 1);

    Effects e = info.effects;
    if (info.conditional)
    {
      if (i + 1 == count || !m_op_info[i + 1].conditional)
      {
        const bool has_else = i + 1 < count && m_code_buffer[i + 1].branchAction ==
                                                   PPCAnalyst::BranchAction::SkipElse;
        live_without = has_else ? live_in_else : live.regs;
        live_in_else = live.regs;
      }
      live_in_else = e.in.regs | (live_in_else & ~e.out.regs);
      info.kept = e.out.regs & live_without;
      e.in.regs |= info.kept;
    }
    live = e.in | ((info.live_after | info.live_exit) & ~e.out);
    if (info.hooked)
      live = LIVE_ALL;
    // Interrupts use the stack pointer (see JitArm11_Returns.cpp), and they may come where a memory
    // access or something else leaves the block.
    live.regs |= STEADY_GUEST_MASK;

    // When each guest register is read next, and whether at all before it's overwritten. A base
    // register that's only read for its address counts for the first access, which looks the host
    // address up.
    u64 reads = e.in.regs;
    if (info.base_again && info.base_uses != 0 && !m_same_addresses && ReadsOnlyAddress(op.inst))
      reads &= ~LiveGuest(op.inst.RA);
    const u64 guests = (e.in.regs | e.out.regs) & LIVE_GUESTS;
    const u32 guest_count = static_cast<u32>(std::popcount(guests));
    info.guest_count = static_cast<u8>(guest_count <= info.guests.size() ? guest_count : 0xFF);
    u32 n = 0;
    for (u64 rest = guests; rest != 0; rest &= rest - 1)
    {
      const u32 guest = static_cast<u32>(std::countr_zero(rest));
      if (guest_count <= info.guests.size())
      {
        info.guests[n] = static_cast<u8>(guest);
        info.next_read[n++] = next_read->guests[guest];
      }
      if ((reads & LiveGuest(guest)) != 0)
        next_read->guests[guest] = static_cast<u16>(i);
      else if ((e.out.regs & LiveGuest(guest)) != 0)
        next_read->guests[guest] = NEVER;
    }

    // The same for the FPRs.
    const u64 halves = e.in.fprs | e.out.fprs;
    n = 0;
    for (u32 rest = static_cast<u32>(halves | (halves >> 32)); rest != 0; rest &= rest - 1)
    {
      const u32 fpr = static_cast<u32>(std::countr_zero(rest));
      info.fprs[n] = static_cast<u8>(fpr);
      info.fpr_next_read[n++] = next_read->fprs[fpr];
      for (u32 half = 0; half < 2; ++half)
      {
        const u64 bit = LivePS0(fpr) << (half * 32);
        if ((e.in.fprs & bit) != 0)
          next_read->fprs[fpr][half] = static_cast<u16>(i);
        else if ((e.out.fprs & bit) != 0)
          next_read->fprs[fpr][half] = NEVER;
      }
    }
    info.fpr_count = static_cast<u8>(n);
  }
  return live;
}

// Which instructions are in functions whose calls the block has followed.
void JitArm11::AnalyzeCalls()
{
  m_followed_calls.clear();
  s16 call = NO_CALL;
  // The last instruction in the current function that has set LR, if that's a mtlr.
  std::optional<u32> sets_lr;
  for (u32 i = 0; i < code_block.m_num_instructions; ++i)
  {
    const PPCAnalyst::CodeOp& op = m_code_buffer[i];
    OpInfo& info = m_op_info[i];
    info.call = call;
    const bool is_return =
        call != NO_CALL && op.inst.OPCD == 19 &&
        (op.skip || op.branchAction == PPCAnalyst::BranchAction::FollowConditional);
    if (is_return)
    {
      // (So whatever that mtlr has got from the stack is what the call put into LR.)
      if (sets_lr)
      {
        m_op_info[*sets_lr].restores_return_address = true;
        if (OpInfo* const load = FindReturnAddressLoad(*sets_lr))
        {
          load->restores_return_address = true;
          load->effects.in = {};
        }
      }
      call = m_followed_calls[call].caller;
      sets_lr.reset();
    }
    else if (op.inst.OPCD == 31 && op.inst.SUBOP10 == 467 && GetSPR(op.inst) == SPR_LR)  // mtspr
    {
      sets_lr = i;
    }
    else if (op.branchAction == PPCAnalyst::BranchAction::Follow && op.inst.LK &&
             op.branchTo != op.address + 4)
    {
      m_followed_calls.push_back({.return_address = op.address + 4, .caller = call});
      call = static_cast<s16>(m_followed_calls.size() - 1);
      sets_lr.reset();
    }
  }
  m_call_at_end = call;
}

// The lwz that gets the return address from the stack for this mtlr. (The register is needed until
// then: the block may be left between the two.)
JitArm11::OpInfo* JitArm11::FindReturnAddressLoad(u32 mtlr)
{
  const u64 guest = LiveGuest(m_code_buffer[mtlr].inst.RS);
  for (u32 i = mtlr; i-- > 0 && m_op_info[i].call == m_op_info[mtlr].call;)
  {
    OpInfo& info = m_op_info[i];
    if (m_code_buffer[i].skip || (info.effects.out.regs & guest) == 0)
      continue;
    const bool is_load = m_code_buffer[i].inst.OPCD == 32;
    return is_load && !info.conditional && !info.hooked ? &info : nullptr;
  }
  return nullptr;
}

void JitArm11::AnalyzeBlock(u32 next_pc)
{
  const u32 count = code_block.m_num_instructions;
  if (m_op_info.size() < count)
    m_op_info.resize(count);
  m_looked_at.clear();
  m_exits.clear();
  m_code_ahead.clear();
  m_changes = {};
  m_undefined = {};

  u32 skip_end = 0;
  for (u32 i = 0; i < count; ++i)
  {
    const PPCAnalyst::CodeOp& op = m_code_buffer[i];
    OpInfo& info = m_op_info[i];
    info = OpInfo{};
    info.hooked = HLE::GetHookByAddress(op.address) != 0 ||
                  m_skipper.HasFunctionCheck(op.address, sizeof(UGeckoInstruction));
    if (op.skip)
    {
      // A return that's followed doesn't read LR, but it will if the block is left before it.
      if (op.inst.OPCD == 19)
        info.effects.in.regs = LiveGuest(GUEST_LR);
      continue;
    }
    info.effects =
        op.inst.OPCD == 17 ? GetSystemCallEffects(!op.canEndBlock) : GetEffects(op.inst, op.opinfo);
    m_changes |= info.effects.out;
    if (op.branchAction == PPCAnalyst::BranchAction::Skip ||
        op.branchAction == PPCAnalyst::BranchAction::SkipElse)
    {
      skip_end = i + 1 + op.skipCount;
      continue;
    }
    info.conditional = i < skip_end;
    info.can_leave = op.canEndBlock && op.branchAction != PPCAnalyst::BranchAction::Follow;
    if (!info.can_leave)
      continue;
    const bool is_b = op.inst.OPCD == 18;
    const bool is_conditional = IsConditionalForm(op.inst);
    info.always_leaves =
        is_b || (is_conditional && !DecrementsCounter(op.inst) && !ChecksCondition(op.inst));
  }

  AnalyzeCalls();
  AnalyzeLoop(next_pc);

  // What's needed where the block is left.
  PPCAnalyst::ReturnTracker returns;
  LiveSet unused_loads;
  for (u32 i = 0; i < count; ++i)
  {
    const PPCAnalyst::CodeOp& op = m_code_buffer[i];
    OpInfo& info = m_op_info[i];
    unused_loads &= ~(info.effects.in | info.effects.out);
    if (!op.skip)
      unused_loads |= GetLoads(op, info.effects);
    if (info.can_leave && !info.loops)
      m_exits.push_back({i, FindCodeAtExit(op, returns), unused_loads});
    const s16 next_call = i + 1 < count ? m_op_info[i + 1].call : m_call_at_end;
    if (info.call == next_call)
      returns.Update(op.inst, static_cast<u32>(info.effects.out.regs & LIVE_GPRS));
    else if (next_call != NO_CALL && m_followed_calls[next_call].caller == info.call)
      returns.Call(op.address + 4);
    else
      returns.Return();
  }
  const OpInfo& last = m_op_info[count - 1];
  if (!last.always_leaves && !m_loops_at_end)
    m_exits.push_back({count, FindCodeAhead(next_pc, returns), unused_loads});
  LookAhead();
  m_live_at_end = {};
  for (const BlockExit& exit : m_exits)
    (exit.index == count ? m_live_at_end : m_op_info[exit.index].live_target) = LiveAt(exit);

  if (!jo.memcheck && !IsDebuggingEnabled())
  {
    for (u32 i = 0; i + 1 < count; ++i)
      FindCRBitRead(i);
    for (u32 i = 0; i + 1 < count; ++i)
    {
      if (!m_code_buffer[i].skip)
        FindCompareBranch(i);
    }
  }
  AnalyzeBases();
  AnalyzePrefetches();

  // A loop's own needs at its start are found by going around until nothing changes.
  LiveSet live;
  NextReads loop_next_read;
  for (u32 pass = 0;; ++pass)
  {
    if (pass == MAX_LIVENESS_PASSES)
      live = LIVE_ALL;
    const LiveSet result = AnalyzeLiveness(live, loop_next_read, &m_first_read);
    if (m_loop_end == NO_LOOP || pass >= MAX_LIVENESS_PASSES ||
        (result == live && m_first_read == loop_next_read))
    {
      break;
    }
    live = result;
    loop_next_read = m_first_read;
  }

  for (const AddressRange& range : m_looked_at)
    code_block.m_physical_addresses.insert(range.start, range.end);
}
