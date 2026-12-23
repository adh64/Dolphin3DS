// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Floating point and paired single arithmetic, moves, compares and conversions. What isn't handled
// here returns false and runs through the interpreter instead.
//
// The results are those of Interpreter_FloatingPoint.cpp and Interpreter_Paired.cpp, except that
//   - multiply-adds round the product too (which changes the last bit sometimes), unless accurate
//     ones are asked for;
//   - subnormal numbers count as 0;
//   - the exception and result flags in the FPSCR aren't kept.
//
// Singles are computed as singles. That gives the same results as computing with doubles and
// rounding them, as the interpreter does.

#include <algorithm>
#include <array>
#include <bit>
#include <initializer_list>

#include "Common/Assert.h"
#include "Common/CommonTypes.h"
#include "Common/FloatUtils.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/Interpreter/Interpreter_FPUtils.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/JitArm11/JitArm11Offsets.h"
#include "Core/PowerPC/PPCAnalyst.h"
#include "Core/PowerPC/PowerPC.h"

using namespace Arm11Gen;
using namespace JitArm11Offsets;

// Calls from generated code (named, so that tests can recognize them).
namespace JitArm11Helpers
{
static u32 ReciprocalBits(u32 value)
{
  return std::bit_cast<u32>(static_cast<float>(
      Common::ApproximateReciprocal(static_cast<double>(std::bit_cast<float>(value)))));
}

static u32 ReciprocalSquareRootBits(u32 value)
{
  return std::bit_cast<u32>(static_cast<float>(
      Common::ApproximateReciprocalSquareRoot(static_cast<double>(std::bit_cast<float>(value)))));
}

static double ToDouble(u32 low, u32 high)
{
  return std::bit_cast<double>((u64{high} << 32) | low);
}

u32 ReciprocalHelper(u32 value)
{
  return ReciprocalBits(value);
}

u32 ReciprocalOfDoubleHelper(u32 low, u32 high)
{
  return std::bit_cast<u32>(static_cast<float>(Common::ApproximateReciprocal(ToDouble(low, high))));
}

u64 ReciprocalPairHelper(u32 ps0, u32 ps1)
{
  return (u64{ReciprocalBits(ps1)} << 32) | ReciprocalBits(ps0);
}

u64 ReciprocalPairOfDoubleHelper(u32 ps0_low, u32 ps0_high, u32 ps1)
{
  return (u64{ReciprocalBits(ps1)} << 32) | ReciprocalOfDoubleHelper(ps0_low, ps0_high);
}

u64 ReciprocalSquareRootHelper(u32 low, u32 high)
{
  return std::bit_cast<u64>(Common::ApproximateReciprocalSquareRoot(ToDouble(low, high)));
}

u64 ReciprocalSquareRootPairHelper(u32 ps0, u32 ps1)
{
  return (u64{ReciprocalSquareRootBits(ps1)} << 32) | ReciprocalSquareRootBits(ps0);
}

u64 ReciprocalSquareRootPairOfDoubleHelper(u32 ps0_low, u32 ps0_high, u32 ps1)
{
  const double ps0 = Common::ApproximateReciprocalSquareRoot(ToDouble(ps0_low, ps0_high));
  return (u64{ReciprocalSquareRootBits(ps1)} << 32) | std::bit_cast<u32>(static_cast<float>(ps0));
}

u32 ConvertToSingleHelper(u32 low, u32 high)
{
  return ConvertToSingle((u64{high} << 32) | low);
}

u32 ConvertToSingleFTZHelper(u32 low, u32 high)
{
  return ConvertToSingleFTZ((u64{high} << 32) | low);
}
}  // namespace JitArm11Helpers

using namespace JitArm11Helpers;

namespace
{
bool Contains(std::initializer_list<u32> sregs, u32 sreg)
{
  return std::find(sregs.begin(), sregs.end(), sreg) != sregs.end();
}
}  // namespace

// --- Arithmetic ---

bool JitArm11::DecodeArith(UGeckoInstruction inst, FPArith* op)
{
  switch (inst.SUBOP5)
  {
  case 18:
    *op = FPArith::Div;
    return true;
  case 20:
    *op = FPArith::Sub;
    return true;
  case 21:
    *op = FPArith::Add;
    return true;
  case 25:
    *op = FPArith::Mul;
    return true;
  case 28:
    *op = FPArith::MSub;
    return true;
  case 29:
    *op = FPArith::MAdd;
    return true;
  case 30:
    *op = FPArith::NMSub;
    return true;
  case 31:
    *op = FPArith::NMAdd;
    return true;
  default:
    return false;
  }
}

void JitArm11::EmitSingleArith(FPArith op, u32 d, u32 a, u32 b, u32 c, bool in_place)
{
  switch (op)
  {
  case FPArith::Add:
    VADD_S(d, a, b);
    return;
  case FPArith::Sub:
    VSUB_S(d, a, b);
    return;
  case FPArith::Mul:
    VMUL_S(d, a, c);
    return;
  case FPArith::Div:
    VDIV_S(d, a, b);
    return;
  default:
    break;
  }

  if (!in_place)
  {
    // The product of two singles fits into a double: only the sum is rounded.
    VCVT_D_from_S(0, a);
    VCVT_D_from_S(1, c);
    VCVT_D_from_S(2, b);
    EmitDoubleArith(op, 0, 0, 2, 1);
    VCVT_S_from_D(d, 0);
    return;
  }
  switch (op)
  {
  case FPArith::MAdd:
    VMLA_S(d, a, c);
    return;
  case FPArith::MSub:
    VNMLS_S(d, a, c);
    return;
  // VNMLA and VMLS would do these in one instruction, but negate the terms instead of the sum: when
  // they cancel out, the zero needs the other sign.
  case FPArith::NMAdd:
    VMLA_S(d, a, c);
    VNEG_S(d, d);
    return;
  default:  // NMSub
    VNMLS_S(d, a, c);
    VNEG_S(d, d);
    return;
  }
}

// D registers; d may be one of the operands. Uses d0, which can only be a.
void JitArm11::EmitDoubleArith(FPArith op, u32 d, u32 a, u32 b, u32 c)
{
  switch (op)
  {
  case FPArith::Add:
    VADD_D(d, a, b);
    return;
  case FPArith::Sub:
    VSUB_D(d, a, b);
    return;
  case FPArith::Mul:
    VMUL_D(d, a, c);
    return;
  case FPArith::Div:
    VDIV_D(d, a, b);
    return;
  default:
    break;
  }
  VMUL_D(0, a, c);
  if (op == FPArith::MAdd || op == FPArith::NMAdd)
    VADD_D(d, 0, b);
  else
    VSUB_D(d, 0, b);
  if (op == FPArith::NMAdd || op == FPArith::NMSub)
    VNEG_D(d, d);
}

// The interpreter's Force25Bit: rounds frC of a single instruction to 25 bits of mantissa.
void JitArm11::EmitForce25Bit(u32 d, u32 source)
{
  VMOV_D_to_RR(R2, R3, source);
  AND(R0, R2, Operand2::Imm(0x08000000));
  LSR(R2, R2, 27);
  ADDS(R2, R0, Operand2::Reg(R2, ST_LSL, 27));
  ADC(R3, R3, Operand2::Imm(0));
  VMOV_RR_to_D(d, R2, R3);
}

// Single instructions write their result to both halves.
JitArm11::FPForm JitArm11::FormOfSingleResult(u32 fpr) const
{
  return IsFPRLive(LivePS1(fpr)) ? FPForm::Duplicate : FPForm::Single;
}

bool JitArm11::CompileArith(UGeckoInstruction inst, FPArith op)
{
  const u32 fa = inst.FA;
  const u32 fb = inst.FB;
  const u32 fc = inst.FC;
  const u32 fd = inst.FD;
  const bool uses_b = UsesB(op);
  const bool uses_c = UsesC(op);

  const bool c_is_double = uses_c && IsDoubleOperand(fc);
  if (inst.OPCD == 63 || c_is_double || IsDoubleOperand(fa) || (uses_b && IsDoubleOperand(fb)))
  {
    LoadDouble(fa);
    if (uses_b)
      LoadDouble(fb);
    if (uses_c)
      LoadDouble(fc);
    const u32 a = DoubleReg(fa, 0);
    const u32 b = uses_b ? DoubleReg(fb, 2) : 0;
    u32 c = uses_c ? DoubleReg(fc, 1) : 0;
    if (inst.OPCD == 63)
    {
      KeepPS1(fd);
      const u32 d = DestFPR(fd);
      EmitDoubleArith(op, d, a, b, c);
      FinishFPR(fd, d, FPForm::Double);
      return true;
    }
    if (c_is_double)
    {
      EmitForce25Bit(1, c);
      c = 1;
    }
    EmitDoubleArith(op, 0, a, b, c);
    const u32 d = DestFPR(fd);
    VCVT_S_from_D(HalfReg(d, 0), 0);
    FinishFPR(fd, d, FormOfSingleResult(fd));
    return true;
  }

  LoadSingle(fa);
  if (uses_b)
    LoadSingle(fb);
  if (uses_c)
    LoadSingle(fc);
  const u32 a = SingleReg(fa);
  const u32 b = uses_b ? SingleReg(fb) : 0;
  const u32 c = uses_c ? SingleReg(fc) : 0;
  const bool in_place = IsMultiplyAdd(op) && !m_accurate_fmadds;
  const u32 d = in_place ? DestFPRWithCopy(fd, fb, false, {a, c}) : DestFPR(fd);
  EmitSingleArith(op, HalfReg(d, 0), a, b, c, in_place);
  FinishFPR(fd, d, FormOfSingleResult(fd));
  return true;
}

// --- Paired singles ---

u32 JitArm11::DestForHalves(u32 fpr, std::initializer_list<u32> sources0,
                            std::initializer_list<u32> sources1, bool* ps1_first)
{
  *ps1_first = false;
  const s8 host = m_regs.fpr_host[fpr];
  if (host >= 0)
  {
    const u32 dreg = static_cast<u32>(host);
    LockFPR(fpr);
    if (!Contains(sources1, HalfReg(dreg, 0)))
      return dreg;
    if (!Contains(sources0, HalfReg(dreg, 1)))
    {
      *ps1_first = true;
      return dreg;
    }
  }
  return AllocateFPReg(fpr);
}

// Gets both halves of these as singles, or returns false if one isn't.
bool JitArm11::LoadPairOperands(std::initializer_list<u32> fprs)
{
  for (const u32 fpr : fprs)
  {
    if (IsDoubleOperand(fpr))
      return false;
  }
  for (const u32 fpr : fprs)
    LoadPair(fpr);
  return true;
}

// S[sreg] = the result of a paired instruction for one half (of c: this one), computed with
// doubles. Uses R0, R2, R3 and d0-d2.
void JitArm11::EmitHalfWithDoubles(FPArith op, u32 sreg, u32 fa, u32 fb, u32 fc, u32 half,
                                   u32 c_half)
{
  const u32 a = EmitReadStateFPR(m_regs, fa, half, 0);
  const u32 b = UsesB(op) ? EmitReadStateFPR(m_regs, fb, half, 2) : 0;
  u32 c = 0;
  if (UsesC(op))
  {
    c = EmitReadStateFPR(m_regs, fc, c_half, 1);
    if (c_half == 0 && IsDoubleOperand(fc))
    {
      EmitForce25Bit(1, c);
      c = 1;
    }
  }
  EmitDoubleArith(op, 0, a, b, c);
  VCVT_S_from_D(sreg, 0);
}

// CompilePairedArith if ps0 of an operand is a double, or may be one.
void JitArm11::CompilePairedArithWithDoubles(FPArith op, u32 fd, u32 fa, u32 fb, u32 fc,
                                             u32 c_half_0, u32 c_half_1)
{
  const bool wants_ps0 = IsFPRLive(LivePS0(fd));
  const bool wants_ps1 = IsFPRLive(LivePS1(fd));
  if (wants_ps0)
  {
    LoadDouble(fa);
    if (UsesB(op))
      LoadDouble(fb);
  }
  if (UsesC(op) && ((wants_ps0 && c_half_0 == 0) || (wants_ps1 && c_half_1 == 0)))
    LoadDouble(fc);

  constexpr u32 RESULT = 0;
  if (!wants_ps1)
  {
    if (wants_ps0)
    {
      EmitHalfWithDoubles(op, RESULT, fa, fb, fc, 0, c_half_0);
      const u32 d = DestFPR(fd);
      VMOV_S(HalfReg(d, 0), RESULT);
      FinishFPR(fd, d, FPForm::Single);
    }
    return;
  }
  // (fd may be one of the operands, and the scratch registers are all needed.)
  constexpr Reg RESULT_0 = R1;
  if (wants_ps0)
  {
    EmitHalfWithDoubles(op, RESULT, fa, fb, fc, 0, c_half_0);
    VMOV_S_to_R(RESULT_0, RESULT);
  }
  EmitHalfWithDoubles(op, RESULT, fa, fb, fc, 1, c_half_1);
  const u32 d = DestFPR(fd);
  if (wants_ps0)
    VMOV_R_to_S(HalfReg(d, 0), RESULT_0);
  VMOV_S(HalfReg(d, 1), RESULT);
  FinishFPR(fd, d, FPForm::Pair);
}

// Both halves at once: (a.ps0, b.ps0, c's half c_half_0) and (a.ps1, b.ps1, c's half c_half_1).
bool JitArm11::CompilePairedArith(FPArith op, u32 fd, u32 fa, u32 fb, u32 fc, u32 c_half_0,
                                  u32 c_half_1)
{
  const bool uses_b = UsesB(op);
  const bool uses_c = UsesC(op);
  const bool in_place = IsMultiplyAdd(op) && !m_accurate_fmadds;
  const bool wants_ps0 = IsFPRLive(LivePS0(fd));
  const bool wants_ps1 = IsFPRLive(LivePS1(fd));

  const bool c_needs_ps1 = (c_half_0 == 1 && wants_ps0) || (c_half_1 == 1 && wants_ps1);
  if (!wants_ps0 && !wants_ps1)
    return true;
  if (IsDoubleOperand(fa) || (uses_b && IsDoubleOperand(fb)) || (uses_c && IsDoubleOperand(fc)))
  {
    CompilePairedArithWithDoubles(op, fd, fa, fb, fc, c_half_0, c_half_1);
    return true;
  }
  const auto load = [&](u32 fpr, bool with_ps1) {
    if (with_ps1)
      LoadPair(fpr);
    else
      LoadSingle(fpr);
  };
  load(fa, wants_ps1);
  if (uses_b)
    load(fb, wants_ps1);
  if (uses_c)
    load(fc, c_needs_ps1);

  if (!wants_ps1)
  {
    const u32 a = SingleReg(fa);
    const u32 b = uses_b ? SingleReg(fb) : 0;
    const u32 c = uses_c ? SingleReg(fc, c_half_0) : 0;
    const u32 d = in_place ? DestFPRWithCopy(fd, fb, false, {a, c}) : DestFPR(fd);
    EmitSingleArith(op, HalfReg(d, 0), a, b, c, in_place);
    FinishFPR(fd, d, FPForm::Single);
    return true;
  }

  // (What an operation doesn't use is the same for both halves.)
  const u32 a0 = SingleReg(fa, 0);
  const u32 a1 = SingleReg(fa, 1);
  const u32 b0 = uses_b ? SingleReg(fb, 0) : a0;
  const u32 b1 = uses_b ? SingleReg(fb, 1) : a1;
  const u32 c0 = uses_c ? SingleReg(fc, c_half_0) : a0;
  const u32 c1 = uses_c ? SingleReg(fc, c_half_1) : a1;
  if (a0 == a1 && b0 == b1 && c0 == c1)
  {
    const u32 d = in_place ? DestFPRWithCopy(fd, fb, false, {a0, c0}) : DestFPR(fd);
    EmitSingleArith(op, HalfReg(d, 0), a0, b0, c0, in_place);
    FinishFPR(fd, d, FPForm::Duplicate);
    return true;
  }

  bool ps1_first = false;
  const u32 d = in_place ? DestFPRWithCopy(fd, fb, true, {a0, a1, c0, c1}) :
                           DestForHalves(fd, {a0, b0, c0}, {a1, b1, c1}, &ps1_first);
  if (ps1_first)
    EmitSingleArith(op, HalfReg(d, 1), a1, b1, c1, in_place);
  if (wants_ps0)
    EmitSingleArith(op, HalfReg(d, 0), a0, b0, c0, in_place);
  if (!ps1_first)
    EmitSingleArith(op, HalfReg(d, 1), a1, b1, c1, in_place);
  FinishFPR(fd, d, FPForm::Pair);
  return true;
}

// ps_sum0: a.ps0 + b.ps1 and c.ps1. ps_sum1: c.ps0 and a.ps0 + b.ps1.
bool JitArm11::CompilePairedSum(UGeckoInstruction inst)
{
  const u32 fa = inst.FA;
  const u32 fb = inst.FB;
  const u32 fc = inst.FC;
  const u32 fd = inst.FD;
  const u32 sum_half = inst.SUBOP5 - 10;
  const u32 c_half = 1 - sum_half;
  if (IsDoubleOperand(fa) || IsDoubleOperand(fb) || IsDoubleOperand(fc))
  {
    constexpr u32 SUM = 0;
    constexpr u32 COPY = 1;
    const u32 copy = ReadSingleToStore(fc, c_half, COPY, ToSingle::Round);
    if (copy != COPY)
      VMOV_S(COPY, copy);
    // (d0 is taken.)
    LoadDouble(fa);
    const u32 a = EmitReadStateFPR(m_regs, fa, 0, 2);
    const u32 b = EmitReadStateFPR(m_regs, fb, 1, 1);
    VADD_D(1, a, b);
    VCVT_S_from_D(SUM, 1);
    const u32 d = DestFPR(fd);
    VMOV_S(HalfReg(d, sum_half), SUM);
    VMOV_S(HalfReg(d, c_half), COPY);
    FinishFPR(fd, d, FPForm::Pair);
    return true;
  }
  LoadSingle(fa);
  LoadPair(fb);
  if (c_half == 1)
    LoadPair(fc);
  else
    LoadSingle(fc);

  const u32 a = SingleReg(fa);
  const u32 b = SingleReg(fb, 1);
  const u32 c = SingleReg(fc, c_half);
  bool ps1_first = false;
  const u32 d = sum_half == 0 ? DestForHalves(fd, {a, b}, {c}, &ps1_first) :
                                DestForHalves(fd, {c}, {a, b}, &ps1_first);
  const auto sum = [&] { VADD_S(HalfReg(d, sum_half), a, b); };
  const auto move = [&] {
    if (c != HalfReg(d, c_half))
      VMOV_S(HalfReg(d, c_half), c);
  };
  if (ps1_first == (sum_half == 1))
  {
    sum();
    move();
  }
  else
  {
    move();
    sum();
  }
  FinishFPR(fd, d, FPForm::Pair);
  return true;
}

// --- Moves ---

// fd = half a_half of fa and half b_half of fb, both in registers as singles.
void JitArm11::EmitPairOfMoves(u32 fd, u32 fa, u32 a_half, u32 fb, u32 b_half)
{
  const u32 source0 = SingleReg(fa, a_half);
  const u32 source1 = SingleReg(fb, b_half);
  const bool wants_ps1 = IsFPRLive(LivePS1(fd));
  const bool pair = wants_ps1 && source0 != source1;

  // The register can be fd's own, or that of an operand that isn't needed any more, or a new one:
  // whichever takes the fewest moves.
  const auto can_take = [&](u32 fpr) {
    return fpr == fd || (NextFPRRead(fpr) == NEVER &&
                         (!IsFPRDirty(fpr) || !IsFPRLive(HalvesOf(GetForm(fpr), fpr))));
  };
  int best = -1;
  u32 best_moves = 3;
  for (const u32 fpr : {fd, fa, fb})
  {
    const s8 host = m_regs.fpr_host[fpr];
    if (host < 0 || !can_take(fpr))
      continue;
    const u32 dest0 = HalfReg(static_cast<u32>(host), 0);
    const u32 dest1 = HalfReg(static_cast<u32>(host), 1);
    if (source0 == dest1 && source1 == dest0)
      continue;  // that would take a third register
    const u32 moves = (source0 != dest0 ? 1 : 0) + (pair && source1 != dest1 ? 1 : 0);
    if (moves < best_moves)
    {
      best = host;
      best_moves = moves;
    }
  }

  u32 d;
  if (best >= 0)
  {
    d = static_cast<u32>(best);
    if (const s8 owner = m_fpr_cache_guest[d]; owner != static_cast<s8>(fd))
      ReleaseFPR(static_cast<u32>(owner));
    m_fpr_cache_locked |= 1U << d;
  }
  else
  {
    d = AllocateFPReg(fd);
  }

  const u32 dest0 = HalfReg(d, 0);
  const u32 dest1 = HalfReg(d, 1);
  const u32 source_dreg = source0 / 2;
  if (pair && source_dreg != d && source0 == HalfReg(source_dreg, 0) &&
      source1 == HalfReg(source_dreg, 1))
  {
    VMOV_D(d, source_dreg);
  }
  else
  {
    const bool ps1_first = pair && source1 == dest0;
    if (ps1_first)
      VMOV_S(dest1, source1);
    if (source0 != dest0)
      VMOV_S(dest0, source0);
    if (pair && !ps1_first && source1 != dest1)
      VMOV_S(dest1, source1);
  }
  FinishFPR(fd, d, pair ? FPForm::Pair : wants_ps1 ? FPForm::Duplicate : FPForm::Single);
}

// S registers: fneg, fabs or fnabs, or the same for a half of a pair.
void JitArm11::EmitSignChange(u32 op, u32 d, u32 source)
{
  if (op == 40)  // fneg
  {
    VNEG_S(d, source);
    return;
  }
  VABS_S(d, source);
  if (op == 136)  // fnabs
    VNEG_S(d, d);
}

// ps_merge00, ps_merge01, ps_merge10 and ps_merge11: a half of fa and one of fb.
bool JitArm11::CompilePairedMerge(UGeckoInstruction inst)
{
  const u32 fa = inst.FA;
  const u32 fb = inst.FB;
  const u32 fd = inst.FD;
  const u32 op = inst.SUBOP10;
  const u32 a_half = op >= 592 ? 1 : 0;
  const u32 b_half = op == 560 || op == 624 ? 1 : 0;
  const bool a_is_double = IsDoubleOperand(fa);
  if (!a_is_double && !IsDoubleOperand(fb))
  {
    // (One operand may be used with both halves.)
    if (a_half == 1 || (fa == fb && b_half == 1))
      LoadPair(fa);
    else
      LoadSingle(fa);
    if (b_half == 1)
      LoadPair(fb);
    else
      LoadSingle(fb);
    EmitPairOfMoves(fd, fa, a_half, fb, b_half);
    return true;
  }

  // Only ps0 can be a double, and stay one. (fd may be one of the operands.)
  constexpr u32 SCRATCH = 0;
  const auto copy_half = [this](u32 half, u32 fpr, u32 fpr_half) {
    const u32 dest = HalfReg(SCRATCH, half);
    if (const u32 source = ReadSingleToStore(fpr, fpr_half, dest, ToSingle::Round); source != dest)
      VMOV_S(dest, source);
  };
  copy_half(1, fb, b_half);
  if (a_half == 1 || !a_is_double)
  {
    copy_half(0, fa, a_half);
    const u32 d = DestFPR(fd);
    VMOV_D(d, SCRATCH);
    FinishFPR(fd, d, FPForm::Pair);
    return true;
  }
  LoadDouble(fa);
  FinishFPR(fd, DestFPRWithCopy(fd, fa, false, {}), FPForm::Double);
  if (IsFPRLive(LivePS1(fd)))
    VSTR_S(HalfReg(SCRATCH, 1), PPC_REG, SingleOffset(fd, 1));
  return true;
}

// ps_mr, ps_neg, ps_abs and ps_nabs.
bool JitArm11::CompilePairedMove(UGeckoInstruction inst)
{
  const u32 fb = inst.FB;
  const u32 fd = inst.FD;
  const u32 op = inst.SUBOP10;
  if (op == 72 && fd == fb)
    return true;
  if (IsDoubleOperand(fb))
  {
    // First ps0, like fmr and the others. Then ps1, which PowerPCState has.
    CompileFloatMove(inst);
    if (!IsFPRLive(LivePS1(fd)))
      return true;
    constexpr u32 SCRATCH = 0;
    VLDR_S(SCRATCH, PPC_REG, SingleOffset(fb, 1));
    if (op != 72)
      EmitSignChange(op, SCRATCH, SCRATCH);
    VSTR_S(SCRATCH, PPC_REG, SingleOffset(fd, 1));
    return true;
  }

  LoadPair(fb);
  if (op == 72)
  {
    EmitPairOfMoves(fd, fb, 0, fb, 1);
    return true;
  }
  const u32 b0 = SingleReg(fb, 0);
  const u32 b1 = SingleReg(fb, 1);
  bool ps1_first = false;
  const u32 d = DestForHalves(fd, {b0}, {b1}, &ps1_first);
  if (b0 == b1)
  {
    EmitSignChange(op, HalfReg(d, 0), b0);
    FinishFPR(fd, d, FPForm::Duplicate);
    return true;
  }
  if (ps1_first)
    EmitSignChange(op, HalfReg(d, 1), b1);
  EmitSignChange(op, HalfReg(d, 0), b0);
  if (!ps1_first)
    EmitSignChange(op, HalfReg(d, 1), b1);
  FinishFPR(fd, d, FPForm::Pair);
  return true;
}

// ps0, if its format is known.
bool JitArm11::CopyFPRInMemory(u32 dest, u32 source)
{
  const FPFormat format = UseFormat(m_regs, source);
  if (format == FPFormat::Unknown)
    return false;
  KeepPS1(dest);
  ReleaseFPR(dest);
  if (!IsFPRLive(LivePS0(dest)))
    return true;
  if (format == FPFormat::Single)
  {
    VLDR_S(0, PPC_REG, SingleOffset(source, 0));
    VSTR_S(0, PPC_REG, SingleOffset(dest, 0));
  }
  else
  {
    VLDR_D(0, PPC_REG, PS0DoubleOffset(source));
    VSTR_D(0, PPC_REG, PS0DoubleOffset(dest));
  }
  FormatChanges changes;
  AddFormatChange(m_regs, dest, format, &changes);
  EmitFormatChanges(changes);
  ApplyFormatChanges(&m_regs, changes);
  return true;
}

// fmr, fneg, fabs and fnabs: ps1 of fd stays as it is.
bool JitArm11::CompileFloatMove(UGeckoInstruction inst)
{
  const u32 fb = inst.FB;
  const u32 fd = inst.FD;
  const u32 op = inst.SUBOP10;
  if (op == 72)  // fmr
  {
    if (fd == fb)
      return true;
    if (m_regs.fpr_host[fb] < 0 && NextFPRRead(fb) == NEVER && NextFPRRead(fd) == NEVER &&
        CopyFPRInMemory(fd, fb))
    {
      return true;
    }
  }

  const bool is_double = IsDoubleOperand(fb);
  if (is_double)
    LoadDouble(fb);
  else
    LoadSingle(fb);
  KeepPS1(fd);
  const FPForm form = is_double ? FPForm::Double : FPForm::Single;
  if (op == 72)
  {
    FinishFPR(fd, DestFPRWithCopy(fd, fb, false, {}), form);
    return true;
  }
  const u32 d = DestFPR(fd);
  if (!is_double)
  {
    EmitSignChange(op, HalfReg(d, 0), SingleReg(fb));
  }
  else
  {
    const u32 b = static_cast<u32>(m_regs.fpr_host[fb]);
    if (op == 40)  // fneg
      VNEG_D(d, b);
    else
      VABS_D(d, b);
    if (op == 136)  // fnabs
      VNEG_D(d, d);
  }
  FinishFPR(fd, d, form);
  return true;
}

// fd = fa >= 0 ? fc : fb; ps1 of fd stays as it is.
bool JitArm11::CompileFloatSelect(UGeckoInstruction inst)
{
  const u32 fa = inst.FA;
  const u32 fb = inst.FB;
  const u32 fc = inst.FC;
  const u32 fd = inst.FD;
  // The value that's compared may be of another kind than the others.
  const bool a_is_double = IsDoubleOperand(fa);
  const bool is_double = IsDoubleOperand(fb) || IsDoubleOperand(fc);
  const auto load = [this](u32 fpr, bool as_double) {
    if (as_double)
      LoadDouble(fpr);
    else
      LoadSingle(fpr);
  };
  load(fa, a_is_double);
  load(fb, is_double);
  load(fc, is_double);
  KeepPS1(fd);

  if (GetForm(fa) == FPForm::Double)
    VCMPZ_D(static_cast<u32>(m_regs.fpr_host[fa]));
  else
    VCMPZ_S(SingleReg(fa));
  if (is_double)
  {
    const u32 b = DoubleReg(fb, 1);
    const u32 c = DoubleReg(fc, 2);
    const u32 d = DestFPR(fd);
    VMRS_APSR();
    if (d != b && d != c)
      VMOV_D(d, b);
    if (d == c)
      VMOV_D(d, b, CC_LT);
    else
      VMOV_D(d, c, CC_GE);
    FinishFPR(fd, d, FPForm::Double);
    return true;
  }
  const u32 b = SingleReg(fb);
  const u32 c = SingleReg(fc);
  const u32 d = DestFPR(fd);
  const u32 dest = HalfReg(d, 0);
  VMRS_APSR();
  if (dest != b && dest != c)
    VMOV_S(dest, b);
  if (dest == c)
    VMOV_S(dest, b, CC_LT);
  else
    VMOV_S(dest, c, CC_GE);
  FinishFPR(fd, d, FPForm::Single);
  return true;
}

bool JitArm11::CompilePairedSelect(UGeckoInstruction inst)
{
  const u32 fa = inst.FA;
  const u32 fb = inst.FB;
  const u32 fc = inst.FC;
  const u32 fd = inst.FD;
  if (!LoadPairOperands({fa, fb, fc}))
  {
    // First ps0, like fsel. Then ps1: if fd is one of the operands, PowerPCState has its old one.
    CompileFloatSelect(inst);
    if (!IsFPRLive(LivePS1(fd)))
      return true;
    constexpr u32 RESULT = 1;
    VCMPZ_S(ReadSingleToStore(fa, 1, 0, ToSingle::Round));
    const u32 b = ReadSingleToStore(fb, 1, RESULT, ToSingle::Round);
    const u32 c = ReadSingleToStore(fc, 1, 2, ToSingle::Round);
    VMRS_APSR();
    if (b != RESULT)
      VMOV_S(RESULT, b);
    VMOV_S(RESULT, c, CC_GE);
    VSTR_S(RESULT, PPC_REG, SingleOffset(fd, 1));
    return true;
  }

  const std::array<u32, 2> a = {SingleReg(fa, 0), SingleReg(fa, 1)};
  const std::array<u32, 2> c = {SingleReg(fc, 0), SingleReg(fc, 1)};
  const u32 d = DestFPRWithCopy(fd, fb, true, {a[0], a[1], c[0], c[1]});
  for (u32 half = 0; half < 2; ++half)
  {
    if (half == 0 || a[0] != a[1])
    {
      VCMPZ_S(a[half]);
      VMRS_APSR();
    }
    VMOV_S(HalfReg(d, half), c[half], CC_GE);
  }
  FinishFPR(fd, d, FPForm::Pair);
  return true;
}

// --- Compares ---

void JitArm11::EmitFloatCompareFlags(const Compare& compare)
{
  const u32 fa = compare.a;
  const u32 fb = static_cast<u32>(compare.b);
  const u32 half = compare.half;
  // (To get at ps1, LoadPair needs ps0 to be a single too.)
  if (IsDoubleOperand(fa) || IsDoubleOperand(fb))
  {
    const auto load = [&](u32 fpr, u32 scratch) {
      if (half == 0)
        LoadDouble(fpr);
      return half == 0 ? DoubleReg(fpr, scratch) : EmitReadStateFPR(m_regs, fpr, 1, scratch);
    };
    const u32 a = load(fa, 0);
    const u32 b = load(fb, 1);
    VCMP_D(a, b);
  }
  else
  {
    for (const u32 fpr : {fa, fb})
    {
      if (half == 0)
        LoadSingle(fpr);
      else
        LoadPair(fpr);
    }
    VCMP_S(SingleReg(fa, half), SingleReg(fb, half));
  }
  VMRS_APSR();
}

bool JitArm11::CompileFloatCompare(UGeckoInstruction inst)
{
  Compare compare;
  if (!DecodeCompare(inst, &compare))
    return false;
  if (m_info->compare_distance != 0)
  {
    // The branch does it.
    compare.valid = true;
    compare.or_bit = m_info->compare_or;
    m_compares[compare.field] = compare;
    return true;
  }
  if ((m_info->live_after.regs & LiveCR(compare.field)) != 0)
  {
    EmitFloatCompareFlags(compare);
    EmitFloatCRField(compare);
  }
  return true;
}

// --- Conversions ---

// fctiw and fctiwz: the integer goes to the low word of a double.
bool JitArm11::CompileFloatToInteger(UGeckoInstruction inst)
{
  const u32 fb = inst.FB;
  const u32 fd = inst.FD;
  const bool truncate = inst.SUBOP10 == 15;
  const bool is_double = IsDoubleOperand(fb);
  if (is_double)
    LoadDouble(fb);
  else
    LoadSingle(fb);
  KeepPS1(fd);
  const u32 d = DestFPR(fd);
  if (is_double)
  {
    const u32 b = static_cast<u32>(m_regs.fpr_host[fb]);
    if (truncate)
      VCVTZ_S32_from_D(d * 2, b);
    else
      VCVT_S32_from_D(d * 2, b);
  }
  else if (truncate)
  {
    VCVTZ_S32_from_S(d * 2, SingleReg(fb));
  }
  else
  {
    VCVT_S32_from_S(d * 2, SingleReg(fb));
  }
  VLDR_S(d * 2 + 1, PPC_REG, CTX_OFF(integer_high_word));
  FinishFPR(fd, d, FPForm::Double);
  return true;
}

// frsp: fb rounded to single, in both halves of fd.
bool JitArm11::CompileRoundToSingle(UGeckoInstruction inst)
{
  const u32 fb = inst.FB;
  const u32 fd = inst.FD;
  if (IsDoubleOperand(fb))
  {
    LoadDouble(fb);
    const u32 b = static_cast<u32>(m_regs.fpr_host[fb]);
    const u32 d = DestFPR(fd);
    VCVT_S_from_D(HalfReg(d, 0), b);
    FinishFPR(fd, d, FormOfSingleResult(fd));
    return true;
  }
  LoadSingle(fb);
  FinishFPR(fd, DestFPRWithCopy(fd, fb, false, {}), FormOfSingleResult(fd));
  return true;
}

bool JitArm11::IsNextUseDouble(u32 fpr) const
{
  const u16 next = NextFPRRead(fpr);
  return next != NEVER && next < m_op_info.size() && m_code_buffer[next].inst.OPCD == 63;
}

// fres, frsqrte, ps_res and ps_rsqrte: table lookups, done by a call.
bool JitArm11::CompileEstimate(UGeckoInstruction inst)
{
  const u32 fb = inst.FB;
  const u32 fd = inst.FD;
  const bool paired = inst.OPCD == 4;
  const bool square_root = inst.SUBOP5 == 26;

  const void* function;
  if (paired && IsDoubleOperand(fb))
  {
    LoadDouble(fb);
    VMOV_D_to_RR(R0, R1, static_cast<u32>(m_regs.fpr_host[fb]));
    LDR(R2, PPC_REG, SingleOffset(fb, 1));
    function = square_root ?
                   reinterpret_cast<const void*>(&ReciprocalSquareRootPairOfDoubleHelper) :
                   reinterpret_cast<const void*>(&ReciprocalPairOfDoubleHelper);
  }
  else if (paired)
  {
    LoadPair(fb);
    if (GetForm(fb) == FPForm::Pair)
    {
      VMOV_D_to_RR(R1, R0, static_cast<u32>(m_regs.fpr_host[fb]));
    }
    else
    {
      VMOV_S_to_R(R0, SingleReg(fb));
      MOV(R1, Op(R0));
    }
    function = square_root ? reinterpret_cast<const void*>(&ReciprocalSquareRootPairHelper) :
                             reinterpret_cast<const void*>(&ReciprocalPairHelper);
  }
  else if (square_root)
  {
    LoadDouble(fb);
    VMOV_D_to_RR(R0, R1, DoubleReg(fb, 0));
    KeepPS1(fd);
    function = reinterpret_cast<const void*>(&ReciprocalSquareRootHelper);
  }
  else if (IsDoubleOperand(fb))
  {
    LoadDouble(fb);
    VMOV_D_to_RR(R0, R1, static_cast<u32>(m_regs.fpr_host[fb]));
    function = reinterpret_cast<const void*>(&ReciprocalOfDoubleHelper);
  }
  else
  {
    LoadSingle(fb);
    VMOV_S_to_R(R0, SingleReg(fb));
    function = reinterpret_cast<const void*>(&ReciprocalHelper);
  }

  ForgetUnusedBases();
  ForgetUnusedFPRs();
  const KeptRegs kept = GetKeptRegs();
  BeginCall(kept);
  EmitCall(function);
  EndCall(kept);

  const u32 d = DestFPR(fd);
  if (paired)
  {
    VMOV_RR_to_D(d, R1, R0);  // ps0 is the high half
    FinishFPR(fd, d, FPForm::Pair);
  }
  else if (!square_root)
  {
    VMOV_R_to_S(HalfReg(d, 0), R0);
    FinishFPR(fd, d, FormOfSingleResult(fd));
  }
  else if (m_accurate_fmadds || IsNextUseDouble(fd))
  {
    VMOV_RR_to_D(d, R0, R1);
    FinishFPR(fd, d, FPForm::Double);
  }
  else
  {
    // The result has two bits more than a single, but isn't exact anyway: rounding it keeps what
    // follows fast.
    VMOV_RR_to_D(0, R0, R1);
    VCVT_S_from_D(HalfReg(d, 0), 0);
    FinishFPR(fd, d, FPForm::Single);
  }
  return true;
}

// --- Choosing the function for an instruction ---

// Opcodes 59 and 63.
bool JitArm11::CompileFloat(UGeckoInstruction inst)
{
  if (bJITFloatingPointOff || inst.Rc)
    return false;

  FPArith op;
  if (DecodeArith(inst, &op))
    return !m_fprf && CompileArith(inst, op);
  if (inst.OPCD == 59)
    return inst.SUBOP5 == 24 && !m_fprf && CompileEstimate(inst);  // fres

  switch (inst.SUBOP5)
  {
  case 23:  // fsel
    return CompileFloatSelect(inst);
  case 26:  // frsqrte
    return !m_fprf && CompileEstimate(inst);
  }
  switch (inst.SUBOP10)
  {
  case 0:   // fcmpu
  case 32:  // fcmpo
    return !m_fprf && CompileFloatCompare(inst);
  case 12:  // frsp
    return !m_fprf && CompileRoundToSingle(inst);
  case 14:  // fctiw
  case 15:  // fctiwz
    return CompileFloatToInteger(inst);
  case 40:   // fneg
  case 72:   // fmr
  case 136:  // fnabs
  case 264:  // fabs
    return CompileFloatMove(inst);
  default:
    return false;
  }
}

// Opcode 4, except for the loads and stores.
bool JitArm11::CompilePaired(UGeckoInstruction inst)
{
  if (bJITPairedOff || inst.Rc)
    return false;

  switch (inst.SUBOP10)
  {
  case 0:   // ps_cmpu0
  case 32:  // ps_cmpo0
  case 64:  // ps_cmpu1
  case 96:  // ps_cmpo1
    return !m_fprf && CompileFloatCompare(inst);
  case 40:   // ps_neg
  case 72:   // ps_mr
  case 136:  // ps_nabs
  case 264:  // ps_abs
    return CompilePairedMove(inst);
  case 528:  // ps_merge00
  case 560:  // ps_merge01
  case 592:  // ps_merge10
  case 624:  // ps_merge11
    return CompilePairedMerge(inst);
  }

  if (inst.SUBOP5 == 23)
    return CompilePairedSelect(inst);
  if (m_fprf)
    return false;
  FPArith op;
  if (DecodeArith(inst, &op))
    return CompilePairedArith(op, inst.FD, inst.FA, inst.FB, inst.FC, 0, 1);
  switch (inst.SUBOP5)
  {
  case 10:  // ps_sum0
  case 11:  // ps_sum1
    return CompilePairedSum(inst);
  case 12:  // ps_muls0
  case 13:  // ps_muls1
  {
    const u32 half = inst.SUBOP5 - 12;
    return CompilePairedArith(FPArith::Mul, inst.FD, inst.FA, inst.FB, inst.FC, half, half);
  }
  case 14:  // ps_madds0
  case 15:  // ps_madds1
  {
    const u32 half = inst.SUBOP5 - 14;
    return CompilePairedArith(FPArith::MAdd, inst.FD, inst.FA, inst.FB, inst.FC, half, half);
  }
  case 24:  // ps_res
  case 26:  // ps_rsqrte
    return CompileEstimate(inst);
  default:
    return false;
  }
}
