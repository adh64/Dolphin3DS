// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Compares, branches, condition register logic and system registers. Everything here must give
// exactly the results of Interpreter_Branch.cpp, Interpreter_Integer.cpp (the compares) and
// Interpreter_SystemRegisters.cpp; what isn't handled returns false and runs through the
// interpreter instead.

#include <cstring>
#include <utility>

#include "Common/BitUtils.h"
#include "Common/CommonTypes.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/JitArm11/JitArm11Offsets.h"
#include "Core/PowerPC/PPCAnalyst.h"
#include "Core/PowerPC/PowerPC.h"

using namespace Arm11Gen;
using namespace JitArm11Offsets;

namespace
{
// The bits of a CR field's 64-bit value (see ConditionRegister.h) in its high word.
constexpr u32 CR_HIGH_SO = 1U << (PowerPC::CR_EMU_SO_BIT - 32);
constexpr u32 CR_HIGH_NOT_GT = 1U << (63 - 32);
constexpr u32 CR_HIGH_LT = 1U << (PowerPC::CR_EMU_LT_BIT - 32);
constexpr u32 CR_HIGH_NOT_ZERO = 1;  // means nothing by itself, but keeps the value from being 0

// What a bit of the CR field means for the flags of an FP compare. or_bit: a bit that a cror added
// to the EQ bit, or -1.
constexpr Cond FloatCondition(u32 bit, s8 or_bit)
{
  switch (bit)
  {
  case 0:
    return CC_MI;
  case 1:
    return CC_GT;
  case 2:
    return or_bit == 0 ? CC_LS : or_bit == 1 ? CC_GE : CC_EQ;
  default:
    return CC_VS;
  }
}
}  // namespace

// --- Compares ---

// Makes the last instruction set the flags, if it computed the guest register's value and nothing
// jumps in behind it. The flags then only say whether that's zero or negative.
bool JitArm11::SetFlagsWithLastResult(u32 guest)
{
  if ((m_regs.loaded & LiveGuest(guest)) == 0)
    return false;
  // (This may be what computes it.)
  const Reg reg = ReadGuest(guest, R0);
  if (m_return_point == GetCodePtr())
    return false;
  u8* const location = GetWritableCodePtr() - sizeof(u32);
  u32 instruction;
  std::memcpy(&instruction, location, sizeof(instruction));
  // A data processing instruction: not a load or store, a multiply, a compare or CLZ.
  if ((instruction >> 28) != CC_AL || (instruction & 0x0C000000) != 0 ||
      (instruction & 0x02000090) == 0x90 || (instruction & 0x01800000) == 0x01000000 ||
      ((instruction >> 12) & 15) != static_cast<u32>(reg))
  {
    return false;
  }
  instruction |= 1U << 20;
  std::memcpy(location, &instruction, sizeof(instruction));
  return true;
}

Reg JitArm11::EmitCompareFlags(const Compare& compare, bool needs_low)
{
  if (compare.is_float)
  {
    EmitFloatCompareFlags(compare);
    return R2;
  }
  const Reg a = ReadGuest(compare.a, R0);
  if (compare.b >= 0)
  {
    const Operand2 b = ReadOperand(static_cast<u32>(compare.b), R1);
    if (needs_low)
    {
      SUBS(R2, a, b);
      return R2;
    }
    CMP(a, b);
    return a;
  }
  if (compare.imm == 0)
  {
    CMP(a, Operand2::Imm(0));
    return a;
  }
  if (!needs_low)
  {
    CMPI2R(a, compare.imm, R1);
    return a;
  }
  Operand2 imm;
  if (Operand2::TryImm(compare.imm, &imm))
  {
    SUBS(R2, a, imm);
  }
  else if (Operand2::TryImm(0U - compare.imm, &imm))
  {
    ADDS(R2, a, imm);
  }
  else
  {
    MOVI2R(R1, compare.imm);
    SUBS(R2, a, Op(R1));
  }
  return R2;
}

// The field's value: low is 0 if equal; bit 62 says less; and the whole is positive if greater.
void JitArm11::EmitCRField(u32 field, bool is_signed, Reg low)
{
  const Cond less = is_signed ? CC_LT : CC_LO;
  if (!m_so_possible)
  {
    MOV(R3, Operand2::Imm(0));
    MOV(R3, Operand2::Imm(CR_HIGH_NOT_GT | CR_HIGH_LT), less);
  }
  else
  {
    // "Equal" sets bit 63, so that SO can't make the value positive.
    MOV(R3, Operand2::Imm(CR_HIGH_NOT_GT));
    MOV(R3, Operand2::Imm(0), is_signed ? CC_GT : CC_HI);
    MOV(R3, Operand2::Imm(CR_HIGH_NOT_GT | CR_HIGH_LT), less);
    LDRB(R1, PPC_REG, PPCSTATE_OFF(xer_so_ov));
    AND(R1, R1, Operand2::Imm(2));
    ORR(R3, R3, Operand2::Reg(R1, ST_LSL, PowerPC::CR_EMU_SO_BIT - 32 - 1));
  }
  if (low == R2)
  {
    STRD(R2, PPC_REG, CROffset(field));
  }
  else
  {
    STR(low, PPC_REG, CROffset(field));
    STR(R3, PPC_REG, CROffset(field) + 4);
  }
}

// The same for FPRs. Unordered is the SO bit, whatever XER[SO] is.
void JitArm11::EmitFloatCRField(const Compare& compare)
{
  MOV(R2, Operand2::Imm(1));
  MOV(R2, Operand2::Imm(0), FloatCondition(2, compare.or_bit));
  MOV(R3, Operand2::Imm(0));
  if (compare.or_bit == 1)
    MOV(R3, Operand2::Imm(CR_HIGH_NOT_ZERO), CC_GT);
  MOV(R3, Operand2::Imm(CR_HIGH_NOT_GT | CR_HIGH_LT), CC_MI);
  MOV(R3, Operand2::Imm(CR_HIGH_NOT_GT | CR_HIGH_SO), CC_VS);
  STRD(R2, PPC_REG, CROffset(compare.field));
}

void JitArm11::EmitCompareField(const Compare& compare, Reg low)
{
  if (compare.is_float)
    EmitFloatCRField(compare);
  else
    EmitCRField(compare.field, compare.is_signed, low);
}

void JitArm11::EmitCRFromResult(Reg value)
{
  if (m_so_possible)
  {
    CMP(value, Operand2::Imm(0));
    EmitCRField(0, true, value);
    return;
  }
  // The sign, without the SO bit.
  ASR(R3, value, 31);
  BIC(R3, R3, Operand2::Imm(CR_HIGH_SO));
  STR(value, PPC_REG, CROffset(0));
  STR(R3, PPC_REG, CROffset(0) + 4);
}

void JitArm11::EmitPendingCompares(const Compares& compares, const RegState& regs)
{
  for (const Compare& compare : compares)
  {
    if (!compare.valid)
      continue;
    if (compare.is_float)
    {
      const u32 b = EmitReadStateFPR(regs, static_cast<u32>(compare.b), compare.half, 1);
      const u32 a = EmitReadStateFPR(regs, compare.a, compare.half, 0);
      VCMP_D(a, b);
      VMRS_APSR();
      EmitFloatCRField(compare);
      continue;
    }
    const Reg a = ReadStateGuest(regs, compare.a, R0);
    if (compare.b >= 0)
    {
      SUBS(R2, a, Op(ReadStateGuest(regs, static_cast<u32>(compare.b), R1)));
    }
    else
    {
      MOVI2R(R1, compare.imm);
      SUBS(R2, a, Op(R1));
    }
    EmitCRField(compare.field, compare.is_signed, R2);
  }
}

bool JitArm11::CompileCompare(UGeckoInstruction inst)
{
  Compare compare;
  if (!DecodeCompare(inst, &compare))
    return false;
  if (m_info->compare_distance != 0)
  {
    // The branch does it.
    compare.valid = true;
    m_compares[compare.field] = compare;
    return true;
  }
  if ((m_info->live_after.regs & LiveCR(compare.field)) != 0)
  {
    const Reg low = EmitCompareFlags(compare, true);
    EmitCompareField(compare, low);
  }
  return true;
}

// Sets the flags for a bit of a CR field and returns the condition that means "set".
Cond JitArm11::EmitTestCRBit(u32 bit)
{
  const s32 offset = CROffset(bit >> 2);
  switch (bit & 3)
  {
  case 0:  // LT
    LDR(R3, PPC_REG, offset + 4);
    TST(R3, Operand2::Imm(CR_HIGH_LT));
    return CC_NE;
  case 1:  // GT: the 64-bit value is at least 1
    LDRD(R2, PPC_REG, offset);
    CMP(R2, Operand2::Imm(1));
    SBCS(R3, R3, Operand2::Imm(0));
    return CC_GE;
  case 2:  // EQ
    LDR(R2, PPC_REG, offset);
    CMP(R2, Operand2::Imm(0));
    return CC_EQ;
  default:  // SO
    LDR(R3, PPC_REG, offset + 4);
    TST(R3, Operand2::Imm(CR_HIGH_SO));
    return CC_NE;
  }
}

// --- Branches ---

// The branch is taken at this point of the main path.
void JitArm11::EmitTakenBranch(const PPCAnalyst::CodeOp& op, u32 cycles)
{
  if (op.branchAction == PPCAnalyst::BranchAction::IdleLoop)
    EmitIdleExit(m_regs, op.branchTo, cycles);
  else if (m_info->loops && m_in_loop)
    EmitLoopBack(cycles, m_info->live_exit);
  else if (op.inst.LK && op.branchTo != op.address + 4)
    EmitCallExit(m_regs, op.branchTo, op.address + 4, cycles, m_info->live_exit);
  else
    EmitExit(m_regs, op.branchTo, cycles, m_info->live_exit);
}

// The way on from a bclr or bcctr that's taken.
void JitArm11::EmitBranchToRegister(RegState* regs, u32 guest, bool link, u32 pc, u32 cycles,
                                    const LiveSet& live)
{
  if ((regs->constant & LiveGuest(guest)) != 0)
  {
    const u32 destination = regs->value[guest] & ~3U;
    // Back from a call that the block has followed.
    if (!link && regs->call != NO_CALL &&
        destination == m_followed_calls[regs->call].return_address)
    {
      regs->call = m_followed_calls[regs->call].caller;
    }
    if (link)
    {
      SetConstant(regs, GUEST_LR, pc + 4);
      EmitCallExit(*regs, destination, pc + 4, cycles, LIVE_ALL);
    }
    else
    {
      EmitExit(*regs, destination, cycles, live);
    }
  }
  else if (!link && guest == GUEST_LR)
  {
    EmitReturnExit(*regs, cycles, live);
  }
  else
  {
    BIC(R0, ReadStateGuest(*regs, guest, R0), Operand2::Imm(3));
    if (link)
    {
      SetConstant(regs, GUEST_LR, pc + 4);
      EmitIndirectCallExit(*regs, pc + 4, cycles);
    }
    else
    {
      EmitIndirectExit(*regs, cycles);
    }
  }
}

bool JitArm11::CompileBranch(UGeckoInstruction inst)
{
  const PPCAnalyst::CodeOp& op = *js.op;
  const u32 pc = op.address;
  const u32 cycles = js.downcountAmount;

  if (inst.OPCD == 18)  // b
  {
    if (op.branchAction == PPCAnalyst::BranchAction::SkipElse)
    {
      m_skip_condition = Invert(m_skip_condition);
      return true;
    }
    if (inst.LK)
    {
      EmitDrawCallCheck(op.branchTo, pc + 4, cycles);
      FinishConstant(GUEST_LR, pc + 4);
    }
    if (op.branchAction == PPCAnalyst::BranchAction::Follow)
      return true;
    EmitTakenBranch(op, cycles);
    m_block_ended = true;
    return true;
  }

  const bool is_bc = inst.OPCD == 16;
  const bool is_bcctr = inst.OPCD == 19 && inst.SUBOP10 == 528;
  const bool link = is_bc ? inst.LK : inst.LK_3;
  const bool decrements = (inst.BO & BO_DONT_DECREMENT_FLAG) == 0;
  const bool checks = (inst.BO & BO_DONT_CHECK_CONDITION) == 0;
  if (is_bcctr && decrements)
    return false;  // an invalid form

  if (!decrements && !checks)
  {
    // Always taken.
    if (is_bc)
    {
      if (link)
        FinishConstant(GUEST_LR, pc + 4);
      if (op.branchAction == PPCAnalyst::BranchAction::Follow)
        return true;
      EmitTakenBranch(op, cycles);
      m_block_ended = true;
      return true;
    }
    RegState regs = m_regs;
    EmitBranchToRegister(&regs, is_bcctr ? GUEST_CTR : GUEST_LR, link, pc, cycles,
                         m_info->live_exit);
    m_block_ended = true;
    return true;
  }

  // The counter first: its new value is stored whether the branch is taken or not.
  Cond taken = CC_AL;
  FixupBranch counter_says_no;
  if (decrements)
  {
    const Reg old_value = ReadGuest(GUEST_CTR, R0);
    const Reg value = DestGuest(GUEST_CTR, R0);
    if (checks)
      SUB(value, old_value, Operand2::Imm(1));
    else
      SUBS(value, old_value, Operand2::Imm(1));
    FinishGuest(GUEST_CTR, value);  // keeps the flags
    taken = (inst.BO & BO_BRANCH_IF_CTR_0) != 0 ? CC_EQ : CC_NE;
    if (checks)
    {
      // Register states only fork after all of this.
      CMP(value, Operand2::Imm(0));
      counter_says_no = B(Invert(taken));
    }
  }

  // Then the condition. The CR field of a compare done here is stored where something reads it.
  bool store_cr_at_exit = false;
  bool store_cr_after = false;
  Compare compare{};
  Reg low = R2;
  if (checks)
  {
    const u32 field = inst.BI >> 2;
    Cond set;
    if (m_compares[field].valid)
    {
      compare = m_compares[field];
      const bool with_zero =
          !compare.is_float && compare.b < 0 && compare.imm == 0 && compare.is_signed;
      const bool live_after = (m_info->live_after.regs & LiveCR(field)) != 0;
      const bool live_exit = (m_info->live_exit.regs & LiveCR(field)) != 0;
      const u32 bit = inst.BI & 3;
      // Flags of an instruction that computed the value only say whether it's zero or negative.
      bool from_result = false;
      if (m_compare_flags_valid)
      {
        low = m_compare_low;
      }
      else if (with_zero && bit != 1 && !m_info->compare_again && !live_after && !live_exit &&
               SetFlagsWithLastResult(compare.a))
      {
        from_result = true;
      }
      else
      {
        low = EmitCompareFlags(compare, live_after || live_exit || m_info->compare_again);
      }
      if (live_after && live_exit)
      {
        EmitCompareField(compare, low);
      }
      else
      {
        store_cr_after = live_after;
        store_cr_at_exit = live_exit;
      }
      if (compare.is_float)
        set = FloatCondition(bit, compare.or_bit);
      else if (bit == 0)
        set = from_result ? CC_MI : compare.is_signed ? CC_LT : CC_LO;
      else if (bit == 1)
        set = compare.is_signed ? CC_GT : CC_HI;
      else
        set = CC_EQ;
      m_compare_low = low;
      m_compare_flags_valid = m_info->compare_again;
      m_compares[field].valid = m_info->compare_again;
    }
    else
    {
      set = EmitTestCRBit(inst.BI);
    }
    taken = (inst.BO & BO_BRANCH_IF_TRUE) != 0 ? set : Invert(set);
  }

  if (op.branchAction == PPCAnalyst::BranchAction::Skip)
  {
    m_skip_condition = Invert(taken);
  }
  else if (is_bc && m_info->loops && m_in_loop)
  {
    // Usually taken: in the main path.
    const RegState regs = m_regs;
    const auto bases = m_bases;
    const FixupBranch not_taken = B(Invert(taken));
    if (store_cr_at_exit)
      EmitCompareField(compare, low);
    // The compare is done, whatever a branch after this one says.
    const Compares pending = std::exchange(m_compares, Compares{});
    EmitLoopBack(cycles, m_info->live_exit);
    m_compares = pending;
    m_regs = regs;
    m_bases = bases;
    SetJumpTarget(not_taken);
    MarkReturnPoint();
  }
  else
  {
    const bool goes_on_at_target = op.branchAction == PPCAnalyst::BranchAction::FollowConditional;
    const SlowBranch exit = BranchToSlow(goes_on_at_target ? Invert(taken) : taken);
    AddFarCode(exit.branch, [this, regs = exit.regs, &op, inst, is_bc, is_bcctr, link, pc, cycles,
                             store_cr_at_exit, compare, low, goes_on_at_target,
                             live = m_info->live_exit]() mutable {
      if (store_cr_at_exit)
        EmitCompareField(compare, low);
      if (!is_bc && !goes_on_at_target)
      {
        EmitBranchToRegister(&regs, is_bcctr ? GUEST_CTR : GUEST_LR, link, pc, cycles, live);
        return;
      }
      if (link)
        SetConstant(&regs, GUEST_LR, pc + 4);
      if (op.branchAction == PPCAnalyst::BranchAction::IdleLoop)
        EmitIdleExit(regs, op.branchTo, cycles);
      else if (link)
        EmitCallExit(regs, op.branchTo, pc + 4, cycles, live);
      else
        EmitExit(regs, ExitAddress(op), cycles, live);
    });
  }

  if (store_cr_after)
    EmitCompareField(compare, low);
  if (counter_says_no.ptr)
  {
    SetJumpTarget(counter_says_no);
    MarkReturnPoint();
  }
  return true;
}

// --- The condition register ---

// dest = the bit (0 or 1). Also uses R2 and R3.
void JitArm11::EmitReadCRBit(u32 bit, Reg dest)
{
  const s32 offset = CROffset(bit >> 2);
  switch (bit & 3)
  {
  case 0:  // LT
    LDR(dest, PPC_REG, offset + 4);
    LSL(dest, dest, 1);
    LSR(dest, dest, 31);
    break;
  case 1:  // GT
    LDRD(R2, PPC_REG, offset);
    CMP(R2, Operand2::Imm(1));
    SBCS(R3, R3, Operand2::Imm(0));
    MOV(dest, Operand2::Imm(0));
    MOV(dest, Operand2::Imm(1), CC_GE);
    break;
  case 2:  // EQ
    LDR(dest, PPC_REG, offset);
    CLZ(dest, dest);
    LSR(dest, dest, 5);
    break;
  default:  // SO
    LDR(dest, PPC_REG, offset + 4);
    LSL(dest, dest, 63 - PowerPC::CR_EMU_SO_BIT);
    LSR(dest, dest, 31);
    break;
  }
}

// Sets a CR bit to the value of a register (0 or 1); known: -1, or the value. Like the other JITs,
// but the exact 64-bit values differ: only the four bits they stand for matter.
void JitArm11::EmitWriteCRBit(u32 bit, Reg value, int known)
{
  const s32 offset = CROffset(bit >> 2);
  LDRD(R2, PPC_REG, offset);
  if ((bit & 3) != 1)
  {
    // A value of 0 is "equal, not greater". Changing any other bit of it could make it positive,
    // so it says "not greater" explicitly first. Low word 0 also keeps saying "equal".
    ORRS(R1, R2, Op(R3));
    ORR(R3, R3, Operand2::Imm(CR_HIGH_NOT_GT), CC_EQ);
  }
  const auto insert = [&](u32 high_bit, bool inverted) {
    if (known >= 0)
    {
      if ((known != 0) != inverted)
        ORR(R3, R3, Operand2::Imm(high_bit));
      else
        BIC(R3, R3, Operand2::Imm(high_bit));
      return;
    }
    CMP(value, Operand2::Imm(0));
    ORR(R3, R3, Operand2::Imm(high_bit), inverted ? CC_EQ : CC_NE);
    BIC(R3, R3, Operand2::Imm(high_bit), inverted ? CC_NE : CC_EQ);
  };
  switch (bit & 3)
  {
  case 0:  // LT
    insert(CR_HIGH_LT, false);
    break;
  case 1:  // GT: positive, and not 0
    insert(CR_HIGH_NOT_GT, true);
    ORR(R3, R3, Operand2::Imm(CR_HIGH_NOT_ZERO));
    break;
  case 2:  // EQ: the low word is 0
    if (known >= 0)
    {
      MOV(R2, Operand2::Imm(known != 0 ? 0 : 1));
    }
    else
    {
      EOR(R2, value, Operand2::Imm(1));
    }
    ORR(R3, R3, Operand2::Imm(CR_HIGH_NOT_ZERO));
    break;
  default:  // SO
    insert(CR_HIGH_SO, false);
    break;
  }
  STRD(R2, PPC_REG, offset);
}

bool JitArm11::CompileConditionLogic(UGeckoInstruction inst)
{
  if (inst.SUBOP10 == 0)  // mcrf
  {
    if (inst.CRFS != inst.CRFD && (m_info->live_after.regs & LiveCR(inst.CRFD)) != 0)
    {
      LDRD(R2, PPC_REG, CROffset(inst.CRFS));
      STRD(R2, PPC_REG, CROffset(inst.CRFD));
    }
    return true;
  }

  if ((m_info->live_after.regs & LiveCR(inst.CRBD >> 2)) == 0)
    return true;
  const bool same = inst.CRBA == inst.CRBB;
  if (same && (inst.SUBOP10 == 193 || inst.SUBOP10 == 129))  // crclr
  {
    EmitWriteCRBit(inst.CRBD, R0, 0);
    return true;
  }
  if (same && (inst.SUBOP10 == 289 || inst.SUBOP10 == 417))  // crset
  {
    EmitWriteCRBit(inst.CRBD, R0, 1);
    return true;
  }

  EmitReadCRBit(inst.CRBB, R1);
  if (!same)
    EmitReadCRBit(inst.CRBA, R0);
  const Reg a = same ? R1 : R0;
  switch (inst.SUBOP10)
  {
  case 257:  // crand
    AND(R0, a, Op(R1));
    break;
  case 129:  // crandc
    BIC(R0, a, Op(R1));
    break;
  case 449:  // cror
    ORR(R0, a, Op(R1));
    break;
  case 417:  // crorc
    EOR(R1, R1, Operand2::Imm(1));
    ORR(R0, a, Op(R1));
    break;
  case 193:  // crxor
    EOR(R0, a, Op(R1));
    break;
  case 225:  // crnand
    AND(R0, a, Op(R1));
    EOR(R0, R0, Operand2::Imm(1));
    break;
  case 33:  // crnor
    ORR(R0, a, Op(R1));
    EOR(R0, R0, Operand2::Imm(1));
    break;
  case 289:  // creqv
    EOR(R0, a, Op(R1));
    EOR(R0, R0, Operand2::Imm(1));
    break;
  default:
    return false;
  }
  EmitWriteCRBit(inst.CRBD, R0, -1);
  return true;
}

// --- System registers ---

namespace
{
// SPRs that are plain memory for mtspr: nothing happens when they change.
bool IsPlainSPRToWrite(u32 spr)
{
  return spr == SPR_SRR0 || spr == SPR_SRR1 || (spr >= SPR_SPRG0 && spr <= SPR_SPRG3) ||
         spr == SPR_DSISR || spr == SPR_DAR || (spr >= SPR_GQR0 && spr < SPR_GQR0 + 8) ||
         spr == SPR_DMAU;
}

// SPRs that mfspr just reads.
bool IsPlainSPRToRead(u32 spr)
{
  return IsPlainSPRToWrite(spr) || spr == SPR_HID0 || spr == SPR_HID1 || spr == SPR_HID2 ||
         spr == SPR_HID4 || spr == SPR_PVR || spr == SPR_L2CR || spr == SPR_DMAL ||
         (spr >= SPR_IBAT0U && spr <= SPR_DBAT3L) || spr == SPR_SDR;
}
}  // namespace

bool JitArm11::CompileSystemRegister(UGeckoInstruction inst)
{
  const u32 spr = GetSPR(inst);
  const bool read = inst.SUBOP10 == 339;  // mfspr
  if (spr == SPR_LR || spr == SPR_CTR)
  {
    const u32 guest = spr == SPR_LR ? GUEST_LR : GUEST_CTR;
    if (m_info->restores_return_address)
      FinishConstant(GUEST_LR, m_followed_calls[m_info->call].return_address);
    else
      CopyGuest(read ? inst.RD : guest, read ? guest : inst.RD);
    return true;
  }
  if (spr > 1023 || SPROffset(spr) >= 4096)
    return false;
  if (read)
  {
    if (!IsPlainSPRToRead(spr) || !IsSupervisorMode())
      return false;
    const Reg d = DestGuest(inst.RD, R0);
    LDR(d, PPC_REG, SPROffset(spr));
    REV(d, d);
    FinishGuest(inst.RD, d);
    return true;
  }
  if (!IsPlainSPRToWrite(spr) || !IsSupervisorMode())
    return false;
  REV(R3, ReadGuest(inst.RD, R0));
  STR(R3, PPC_REG, SPROffset(spr));
  if (spr >= SPR_GQR0 && spr < SPR_GQR0 + 8)
  {
    const u32 gqr = spr - SPR_GQR0;
    m_gqr_checked &= ~(1U << gqr);
    if (IsConstant(inst.RD))
    {
      m_gqr_checked |= 1U << gqr;
      m_gqr_value[gqr] = ConstantValue(inst.RD);
    }
  }
  return true;
}

// In user mode the interpreter raises an exception for these instructions. Games never leave
// supervisor mode, so generated code only checks when compiling.
bool JitArm11::IsSupervisorMode() const
{
  return m_ppc_state.msr.PR == 0;
}

// Whether blocks may go on after an mtmsr that changes nothing but EE. CompileMtmsr mustn't refuse
// it then.
bool JitArm11::CanPassInterruptSwitches() const
{
  return !bJITOff && !bJITSystemRegistersOff && IsSupervisorMode();
}

bool JitArm11::CompileMfmsr(UGeckoInstruction inst)
{
  if (!IsSupervisorMode())
    return false;
  const Reg d = DestGuest(inst.RD, R0);
  LDR(d, PPC_REG, PPCSTATE_OFF(msr));
  REV(d, d);
  FinishGuest(inst.RD, d);
  return true;
}

// OSDisableInterrupts and OSRestoreInterrupts, called all the time, change nothing but EE.
void JitArm11::EmitInterruptSwitch(UGeckoInstruction inst)
{
  const u32 next_pc = js.op->address + 4;
  const u32 cycles = js.downcountAmount;
  const Reg value = ReadGuest(inst.RS, R0);
  REV(R3, value);
  STR(R3, PPC_REG, PPCSTATE_OFF(msr));
  if (js.op->turnsInterruptsOff)
    return;

  // With interrupts on, pending exceptions are taken here.
  UReg_MSR ee{};
  ee.EE = 1;
  TST(value, Operand2::Imm(ee.Hex));
  LDR(R2, PPC_REG, PPCSTATE_OFF(Exceptions), CC_NE);
  CMP(R2, Operand2::Imm(0), CC_NE);
  const SlowBranch pending = BranchToSlow(CC_NE);
  AddFarCode(pending.branch, [this, regs = pending.regs, compares = m_compares, next_pc, cycles] {
    EmitPendingCompares(compares, regs);
    EmitExceptionExit(regs, next_pc, cycles);
  });
}

bool JitArm11::CompileMtmsr(UGeckoInstruction inst)
{
  if (!js.op->canEndBlock)
  {
    EmitInterruptSwitch(inst);
    return true;
  }
  if (!IsSupervisorMode() || js.op->branchAction != PPCAnalyst::BranchAction::Normal)
    return false;

  UReg_MSR ee{};
  ee.EE = 1;
  const u32 pc = js.op->address;
  const u32 cycles = js.downcountAmount;
  FlushRegs();
  const Reg value = ReadGuest(inst.RS, R0);
  LDR(R1, PPC_REG, PPCSTATE_OFF(msr));
  REV(R1, R1);
  EOR(R2, value, Op(R1));
  BICS(R2, R2, Operand2::Imm(ee.Hex));
  const SlowBranch other_bits = BranchToSlow(CC_NE);
  // With interrupts on, pending exceptions are taken here.
  LDR(R2, PPC_REG, PPCSTATE_OFF(Exceptions));
  TST(value, Operand2::Imm(ee.Hex));
  MOV(R2, Operand2::Imm(0), CC_EQ);
  CMP(R2, Operand2::Imm(0));
  const SlowBranch pending = BranchToSlow(CC_NE);
  REV(R3, value);
  STR(R3, PPC_REG, PPCSTATE_OFF(msr));

  const auto interpret = [this, inst, info = js.op->opinfo, pc, cycles](const RegState& regs) {
    EmitExitStores(regs, LIVE_ALL);  // before the call, which doesn't keep all registers
    StorePC(pc, pc + 4);
    EmitInterpreterCall(inst, info);
    EmitSubtractCycles(cycles);
    BL(m_dispatch_npc);
  };
  AddFarCode(other_bits.branch, [interpret, regs = other_bits.regs] { interpret(regs); });
  AddFarCode(pending.branch, [interpret, regs = pending.regs] { interpret(regs); });
  EmitExit(m_regs, pc + 4, cycles, LIVE_ALL);
  m_block_ended = true;
  return true;
}
