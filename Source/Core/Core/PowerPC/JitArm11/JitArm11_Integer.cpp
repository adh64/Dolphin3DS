// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Integer arithmetic, logic, rotates and shifts. Everything here must give exactly the results of
// Interpreter_Integer.cpp; what isn't handled (the forms with OE set, for example) returns false
// and runs through the interpreter instead.

#include <bit>

#include "Common/Assert.h"
#include "Common/BitUtils.h"
#include "Common/CommonTypes.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/JitArm11/JitArm11Offsets.h"
#include "Core/PowerPC/PowerPC.h"

using namespace Arm11Gen;
using namespace JitArm11Offsets;

namespace
{
// The ARM11 has no divide instruction. The results of invalid divisions are the interpreter's.
u32 DivideSignedHelper(s32 a, s32 b)
{
  if (b == 0 || (static_cast<u32>(a) == 0x80000000 && b == -1))
    return a < 0 ? 0xFFFFFFFF : 0;
  return static_cast<u32>(a / b);
}

u32 DivideUnsignedHelper(u32 a, u32 b)
{
  return b == 0 ? 0 : a / b;
}

u32 SignExtendedImmediate(UGeckoInstruction inst)
{
  return static_cast<u32>(static_cast<s32>(inst.SIMM_16));
}

// adde and the others that add XER[CA], and set it again.
bool AddsCarry(UGeckoInstruction inst)
{
  if (inst.OPCD != 31)
    return false;
  switch (inst.SUBOP10)
  {
  case 138:  // adde
  case 136:  // subfe
  case 202:  // addze
  case 234:  // addme
  case 200:  // subfze
  case 232:  // subfme
    return true;
  default:
    return false;
  }
}
}  // namespace

// --- Results ---

void JitArm11::FinishResult(u32 guest, Reg reg, bool rc)
{
  FinishGuest(guest, reg);
  if (rc)
    FinishRecordForm(guest, reg);
}

// CR0 from a result that's in reg and already the guest register's value.
void JitArm11::FinishRecordForm(u32 guest, Reg reg)
{
  if (m_info->compare_distance != 0)
  {
    // The branch does it.
    m_compares[0] = {.valid = true, .is_signed = true, .a = static_cast<u8>(guest)};
  }
  else if ((m_info->live_after.regs & LiveCR(0)) != 0)
  {
    EmitCRFromResult(reg);
  }
}

void JitArm11::LoadCarry(Reg scratch)
{
  if (m_carry_in_flags)
  {
    m_carry_in_flags = false;
    return;
  }
  LDRB(scratch, PPC_REG, PPCSTATE_OFF(xer_ca));
  CMP(scratch, Operand2::Imm(1));
}

void JitArm11::StoreCarry(Reg scratch)
{
  if (!NeedsCarry())
    return;
  // If the next instruction takes the carry from the flags, that's all. Until then, nothing
  // changes them: results are stored and moved with instructions that don't.
  const u32 next = m_op_index + 1;
  if (next < code_block.m_num_instructions && !m_op_info[next].hooked &&
      !m_code_buffer[next].skip && AddsCarry(m_code_buffer[next].inst) && !IsDebuggingEnabled() &&
      (m_info->effects.out.regs & (LiveCR(0) | STEADY_GUEST_MASK)) == 0)
  {
    m_carry_in_flags = true;
    return;
  }
  MOV(scratch, Operand2::Imm(0));
  ADC(scratch, scratch, Operand2::Imm(0));
  STRB(scratch, PPC_REG, PPCSTATE_OFF(xer_ca));
}

// --- Instructions whose operands are known ---

bool JitArm11::FoldInteger(UGeckoInstruction inst)
{
  const auto known = [this](u32 guest) { return IsConstant(guest); };
  const auto value = [this](u32 guest) { return ConstantValue(guest); };
  switch (inst.OPCD)
  {
  case 14:  // addi
  case 15:  // addis
  {
    const u32 imm =
        inst.OPCD == 15 ? SignExtendedImmediate(inst) << 16 : SignExtendedImmediate(inst);
    if (inst.RA != 0 && !known(inst.RA))
      return false;
    const u32 result = (inst.RA != 0 ? value(inst.RA) : 0) + imm;
    FinishConstant(inst.RD, result, MoveBaseWithGuest(inst.RD, inst.RA, imm));
    return true;
  }
  case 7:  // mulli
    if (!known(inst.RA))
      return false;
    FinishConstant(inst.RD, value(inst.RA) * SignExtendedImmediate(inst));
    return true;
  case 24:  // ori
  case 25:  // oris
  case 26:  // xori
  case 27:  // xoris
  {
    if (!known(inst.RS))
      return false;
    const u32 imm = (inst.OPCD & 1) != 0 ? inst.UIMM << 16 : inst.UIMM;
    FinishConstant(inst.RA, inst.OPCD <= 25 ? value(inst.RS) | imm : value(inst.RS) ^ imm);
    return true;
  }
  case 21:  // rlwinm
    if (inst.Rc || !known(inst.RS))
      return false;
    FinishConstant(inst.RA, std::rotl(value(inst.RS), static_cast<int>(inst.SH)) &
                                MakeRotationMask(inst.MB, inst.ME));
    return true;
  case 31:
    break;
  default:
    return false;
  }

  if (inst.Rc)
    return false;
  switch (inst.SUBOP10)
  {
  case 104:  // neg
    if (!known(inst.RA))
      return false;
    FinishConstant(inst.RD, 0U - value(inst.RA));
    return true;
  case 954:  // extsb
  case 922:  // extsh
    if (!known(inst.RS))
      return false;
    FinishConstant(inst.RA,
                   inst.SUBOP10 == 954 ?
                       static_cast<u32>(static_cast<s32>(static_cast<s8>(value(inst.RS)))) :
                       static_cast<u32>(static_cast<s32>(static_cast<s16>(value(inst.RS)))));
    return true;
  case 266:  // add
  case 40:   // subf
  case 235:  // mullw
  {
    if (!known(inst.RA) || !known(inst.RB))
      return false;
    const u32 a = value(inst.RA);
    const u32 b = value(inst.RB);
    FinishConstant(inst.RD, inst.SUBOP10 == 266 ? a + b : inst.SUBOP10 == 40 ? b - a : a * b);
    return true;
  }
  case 28:   // and
  case 60:   // andc
  case 444:  // or
  case 316:  // xor
  case 124:  // nor
  {
    if (!known(inst.RS) || !known(inst.RB))
      return false;
    const u32 s = value(inst.RS);
    const u32 b = value(inst.RB);
    FinishConstant(inst.RA, inst.SUBOP10 == 28  ? s & b :
                            inst.SUBOP10 == 60  ? s & ~b :
                            inst.SUBOP10 == 444 ? s | b :
                            inst.SUBOP10 == 316 ? s ^ b :
                                                  ~(s | b));
    return true;
  }
  default:
    return false;
  }
}

// For rD = rA + value: when both are the same register, its host address in the base cache moves
// along if it's still needed. Returns whether it did.
bool JitArm11::MoveBaseWithGuest(u32 rd, u32 ra, u32 value)
{
  if (rd != ra || !IsRamArea(MoveFacts({Target::MEM1}, value).area))
    return false;
  const int base = FindBase(ra);
  if (base < 0 || (!m_bases[base].pinned && NextBaseUse(ra) == NEVER))
    return false;
  MoveBase(base, static_cast<s32>(value));
  return true;
}

// --- Arithmetic and logic ---

// d = a * value
void JitArm11::EmitMultiply(Reg d, Reg a, u32 value)
{
  if (value == 0)
  {
    MOV(d, Operand2::Imm(0));
    return;
  }
  // (2^n - 1, 2^n or 2^n + 1) * 2^shift takes one or two shifts and additions.
  const u32 shift = static_cast<u32>(std::countr_zero(value));
  const u32 odd = value >> shift;
  if (odd == 1)
  {
    LSL(d, a, shift);
    return;
  }
  if (std::has_single_bit(odd - 1))
    ADD(d, a, Operand2::Reg(a, ST_LSL, static_cast<u32>(std::countr_zero(odd - 1))));
  else if (std::has_single_bit(odd + 1))
    RSB(d, a, Operand2::Reg(a, ST_LSL, static_cast<u32>(std::countr_zero(odd + 1))));
  else
  {
    MOVI2R(R1, value);
    MUL(d, a, R1);
    return;
  }
  if (shift != 0)
    LSL(d, d, shift);
}

bool JitArm11::CompileInteger(UGeckoInstruction inst)
{
  if (FoldInteger(inst))
    return true;

  // Sources come from ReadGuest (a cache register, or a scratch register), results go to
  // DestGuest's register. That may be one of the sources' registers, so it's only written when the
  // sources aren't needed any more.
  switch (inst.OPCD)
  {
  case 14:  // addi
  case 15:  // addis
  {
    const u32 imm =
        inst.OPCD == 15 ? SignExtendedImmediate(inst) << 16 : SignExtendedImmediate(inst);
    const bool keep_base = MoveBaseWithGuest(inst.RD, inst.RA, imm);
    const Facts facts = MoveFacts(GetFacts(inst.RA), imm);
    const Reg a = ReadGuest(inst.RA, R0);
    const Reg d = DestGuest(inst.RD, R0);
    if (imm != 0 || d != a)
      ADDI2R(d, a, imm, R1);
    FinishGuest(inst.RD, d, keep_base);
    SetFacts(inst.RD, facts);
    return true;
  }

  case 12:  // addic
  case 13:  // addic.
  {
    const u32 imm = SignExtendedImmediate(inst);
    const Reg a = ReadGuest(inst.RA, R0);
    const Reg d = DestGuest(inst.RD, R0);
    if (!NeedsCarry())
    {
      ADDI2R(d, a, imm, R1);
    }
    else
    {
      // The carry of a + imm is "no borrow" of a - (-imm), except for an imm of 0.
      Operand2 op2;
      if (Operand2::TryImm(imm, &op2))
      {
        ADDS(d, a, op2);
      }
      else if (Operand2::TryImm(0U - imm, &op2))
      {
        SUBS(d, a, op2);
      }
      else
      {
        MOVI2R(R1, imm);
        ADDS(d, a, Op(R1));
      }
      StoreCarry(R1);
    }
    FinishResult(inst.RD, d, inst.OPCD == 13);
    return true;
  }

  case 8:  // subfic: rD = imm - rA, CA = no borrow
  {
    const u32 imm = SignExtendedImmediate(inst);
    const Reg a = ReadGuest(inst.RA, R0);
    const Reg d = DestGuest(inst.RD, R0);
    Operand2 op2;
    if (Operand2::TryImm(imm, &op2))
    {
      RSBS(d, a, op2);
    }
    else
    {
      MOVI2R(R1, imm);
      SUBS(d, R1, Op(a));
    }
    StoreCarry(R1);
    FinishGuest(inst.RD, d);
    return true;
  }

  case 7:  // mulli
  {
    const Reg a = ReadGuest(inst.RA, R0);
    const Reg d = DestGuest(inst.RD, R0);
    EmitMultiply(d, a, SignExtendedImmediate(inst));
    FinishGuest(inst.RD, d);
    return true;
  }

  case 10:  // cmpli
  case 11:  // cmpi
    return CompileCompare(inst);

  case 24:  // ori
  case 25:  // oris
  case 26:  // xori
  case 27:  // xoris
  case 28:  // andi.
  case 29:  // andis.
  {
    const u32 imm = (inst.OPCD & 1) != 0 ? inst.UIMM << 16 : inst.UIMM;
    if (inst.OPCD <= 27 && imm == 0)
    {
      CopyGuestToGuest(inst.RA, inst.RS);  // nop is ori r0, r0, 0
      return true;
    }
    const Reg s = ReadGuest(inst.RS, R0);
    const Reg d = DestGuest(inst.RA, R0);
    if (inst.OPCD <= 25)
      ORRI2R(d, s, imm, R1);
    else if (inst.OPCD <= 27)
      EORI2R(d, s, imm, R1);
    else
      ANDI2R(d, s, imm, R1);
    FinishResult(inst.RA, d, inst.OPCD >= 28);
    return true;
  }

  case 20:  // rlwimi
  case 21:  // rlwinm
  case 23:  // rlwnm
    return CompileRotate(inst);

  case 31:
    break;

  default:
    return false;
  }

  // Opcode 31. The forms with OE set (bit 9 of SUBOP10) aren't matched and fall back.
  switch (inst.SUBOP10)
  {
  case 0:   // cmp
  case 32:  // cmpl
    return CompileCompare(inst);

  case 266:  // add
  case 10:   // addc
  case 138:  // adde
  {
    const Reg a = ReadGuest(inst.RA, R0);
    const Operand2 b = ReadOperand(inst.RB, R1);
    const Reg d = DestGuest(inst.RD, R0);
    if (inst.SUBOP10 == 138)
      LoadCarry(R2);
    const bool sets_carry = inst.SUBOP10 != 266 && NeedsCarry();
    if (inst.SUBOP10 == 138)
      sets_carry ? ADCS(d, a, b) : ADC(d, a, b);
    else
      sets_carry ? ADDS(d, a, b) : ADD(d, a, b);
    if (sets_carry)
      StoreCarry(R2);
    FinishResult(inst.RD, d, inst.Rc);
    return true;
  }

  case 40:   // subf
  case 8:    // subfc
  case 136:  // subfe
  {
    // rB - rA; the carry is "no borrow", as on ARM.
    const bool sets_carry = inst.SUBOP10 != 40 && NeedsCarry();
    Operand2 b_imm;
    if (IsConstant(inst.RB) && Operand2::TryImm(ConstantValue(inst.RB), &b_imm))
    {
      const Reg a = ReadGuest(inst.RA, R0);
      const Reg d = DestGuest(inst.RD, R0);
      if (inst.SUBOP10 == 136)
      {
        LoadCarry(R2);
        sets_carry ? RSCS(d, a, b_imm) : RSC(d, a, b_imm);
      }
      else
      {
        sets_carry ? RSBS(d, a, b_imm) : RSB(d, a, b_imm);
      }
      if (sets_carry)
        StoreCarry(R2);
      FinishResult(inst.RD, d, inst.Rc);
      return true;
    }
    const Operand2 a = ReadOperand(inst.RA, R0);
    const Reg b = ReadGuest(inst.RB, R1);
    const Reg d = DestGuest(inst.RD, R0);
    if (inst.SUBOP10 == 136)
    {
      LoadCarry(R2);
      sets_carry ? SBCS(d, b, a) : SBC(d, b, a);
    }
    else
    {
      sets_carry ? SUBS(d, b, a) : SUB(d, b, a);
    }
    if (sets_carry)
      StoreCarry(R2);
    FinishResult(inst.RD, d, inst.Rc);
    return true;
  }

  case 202:  // addze
  case 234:  // addme
  case 200:  // subfze
  case 232:  // subfme
  {
    const Reg a = ReadGuest(inst.RA, R0);
    const Reg d = DestGuest(inst.RD, R0);
    LoadCarry(R2);
    switch (inst.SUBOP10)
    {
    case 202:
      ADCS(d, a, Operand2::Imm(0));
      break;
    case 234:
      SBCS(d, a, Operand2::Imm(0));  // a + ~0 + CA
      break;
    case 200:
      RSCS(d, a, Operand2::Imm(0));  // ~a + 0 + CA
      break;
    case 232:
      MVN(R1, Operand2::Imm(0));
      SBCS(d, R1, Op(a));  // ~0 + ~a + CA
      break;
    }
    StoreCarry(R2);
    FinishResult(inst.RD, d, inst.Rc);
    return true;
  }

  case 104:  // neg
  {
    const Reg a = ReadGuest(inst.RA, R0);
    const Reg d = DestGuest(inst.RD, R0);
    RSB(d, a, Operand2::Imm(0));
    FinishResult(inst.RD, d, inst.Rc);
    return true;
  }

  case 235:  // mullw
  case 75:   // mulhw
  case 11:   // mulhwu
  {
    if (inst.SUBOP10 == 235 && (IsConstant(inst.RA) || IsConstant(inst.RB)))
    {
      const u32 other = IsConstant(inst.RA) ? inst.RB : inst.RA;
      const u32 value = ConstantValue(IsConstant(inst.RA) ? inst.RA : inst.RB);
      const Reg a = ReadGuest(other, R0);
      const Reg d = DestGuest(inst.RD, R0);
      EmitMultiply(d, a, value);
      FinishResult(inst.RD, d, inst.Rc);
      return true;
    }
    const Reg a = ReadGuest(inst.RA, R0);
    const Reg b = ReadGuest(inst.RB, R1);
    const Reg d = DestGuest(inst.RD, R0);
    if (inst.SUBOP10 == 235)
      MUL(d, a, b);
    else if (inst.SUBOP10 == 75)
      SMULL(R2, d, a, b);
    else
      UMULL(R2, d, a, b);
    FinishResult(inst.RD, d, inst.Rc);
    return true;
  }

  case 491:  // divw
  case 459:  // divwu
  {
    const Reg a = ReadGuest(inst.RA, R0);
    const Reg b = ReadGuest(inst.RB, R1);
    const Reg d = DestGuest(inst.RD, R0);
    if (a != R0)
      MOV(R0, Op(a));
    if (b != R1)
      MOV(R1, Op(b));
    ForgetUnusedBases();
    ForgetUnusedFPRs();
    const KeptRegs kept = GetKeptRegs();
    BeginCall(kept);
    EmitCall(inst.SUBOP10 == 491 ? reinterpret_cast<const void*>(&DivideSignedHelper) :
                                   reinterpret_cast<const void*>(&DivideUnsignedHelper));
    EndCall(kept);
    if (d != R0)
      MOV(d, Op(R0));
    FinishResult(inst.RD, d, inst.Rc);
    return true;
  }

  case 444:  // or
    if (inst.RS != inst.RB)
      break;
    // mr. Its CR0 comes from RS, as RA may not even be stored if nothing reads it.
    if (inst.Rc && m_info->compare_distance == 0 && (m_info->live_after.regs & LiveCR(0)) != 0)
      EmitCRFromResult(ReadGuest(inst.RS, R0));
    CopyGuestToGuest(inst.RA, inst.RS);
    if (inst.Rc && m_info->compare_distance != 0)
      FinishRecordForm(inst.RA, R0);
    return true;

  case 28:   // and
  case 60:   // andc
  case 412:  // orc
  case 316:  // xor
  case 124:  // nor
  case 476:  // nand
  case 284:  // eqv
    break;

  case 24:   // slw
  case 536:  // srw
  {
    // Shift amounts 32-63 give 0. ARM does the same for 32-255, so only bits 0-5 count.
    const Reg s = ReadGuest(inst.RS, R0);
    const Reg b = ReadGuest(inst.RB, R1);
    const Reg d = DestGuest(inst.RA, R0);
    AND(R1, b, Operand2::Imm(63));
    MOV(d, Operand2::RegShiftReg(s, inst.SUBOP10 == 24 ? ST_LSL : ST_LSR, R1));
    FinishResult(inst.RA, d, inst.Rc);
    return true;
  }

  case 792:  // sraw
  case 824:  // srawi
    return CompileShiftRightAlgebraic(inst);

  case 26:   // cntlzw
  case 954:  // extsb
  case 922:  // extsh
  {
    const Reg s = ReadGuest(inst.RS, R0);
    const Reg d = DestGuest(inst.RA, R0);
    if (inst.SUBOP10 == 26)
      CLZ(d, s);
    else if (inst.SUBOP10 == 954)
      SXTB(d, s);
    else
      SXTH(d, s);
    FinishResult(inst.RA, d, inst.Rc);
    return true;
  }

  default:
    return false;
  }

  // The logical instructions.
  const bool rb_only = (inst.SUBOP10 == 28 || inst.SUBOP10 == 444 || inst.SUBOP10 == 316 ||
                        inst.SUBOP10 == 124 || inst.SUBOP10 == 476 || inst.SUBOP10 == 284) &&
                       IsConstant(inst.RS);
  // A known operand goes second, where it may be an immediate; all but andc and orc allow that.
  const Reg s = ReadGuest(rb_only ? inst.RB : inst.RS, R0);
  const Operand2 b = ReadOperand(rb_only ? inst.RS : inst.RB, R1);
  const Reg d = DestGuest(inst.RA, R0);
  switch (inst.SUBOP10)
  {
  case 28:
    AND(d, s, b);
    break;
  case 60:
    BIC(d, s, b);
    break;
  case 444:
    ORR(d, s, b);
    break;
  case 412:
    MVN(R1, b);
    ORR(d, s, Op(R1));
    break;
  case 316:
    EOR(d, s, b);
    break;
  case 124:
    if (inst.RS == inst.RB)  // not
    {
      MVN(d, Op(s));
      break;
    }
    ORR(d, s, b);
    MVN(d, Op(d));
    break;
  case 476:
    AND(d, s, b);
    MVN(d, Op(d));
    break;
  case 284:
    EOR(d, s, b);
    MVN(d, Op(d));
    break;
  }
  FinishResult(inst.RA, d, inst.Rc);
  return true;
}

// --- Short skips ---

bool JitArm11::CanRunConditionally(UGeckoInstruction inst)
{
  u32 dest = inst.RA;
  switch (inst.OPCD)
  {
  case 7:   // mulli
  case 14:  // addi
  case 15:  // addis
    dest = inst.RD;
    break;
  case 20:  // rlwimi
  case 21:  // rlwinm
    if (inst.Rc)
      return false;
    break;
  case 24:  // ori
  case 25:  // oris
  case 26:  // xori
  case 27:  // xoris
    break;
  case 31:
    if (inst.Rc)
      return false;
    switch (inst.SUBOP10)
    {
    case 40:   // subf
    case 104:  // neg
    case 235:  // mullw
    case 266:  // add
      dest = inst.RD;
      break;
    case 24:   // slw
    case 26:   // cntlzw
    case 28:   // and
    case 60:   // andc
    case 124:  // nor
    case 284:  // eqv
    case 316:  // xor
    case 412:  // orc
    case 444:  // or
    case 476:  // nand
    case 536:  // srw
    case 922:  // extsh
    case 954:  // extsb
      break;
    default:
      return false;
    }
    break;
  default:
    return false;
  }
  // The steady guest registers would have to be checked again.
  return SteadyIndex(dest) < 0;
}

// The code only runs if m_skip_condition says so, but the state of the register cache has to be
// right in either case. So whatever changes that comes first, without a condition, and keeps the
// flags: loading registers, and making room for them.
void JitArm11::CompileConditional(const PPCAnalyst::CodeOp& op)
{
  const u64 written = m_info->effects.out.regs;
  if ((written & m_info->live_after.regs) == 0)
    return;
  const u32 dest = static_cast<u32>(std::countr_zero(written));
  const auto load = [this](u32 guest) {
    const Reg reg = CACHE_REGS[m_regs.host[guest]];
    if (IsConstant(guest))
      MOVI2R(reg, ConstantValue(guest));
    else
      LDR(reg, PPC_REG, GuestOffset(guest));
    m_regs.loaded |= LiveGuest(guest);
  };
  for (u64 rest = m_info->effects.in.regs & ~written; rest != 0; rest &= rest - 1)
  {
    const u32 guest = static_cast<u32>(std::countr_zero(rest));
    if ((m_regs.loaded & LiveGuest(guest)) == 0 && !IsConstant(guest) &&
        AllocateCacheReg(guest) >= 0)
    {
      load(guest);
    }
  }
  const Facts old_facts = GetFacts(dest);
  if (m_regs.host[dest] < 0 && AllocateCacheReg(dest) < 0)
  {
    // The new value goes to PowerPCState, where the old one has to be, too.
    FlushGuests(m_info->kept);
  }
  else if ((m_regs.loaded & written) == 0 &&
           ((m_info->kept | m_info->effects.in.regs) & written) != 0)
  {
    load(dest);
  }
  LockCacheRegs();

  SetCondition(m_skip_condition);
  const bool is_compiled = CompileInteger(op.inst);
  SetCondition(CC_AL);
  ASSERT(is_compiled);

  const Facts new_facts = GetFacts(dest);
  SetFacts(dest, {old_facts.area == new_facts.area ? new_facts.area : Target::Anywhere,
                  old_facts.aligned && new_facts.aligned});
}

// --- Rotates and shifts ---

// d = rotl(s, shift) & mask
void JitArm11::EmitRotateAndMask(Reg d, Reg s, u32 shift, u32 mask)
{
  if (mask == 0xFFFFFFFF)
  {
    ROR(d, s, 32 - shift);
    return;
  }

  // Where the bits of s << shift end up; the others of the rotated value are s >> (32 - shift).
  const u32 left = 0xFFFFFFFFU << shift;
  const bool only_left = (mask & ~left) == 0;
  const bool only_right = (mask & left) == 0;
  if (only_left && mask == left)
  {
    LSL(d, s, shift);
    return;
  }
  if (only_right && mask == ~left)
  {
    LSR(d, s, 32 - shift);
    return;
  }
  if (mask == 0xFF && (shift & 7) == 0)
  {
    UXTB_ROR(d, s, (32 - shift) & 31);
    return;
  }
  if (mask == 0xFFFF && (shift & 7) == 0)
  {
    UXTH_ROR(d, s, (32 - shift) & 31);
    return;
  }

  // One more instruction can clear the rest. What the shift clears may be in its mask or not.
  const u32 cleared = only_left ? ~left : only_right ? left : 0;
  Operand2 op2;
  const bool can_and = Operand2::TryImm(mask, &op2) || Operand2::TryImm(mask | cleared, &op2);
  const bool can_bic =
      !can_and && (Operand2::TryImm(~mask, &op2) || Operand2::TryImm(~mask & ~cleared, &op2));
  if (can_and || can_bic)
  {
    Reg value = s;
    if (shift != 0)
    {
      if (only_left)
        LSL(d, s, shift);
      else if (only_right)
        LSR(d, s, 32 - shift);
      else
        ROR(d, s, 32 - shift);
      value = d;
    }
    if (can_and)
      AND(d, value, op2);
    else
      BIC(d, value, op2);
    return;
  }

  // Two shifts do for a field that ends up at one end of the register.
  const u32 low = static_cast<u32>(std::countr_zero(mask));
  const u32 width = static_cast<u32>(std::popcount(mask));
  const u32 source_low = (low - shift) & 31;
  if (std::has_single_bit((static_cast<u64>(mask) >> low) + 1) && source_low + width <= 32)
  {
    if (low == 0)
    {
      LSL(d, s, 32 - source_low - width);
      LSR(d, d, 32 - width);
      return;
    }
    if (low + width == 32)
    {
      LSR(d, s, source_low);
      LSL(d, d, low);
      return;
    }
  }

  if (shift == 0)
  {
    ANDI2R(d, s, mask, R1);
    return;
  }
  MOVI2R(R1, mask);
  AND(d, R1, Operand2::Reg(s, ST_ROR, 32 - shift));
}

bool JitArm11::CompileRotate(UGeckoInstruction inst)
{
  const u32 mask = MakeRotationMask(inst.MB, inst.ME);

  if (inst.OPCD == 21)  // rlwinm
  {
    if (inst.SH == 0 && mask == 0xFFFFFFFF && !inst.Rc)
    {
      CopyGuestToGuest(inst.RA, inst.RS);
      return true;
    }
    const Reg s = ReadGuest(inst.RS, R0);
    const Reg d = DestGuest(inst.RA, R0);
    EmitRotateAndMask(d, s, inst.SH, mask);
    FinishResult(inst.RA, d, inst.Rc);
    SetFacts(inst.RA, {Target::Anywhere, (mask & 3) == 0});
    return true;
  }

  if (inst.OPCD == 23)  // rlwnm
  {
    const Reg s = ReadGuest(inst.RS, R0);
    const Reg b = ReadGuest(inst.RB, R1);
    const Reg d = DestGuest(inst.RA, R0);
    // Rotate right by 32 - n; ARM looks at bits 0-4 if any of bits 0-7 are set.
    RSB(R1, b, Operand2::Imm(0));
    MOV(d, Operand2::RegShiftReg(s, ST_ROR, R1));
    if (mask != 0xFFFFFFFF)
      ANDI2R(d, d, mask, R1);
    FinishResult(inst.RA, d, inst.Rc);
    return true;
  }

  // rlwimi: the bits in mask come from the rotated rS, the others stay.
  if (mask == 0xFFFFFFFF)
  {
    const Reg s = ReadGuest(inst.RS, R0);
    const Reg d = DestGuest(inst.RA, R0);
    ROR(d, s, 32 - inst.SH);
    FinishResult(inst.RA, d, inst.Rc);
    return true;
  }
  if (IsConstant(inst.RS))
  {
    const u32 bits = std::rotl(ConstantValue(inst.RS), static_cast<int>(inst.SH)) & mask;
    const Reg a = ReadGuest(inst.RA, R0);
    const Reg d = DestGuest(inst.RA, R0);
    if (bits != mask)
      ANDI2R(d, a, ~mask, R1);
    if (bits != 0)
      ORRI2R(d, bits != mask ? d : a, bits, R1);
    FinishResult(inst.RA, d, inst.Rc);
    return true;
  }
  const Reg s = ReadGuest(inst.RS, R1);
  const Reg a = ReadGuest(inst.RA, R0);
  const Reg d = DestGuest(inst.RA, R0);
  if (mask == 0xFFFF0000 && (inst.SH == 0 || inst.SH == 16))
  {
    PKHBT(d, a, s, inst.SH);
  }
  else if (mask == 0x0000FFFF && inst.SH == 0)
  {
    PKHBT(d, s, a, 0);
  }
  else if (mask == 0x0000FFFF && inst.SH == 16)
  {
    PKHTB(d, a, s, 16);
  }
  else
  {
    // a ^ ((a ^ rotated) & mask)
    EOR(R1, a, Operand2::Reg(s, ST_ROR, (32 - inst.SH) & 31));
    ANDI2R(R1, R1, mask, R2);
    EOR(d, a, Op(R1));
  }
  FinishResult(inst.RA, d, inst.Rc);
  return true;
}

// sraw and srawi: CA says that a negative number wasn't divided evenly.
bool JitArm11::CompileShiftRightAlgebraic(UGeckoInstruction inst)
{
  if (inst.SUBOP10 == 824 && inst.SH != 0 && CompileDivideByPowerOf2(inst))
    return true;

  const bool needs_carry = NeedsCarry();
  const Reg s = ReadGuest(inst.RS, R0);
  if (inst.SUBOP10 == 792)
  {
    const Reg b = ReadGuest(inst.RB, R1);
    const Reg d = DestGuest(inst.RA, R0);
    // Amounts of 32 and more leave only the sign, as on ARM.
    AND(R1, b, Operand2::Imm(63));
    if (!needs_carry)
    {
      MOV(d, Operand2::RegShiftReg(s, ST_ASR, R1));
    }
    else
    {
      MOV(R2, Operand2::RegShiftReg(s, ST_ASR, R1));
      MOV(R3, Operand2::RegShiftReg(R2, ST_LSL, R1));
      CMP(R3, Op(s));
      MOV(R3, Operand2::Imm(0));
      MOV(R3, Operand2::Reg(s, ST_LSR, 31), CC_NE);
      STRB(R3, PPC_REG, PPCSTATE_OFF(xer_ca));
      MOV(d, Op(R2));
    }
    FinishResult(inst.RA, d, inst.Rc);
    return true;
  }

  const Reg d = DestGuest(inst.RA, R0);
  if (needs_carry)
  {
    if (inst.SH == 0)
    {
      MOV(R1, Operand2::Imm(0));
    }
    else
    {
      MOVS(R1, Operand2::Reg(s, ST_LSL, 32 - inst.SH));  // what gets shifted out
      MOV(R1, Operand2::Reg(s, ST_LSR, 31), CC_NE);
    }
    STRB(R1, PPC_REG, PPCSTATE_OFF(xer_ca));
  }
  ASR(d, s, inst.SH);
  FinishResult(inst.RA, d, inst.Rc);
  return true;
}

// srawi rA, rS, n; addze rD, rA: how compilers divide by 2^n.
bool JitArm11::CompileDivideByPowerOf2(UGeckoInstruction inst)
{
  const u32 next = m_op_index + 1;
  if (inst.Rc || next >= code_block.m_num_instructions || IsDebuggingEnabled())
    return false;
  const PPCAnalyst::CodeOp& next_op = m_code_buffer[next];
  const OpInfo& next_info = m_op_info[next];
  const UGeckoInstruction add = next_op.inst;
  if (next_op.skip || next_info.hooked || add.OPCD != 31 || add.SUBOP10 != 202 || add.Rc ||
      add.RA != inst.RA || add.RD == 2 || add.RD == 13 ||
      (next_info.live_after.regs & LIVE_CA) != 0 ||
      (add.RD != inst.RA && (next_info.live_after.regs & LiveGuest(inst.RA)) != 0))
  {
    return false;
  }

  // Negative numbers get 2^n - 1 added first, so that the shift rounds them up.
  const Reg s = ReadGuest(inst.RS, R0);
  if (inst.SH == 1)
  {
    ADD(R0, s, Operand2::Reg(s, ST_LSR, 31));
  }
  else
  {
    ASR(R1, s, 31);
    ADD(R0, s, Operand2::Reg(R1, ST_LSR, 32 - inst.SH));
  }
  m_op_info[next].merged = true;
  // The value of rA in between is never seen.
  ForgetBase(inst.RA);
  MarkWritten(inst.RA);
  m_regs.dirty &= ~LiveGuest(inst.RA);
  ReleaseCacheReg(inst.RA);
  BeginOp(next);
  const Reg d = DestGuest(add.RD, R0);
  ASR(d, R0, inst.SH);
  FinishGuest(add.RD, d);
  return true;
}
