// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A small emitter for 32-bit ARM (A32) code, limited to what the ARM11 MPCore of the Nintendo 3DS
// runs: ARMv6K, so no MOVW/MOVT, UBFX/BFI, SDIV or Thumb-2.

#pragma once

#include <cstddef>

#include "Common/CommonTypes.h"

namespace Arm11Gen
{
constexpr u32 NOP_INSTRUCTION = 0xE1A00000;  // mov r0, r0

enum Reg : u32
{
  R0 = 0,
  R1,
  R2,
  R3,
  R4,
  R5,
  R6,
  R7,
  R8,
  R9,
  R10,
  R11,
  R12,
  SP,
  LR,
  PC,
};

enum Cond : u32
{
  CC_EQ = 0,
  CC_NE,
  CC_HS,  // carry set
  CC_LO,  // carry clear
  CC_MI,
  CC_PL,
  CC_VS,
  CC_VC,
  CC_HI,
  CC_LS,
  CC_GE,
  CC_LT,
  CC_GT,
  CC_LE,
  CC_AL,
};

constexpr Cond Invert(Cond cond)
{
  return static_cast<Cond>(static_cast<u32>(cond) ^ 1);
}

// What a load or store does with an immediate offset.
enum class Indexing
{
  Offset,  // goes to [rn + offset]
  Pre,     // the same, and rn += offset
  Post,    // goes to [rn], and rn += offset
};

enum ShiftType : u32
{
  ST_LSL = 0,
  ST_LSR,
  ST_ASR,
  ST_ROR,
};

// The flexible second operand of data processing instructions: bits 0-11 plus the I bit (25).
class Operand2
{
public:
  // An 8-bit value rotated right by an even amount.
  static bool TryImm(u32 value, Operand2* out);
  static Operand2 Imm(u32 value);  // value must be encodable
  // Rm shifted by a constant amount (LSL #0 is the plain register).
  static Operand2 Reg(Reg rm, ShiftType type = ST_LSL, u32 amount = 0);
  // Rm shifted by the low byte of Rs.
  static Operand2 RegShiftReg(Arm11Gen::Reg rm, ShiftType type, Arm11Gen::Reg rs);

  u32 bits = 0;
};

inline Operand2 Op(Reg rm)
{
  return Operand2::Reg(rm);
}

struct FixupBranch
{
  u32* ptr = nullptr;
};

class Arm11Emitter
{
public:
  Arm11Emitter() = default;
  Arm11Emitter(u8* begin, u8* end) : m_code(begin), m_code_end(end) {}
  virtual ~Arm11Emitter() = default;

  void SetCodePtr(u8* begin, u8* end)
  {
    m_code = begin;
    m_code_end = end;
    m_write_failed = false;
  }
  const u8* GetCodePtr() const { return m_code; }
  u8* GetWritableCodePtr() { return m_code; }
  const u8* GetCodeEnd() const { return m_code_end; }
  u8* GetWritableCodeEnd() { return m_code_end; }
  bool HasWriteFailed() const { return m_write_failed; }

  void Write32(u32 value);

  // From here on, instructions without a condition of their own get this one.
  void SetCondition(Cond cond) { m_condition = cond; }
  Cond GetCondition() const { return m_condition; }

  // Switches the byte order of all loads and stores from here on. (Instructions are always
  // little-endian. Pairs of registers don't change places: LDRD, STRD, PUSH and POP reverse each
  // word, but a D register has its high word first in big-endian memory.)
  void SETEND(bool big_endian) { Write32(0xF1010000 | (big_endian ? (1U << 9) : 0)); }

  // Data processing. S variants set the flags.
  void AND(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(0, false, rd, rn, op2, cond); }
  void ANDS(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(0, true, rd, rn, op2, cond); }
  void EOR(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(1, false, rd, rn, op2, cond); }
  void EORS(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(1, true, rd, rn, op2, cond); }
  void SUB(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(2, false, rd, rn, op2, cond); }
  void SUBS(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(2, true, rd, rn, op2, cond); }
  void RSB(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(3, false, rd, rn, op2, cond); }
  void RSBS(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(3, true, rd, rn, op2, cond); }
  void ADD(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(4, false, rd, rn, op2, cond); }
  void ADDS(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(4, true, rd, rn, op2, cond); }
  void ADC(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(5, false, rd, rn, op2, cond); }
  void ADCS(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(5, true, rd, rn, op2, cond); }
  void SBC(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(6, false, rd, rn, op2, cond); }
  void SBCS(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(6, true, rd, rn, op2, cond); }
  void RSC(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(7, false, rd, rn, op2, cond); }
  void RSCS(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(7, true, rd, rn, op2, cond); }
  void TST(Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(8, true, R0, rn, op2, cond); }
  void TEQ(Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(9, true, R0, rn, op2, cond); }
  void CMP(Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(10, true, R0, rn, op2, cond); }
  void CMN(Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(11, true, R0, rn, op2, cond); }
  void ORR(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(12, false, rd, rn, op2, cond); }
  void ORRS(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(12, true, rd, rn, op2, cond); }
  void MOV(Reg rd, Operand2 op2, Cond cond = CC_AL) { DP(13, false, rd, R0, op2, cond); }
  void MOVS(Reg rd, Operand2 op2, Cond cond = CC_AL) { DP(13, true, rd, R0, op2, cond); }
  void BIC(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(14, false, rd, rn, op2, cond); }
  void BICS(Reg rd, Reg rn, Operand2 op2, Cond cond = CC_AL) { DP(14, true, rd, rn, op2, cond); }
  void MVN(Reg rd, Operand2 op2, Cond cond = CC_AL) { DP(15, false, rd, R0, op2, cond); }
  void MVNS(Reg rd, Operand2 op2, Cond cond = CC_AL) { DP(15, true, rd, R0, op2, cond); }

  // Shifts (MOV with a shifted register). An amount of 0 is a plain move for every type.
  void LSL(Reg rd, Reg rm, u32 amount, Cond cond = CC_AL);
  void LSR(Reg rd, Reg rm, u32 amount, Cond cond = CC_AL);  // amount 1-32
  void ASR(Reg rd, Reg rm, u32 amount, Cond cond = CC_AL);  // amount 1-32
  void ROR(Reg rd, Reg rm, u32 amount, Cond cond = CC_AL);  // amount 0-31

  // Multiplies.
  void MUL(Reg rd, Reg rm, Reg rs, Cond cond = CC_AL);
  void MULS(Reg rd, Reg rm, Reg rs, Cond cond = CC_AL);
  void UMULL(Reg rd_lo, Reg rd_hi, Reg rm, Reg rs, Cond cond = CC_AL);
  void SMULL(Reg rd_lo, Reg rd_hi, Reg rm, Reg rs, Cond cond = CC_AL);

  // ARMv6 media instructions.
  void REV(Reg rd, Reg rm, Cond cond = CC_AL) { Write32(Cc(cond) | 0x06BF0F30 | (rd << 12) | rm); }
  void REV16(Reg rd, Reg rm, Cond cond = CC_AL)
  {
    Write32(Cc(cond) | 0x06BF0FB0 | (rd << 12) | rm);
  }
  void REVSH(Reg rd, Reg rm, Cond cond = CC_AL)
  {
    Write32(Cc(cond) | 0x06FF0FB0 | (rd << 12) | rm);
  }
  void SXTB(Reg rd, Reg rm, Cond cond = CC_AL) { Write32(Cc(cond) | 0x06AF0070 | (rd << 12) | rm); }
  void SXTH(Reg rd, Reg rm, Cond cond = CC_AL) { Write32(Cc(cond) | 0x06BF0070 | (rd << 12) | rm); }
  void UXTB(Reg rd, Reg rm, Cond cond = CC_AL) { Write32(Cc(cond) | 0x06EF0070 | (rd << 12) | rm); }
  void UXTH(Reg rd, Reg rm, Cond cond = CC_AL) { Write32(Cc(cond) | 0x06FF0070 | (rd << 12) | rm); }
  void CLZ(Reg rd, Reg rm, Cond cond = CC_AL) { Write32(Cc(cond) | 0x016F0F10 | (rd << 12) | rm); }
  // The low byte or halfword of rm rotated right by 0, 8, 16 or 24.
  void UXTB_ROR(Reg rd, Reg rm, u32 rotation)
  {
    Write32(0xE6EF0070 | (rd << 12) | ((rotation / 8) << 10) | rm);
  }
  void UXTH_ROR(Reg rd, Reg rm, u32 rotation)
  {
    Write32(0xE6FF0070 | (rd << 12) | ((rotation / 8) << 10) | rm);
  }
  // Bytes 0 and 2 of rm rotated right by 0, 8, 16 or 24, each extended to a half of rd.
  void UXTB16(Reg rd, Reg rm, u32 rotation = 0)
  {
    Write32(0xE6CF0070 | (rd << 12) | ((rotation / 8) << 10) | rm);
  }
  void SXTB16(Reg rd, Reg rm, u32 rotation = 0)
  {
    Write32(0xE68F0070 | (rd << 12) | ((rotation / 8) << 10) | rm);
  }
  // rd = the low half of rn and the high half of (rm << lsl).
  void PKHBT(Reg rd, Reg rn, Reg rm, u32 lsl)
  {
    Write32(0xE6800010 | (rn << 16) | (rd << 12) | (lsl << 7) | rm);
  }
  // rd = the high half of rn and the low half of (rm >> asr); asr: 1-31.
  void PKHTB(Reg rd, Reg rn, Reg rm, u32 asr)
  {
    Write32(0xE6800050 | (rn << 16) | (rd << 12) | (asr << 7) | rm);
  }

  // rd = rm saturated to a signed (1-32 bits) or unsigned (0-31 bits) range.
  void SSAT(Reg rd, u32 bits, Reg rm)
  {
    Write32(0xE6A00010 | ((bits - 1) << 16) | (rd << 12) | rm);
  }
  void USAT(Reg rd, u32 bits, Reg rm) { Write32(0xE6E00010 | (bits << 16) | (rd << 12) | rm); }
  // The low byte of rm rotated right by 0, 8, 16 or 24, sign-extended.
  void SXTB_ROR(Reg rd, Reg rm, u32 rotation)
  {
    Write32(0xE6AF0070 | (rd << 12) | ((rotation / 8) << 10) | rm);
  }

  // Loads and stores with an immediate offset (-4095..4095 for words and bytes, -255..255 for
  // halfwords and signed bytes) or a register offset.
  void LDR(Reg rt, Reg rn, s32 offset = 0, Cond cond = CC_AL)
  {
    MemW(true, false, rt, rn, offset, cond);
  }
  void STR(Reg rt, Reg rn, s32 offset = 0, Cond cond = CC_AL)
  {
    MemW(false, false, rt, rn, offset, cond);
  }
  void LDRB(Reg rt, Reg rn, s32 offset = 0, Cond cond = CC_AL)
  {
    MemW(true, true, rt, rn, offset, cond);
  }
  void STRB(Reg rt, Reg rn, s32 offset = 0, Cond cond = CC_AL)
  {
    MemW(false, true, rt, rn, offset, cond);
  }
  void LDRH(Reg rt, Reg rn, s32 offset = 0, Cond cond = CC_AL)
  {
    MemH(true, 0xB, rt, rn, offset, cond);
  }
  void STRH(Reg rt, Reg rn, s32 offset = 0, Cond cond = CC_AL)
  {
    MemH(false, 0xB, rt, rn, offset, cond);
  }
  void LDRSB(Reg rt, Reg rn, s32 offset = 0, Cond cond = CC_AL)
  {
    MemH(true, 0xD, rt, rn, offset, cond);
  }
  void LDRSH(Reg rt, Reg rn, s32 offset = 0, Cond cond = CC_AL)
  {
    MemH(true, 0xF, rt, rn, offset, cond);
  }
  // [rn + rm << shift]
  void LDR(Reg rt, Reg rn, Reg rm, u32 lsl = 0, Cond cond = CC_AL)
  {
    MemWReg(true, false, rt, rn, rm, lsl, cond);
  }
  void STR(Reg rt, Reg rn, Reg rm, u32 lsl = 0, Cond cond = CC_AL)
  {
    MemWReg(false, false, rt, rn, rm, lsl, cond);
  }
  void LDRB(Reg rt, Reg rn, Reg rm, Cond cond = CC_AL) { MemWReg(true, true, rt, rn, rm, 0, cond); }
  void STRB(Reg rt, Reg rn, Reg rm, Cond cond = CC_AL)
  {
    MemWReg(false, true, rt, rn, rm, 0, cond);
  }
  void LDRH(Reg rt, Reg rn, Reg rm, Cond cond = CC_AL) { MemHReg(true, 0xB, rt, rn, rm, cond); }
  void STRH(Reg rt, Reg rn, Reg rm, Cond cond = CC_AL) { MemHReg(false, 0xB, rt, rn, rm, cond); }
  void LDRSH(Reg rt, Reg rn, Reg rm, Cond cond = CC_AL) { MemHReg(true, 0xF, rt, rn, rm, cond); }

  // With an immediate offset that rn moves by, too. rt must not be rn.
  void LDR(Reg rt, Reg rn, s32 offset, Indexing indexing)
  {
    MemW(true, false, rt, rn, offset, CC_AL, indexing);
  }
  void STR(Reg rt, Reg rn, s32 offset, Indexing indexing)
  {
    MemW(false, false, rt, rn, offset, CC_AL, indexing);
  }
  void LDRB(Reg rt, Reg rn, s32 offset, Indexing indexing)
  {
    MemW(true, true, rt, rn, offset, CC_AL, indexing);
  }
  void STRB(Reg rt, Reg rn, s32 offset, Indexing indexing)
  {
    MemW(false, true, rt, rn, offset, CC_AL, indexing);
  }
  void LDRH(Reg rt, Reg rn, s32 offset, Indexing indexing)
  {
    MemH(true, 0xB, rt, rn, offset, CC_AL, indexing);
  }
  void LDRSH(Reg rt, Reg rn, s32 offset, Indexing indexing)
  {
    MemH(true, 0xF, rt, rn, offset, CC_AL, indexing);
  }
  void STRH(Reg rt, Reg rn, s32 offset, Indexing indexing)
  {
    MemH(false, 0xB, rt, rn, offset, CC_AL, indexing);
  }
  // Asks for the cache line at [rn + offset], if there is one, but doesn't wait for it.
  void PLD(Reg rn, s32 offset);
  // rt (even) and rt+1; the address must be 8-byte aligned. Offsets -255..255.
  void LDRD(Reg rt, Reg rn, s32 offset = 0) { MemH(false, 0xD, rt, rn, offset, CC_AL); }
  void STRD(Reg rt, Reg rn, s32 offset = 0) { MemH(false, 0xF, rt, rn, offset, CC_AL); }

  // Consecutive words from [rn] on, to these registers in ascending order. rn can move to the word
  // after them.
  void LDM(Reg rn, u32 reg_mask, bool moves_rn = false)
  {
    Write32(0xE8900000 | (moves_rn ? (1U << 21) : 0) | (rn << 16) | reg_mask);
  }
  void PUSH(u32 reg_mask) { Write32(0xE92D0000 | reg_mask); }
  void POP(u32 reg_mask) { Write32(0xE8BD0000 | reg_mask); }

  // Branches. B and BL to a known target must be within +-32 MiB.
  FixupBranch B(Cond cond = CC_AL);  // target set later with SetJumpTarget
  void B(const void* target, Cond cond = CC_AL);
  void BL(const void* target, Cond cond = CC_AL);
  void BX(Reg rm, Cond cond = CC_AL) { Write32(Cc(cond) | 0x012FFF10 | rm); }
  void BLX(Reg rm, Cond cond = CC_AL) { Write32(Cc(cond) | 0x012FFF30 | rm); }
  void SetJumpTarget(const FixupBranch& branch);
  void SetJumpTarget(const FixupBranch& branch, const void* target);
  static bool IsInBranchRange(const void* from, const void* to);

  // Calls a C function: BL when in range, else through R12.
  void QuickCall(const void* function);

  // Whether one ADD or SUB adds it.
  static bool IsAddImmediate(u32 value)
  {
    Operand2 op2;
    return Operand2::TryImm(value, &op2) || Operand2::TryImm(0U - value, &op2);
  }

  // Loads a 32-bit constant with MOV/MVN and up to three ORRs.
  void MOVI2R(Reg rd, u32 value, Cond cond = CC_AL);
  static bool IsOneInstruction(u32 value);  // whether the MOV or MVN is enough
  // rd = rn + value, in up to two instructions without a scratch register, else using scratch
  // (which may be rd but not rn).
  void ADDI2R(Reg rd, Reg rn, u32 value, Reg scratch);
  // The same in up to four instructions, but never with a scratch register.
  void ADDI2R(Reg rd, Reg rn, u32 value);
  // rd = rn & value.
  void ANDI2R(Reg rd, Reg rn, u32 value, Reg scratch);
  // rd = rn | value.
  void ORRI2R(Reg rd, Reg rn, u32 value, Reg scratch);
  // rd = rn ^ value.
  void EORI2R(Reg rd, Reg rn, u32 value, Reg scratch);
  // Flags from rn - value.
  void CMPI2R(Reg rn, u32 value, Reg scratch);

  // VFPv2. Double registers D0-D15 (u32 index), single registers S0-S31 (S2n/S2n+1 are the low and
  // high halves of Dn). Load/store offsets are multiples of 4 in -1020..1020, and so is the
  // address.
  void VLDR_D(u32 dd, Reg rn, s32 offset) { VMem(0xED100B00, dd << 12, rn, offset); }
  void VSTR_D(u32 dd, Reg rn, s32 offset) { VMem(0xED000B00, dd << 12, rn, offset); }
  void VLDR_S(u32 sd, Reg rn, s32 offset, Cond cond = CC_AL)
  {
    VMem(Cc(cond) | 0x0D100A00, SRegD(sd), rn, offset);
  }
  void VSTR_S(u32 sd, Reg rn, s32 offset) { VMem(0xED000A00, SRegD(sd), rn, offset); }
  // Rt = low word, Rt2 = high word.
  void VMOV_D_to_RR(Reg rt, Reg rt2, u32 dm)
  {
    Write32(0xEC500B10 | (rt2 << 16) | (rt << 12) | dm);
  }
  void VMOV_RR_to_D(u32 dm, Reg rt, Reg rt2)
  {
    Write32(0xEC400B10 | (rt2 << 16) | (rt << 12) | dm);
  }
  void VMOV_S_to_R(Reg rt, u32 sn) { Write32(0xEE100A10 | SRegN(sn) | (rt << 12)); }
  void VMOV_R_to_S(u32 sn, Reg rt) { Write32(0xEE000A10 | SRegN(sn) | (rt << 12)); }
  void VADD_D(u32 dd, u32 dn, u32 dm) { Write32(0xEE300B00 | (dn << 16) | (dd << 12) | dm); }
  void VSUB_D(u32 dd, u32 dn, u32 dm) { Write32(0xEE300B40 | (dn << 16) | (dd << 12) | dm); }
  void VMUL_D(u32 dd, u32 dn, u32 dm) { Write32(0xEE200B00 | (dn << 16) | (dd << 12) | dm); }
  void VNMUL_D(u32 dd, u32 dn, u32 dm) { Write32(0xEE200B40 | (dn << 16) | (dd << 12) | dm); }
  void VDIV_D(u32 dd, u32 dn, u32 dm) { Write32(0xEE800B00 | (dn << 16) | (dd << 12) | dm); }
  void VNEG_D(u32 dd, u32 dm) { Write32(0xEEB10B40 | (dd << 12) | dm); }
  void VABS_D(u32 dd, u32 dm) { Write32(0xEEB00BC0 | (dd << 12) | dm); }
  void VMOV_D(u32 dd, u32 dm, Cond cond = CC_AL)
  {
    Write32(Cc(cond) | 0x0EB00B40 | (dd << 12) | dm);
  }
  // Sd = (float)Dm, and Dd = (double)Sm, with the current rounding mode.
  void VCVT_S_from_D(u32 sd, u32 dm) { Write32(0xEEB70BC0 | SRegD(sd) | dm); }
  void VCVT_D_from_S(u32 dd, u32 sm, Cond cond = CC_AL)
  {
    Write32(Cc(cond) | 0x0EB70AC0 | (dd << 12) | SRegM(sm));
  }
  // Sd = (s32)Dm or (s32)Sm rounded toward zero (VCVTZ) or with the current rounding mode,
  // saturating (NaN gives 0).
  void VCVTZ_S32_from_D(u32 sd, u32 dm) { Write32(0xEEBD0BC0 | SRegD(sd) | dm); }
  void VCVT_S32_from_D(u32 sd, u32 dm) { Write32(0xEEBD0B40 | SRegD(sd) | dm); }
  void VCVTZ_S32_from_S(u32 sd, u32 sm) { Write32(0xEEBD0AC0 | SRegD(sd) | SRegM(sm)); }
  void VCVT_S32_from_S(u32 sd, u32 sm) { Write32(0xEEBD0A40 | SRegD(sd) | SRegM(sm)); }
  // Sd = (float)(s32)Sm
  void VCVT_S_from_S32(u32 sd, u32 sm) { Write32(0xEEB80AC0 | SRegD(sd) | SRegM(sm)); }
  // FPSCR flags from Dd - Dm (V set when unordered). VMRS copies them to the APSR.
  void VCMP_D(u32 dd, u32 dm, Cond cond = CC_AL)
  {
    Write32(Cc(cond) | 0x0EB40B40 | (dd << 12) | dm);
  }
  void VCMPZ_D(u32 dd, Cond cond = CC_AL) { Write32(Cc(cond) | 0x0EB50B40 | (dd << 12)); }
  // Dd = Dd +- Dn * Dm, the product rounded first.
  void VMLA_D(u32 dd, u32 dn, u32 dm) { Write32(0xEE000B00 | (dn << 16) | (dd << 12) | dm); }
  void VMLS_D(u32 dd, u32 dn, u32 dm) { Write32(0xEE000B40 | (dn << 16) | (dd << 12) | dm); }
  // Dd = Dn * Dm - Dd, and Dd = -(Dn * Dm) - Dd
  void VNMLS_D(u32 dd, u32 dn, u32 dm) { Write32(0xEE100B00 | (dn << 16) | (dd << 12) | dm); }
  void VNMLA_D(u32 dd, u32 dn, u32 dm) { Write32(0xEE100B40 | (dn << 16) | (dd << 12) | dm); }
  void VMLA_S(u32 sd, u32 sn, u32 sm) { Write32(0xEE000A00 | SRegN(sn) | SRegD(sd) | SRegM(sm)); }
  void VMLS_S(u32 sd, u32 sn, u32 sm) { Write32(0xEE000A40 | SRegN(sn) | SRegD(sd) | SRegM(sm)); }
  void VNMLS_S(u32 sd, u32 sn, u32 sm) { Write32(0xEE100A00 | SRegN(sn) | SRegD(sd) | SRegM(sm)); }
  void VNMLA_S(u32 sd, u32 sn, u32 sm) { Write32(0xEE100A40 | SRegN(sn) | SRegD(sd) | SRegM(sm)); }
  void VADD_S(u32 sd, u32 sn, u32 sm) { Write32(0xEE300A00 | SRegN(sn) | SRegD(sd) | SRegM(sm)); }
  void VSUB_S(u32 sd, u32 sn, u32 sm) { Write32(0xEE300A40 | SRegN(sn) | SRegD(sd) | SRegM(sm)); }
  void VMUL_S(u32 sd, u32 sn, u32 sm) { Write32(0xEE200A00 | SRegN(sn) | SRegD(sd) | SRegM(sm)); }
  void VNMUL_S(u32 sd, u32 sn, u32 sm) { Write32(0xEE200A40 | SRegN(sn) | SRegD(sd) | SRegM(sm)); }
  void VDIV_S(u32 sd, u32 sn, u32 sm) { Write32(0xEE800A00 | SRegN(sn) | SRegD(sd) | SRegM(sm)); }
  void VNEG_S(u32 sd, u32 sm) { Write32(0xEEB10A40 | SRegD(sd) | SRegM(sm)); }
  void VABS_S(u32 sd, u32 sm) { Write32(0xEEB00AC0 | SRegD(sd) | SRegM(sm)); }
  void VMOV_S(u32 sd, u32 sm, Cond cond = CC_AL)
  {
    Write32(Cc(cond) | 0x0EB00A40 | SRegD(sd) | SRegM(sm));
  }
  void VCMP_S(u32 sd, u32 sm) { Write32(0xEEB40A40 | SRegD(sd) | SRegM(sm)); }
  void VCMPZ_S(u32 sd) { Write32(0xEEB50A40 | SRegD(sd)); }
  // count registers from Dd on, on the stack.
  void VPUSH(u32 dd, u32 count) { Write32(0xED2D0B00 | (dd << 12) | (count * 2)); }
  void VPOP(u32 dd, u32 count) { Write32(0xECBD0B00 | (dd << 12) | (count * 2)); }
  void VMRS_APSR(Cond cond = CC_AL) { Write32(Cc(cond) | 0x0EF1FA10); }

  void BKPT(u16 value = 0) { Write32(0xE1200070 | ((value & 0xFFF0) << 4) | (value & 0xF)); }
  void NOP() { MOV(R0, Op(R0)); }

private:
  static constexpr u32 Cc(Cond cond) { return static_cast<u32>(cond) << 28; }
  // Single register fields: Vd/D, Vn/N and Vm/M.
  static constexpr u32 SRegD(u32 s) { return ((s >> 1) << 12) | ((s & 1) << 22); }
  static constexpr u32 SRegN(u32 s) { return ((s >> 1) << 16) | ((s & 1) << 7); }
  static constexpr u32 SRegM(u32 s) { return (s >> 1) | ((s & 1) << 5); }
  void VMem(u32 base, u32 reg_bits, Reg rn, s32 offset);
  void DP(u32 opcode, bool s, Reg rd, Reg rn, Operand2 op2, Cond cond);
  void MemW(bool load, bool byte, Reg rt, Reg rn, s32 offset, Cond cond,
            Indexing indexing = Indexing::Offset);
  void MemH(bool load, u32 sh_bits, Reg rt, Reg rn, s32 offset, Cond cond,
            Indexing indexing = Indexing::Offset);
  void MemWReg(bool load, bool byte, Reg rt, Reg rn, Reg rm, u32 lsl, Cond cond);
  void MemHReg(bool load, u32 sh_bits, Reg rt, Reg rn, Reg rm, Cond cond);
  void ShiftMove(Reg rd, Reg rm, ShiftType type, u32 amount, Cond cond);

  u8* m_code = nullptr;
  u8* m_code_end = nullptr;
  Cond m_condition = CC_AL;
  bool m_write_failed = false;
};
}  // namespace Arm11Gen
