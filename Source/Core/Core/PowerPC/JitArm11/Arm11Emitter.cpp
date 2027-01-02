// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/JitArm11/Arm11Emitter.h"

#include <algorithm>
#include <bit>
#include <cstring>

#include "Common/Assert.h"

namespace Arm11Gen
{
bool Operand2::TryImm(u32 value, Operand2* out)
{
  // value == imm8 rotated right by 2 * rotation. The first few may have bits of both of its ends.
  const u32 first_rotations = (value >> 26) != 0 ? 4 : 1;
  for (u32 rotation = 0; rotation < first_rotations; ++rotation)
  {
    const u32 imm8 = std::rotl(value, static_cast<int>(rotation * 2));
    if (imm8 < 0x100)
    {
      out->bits = (1U << 25) | (rotation << 8) | imm8;
      return true;
    }
  }
  const u32 shift = std::countr_zero(value) & ~1U;
  const u32 imm8 = value >> shift;
  if (shift == 0 || imm8 >= 0x100)
    return false;
  out->bits = (1U << 25) | ((16 - shift / 2) << 8) | imm8;
  return true;
}

Operand2 Operand2::Imm(u32 value)
{
  Operand2 result;
  const bool ok = TryImm(value, &result);
  ASSERT_MSG(DYNA_REC, ok, "Arm11Emitter: {:#x} is not an immediate", value);
  return result;
}

Operand2 Operand2::Reg(Arm11Gen::Reg rm, ShiftType type, u32 amount)
{
  // LSR #32 and ASR #32 are encoded as 0. ROR #0 would be RRX, so it is turned into LSL #0.
  if (type == ST_ROR && amount == 0)
    type = ST_LSL;
  if ((type == ST_LSR || type == ST_ASR) && amount == 32)
    amount = 0;
  ASSERT(amount < 32);
  Operand2 result;
  result.bits = (amount << 7) | (static_cast<u32>(type) << 5) | rm;
  return result;
}

Operand2 Operand2::RegShiftReg(Arm11Gen::Reg rm, ShiftType type, Arm11Gen::Reg rs)
{
  Operand2 result;
  result.bits = (static_cast<u32>(rs) << 8) | (static_cast<u32>(type) << 5) | (1U << 4) | rm;
  return result;
}

void Arm11Emitter::Write32(u32 value)
{
  if (m_code + sizeof(u32) > m_code_end)
  {
    m_write_failed = true;
    return;
  }
  if (m_condition != CC_AL)
  {
    ASSERT((value >> 28) == CC_AL);
    value = (value & 0x0FFFFFFF) | Cc(m_condition);
  }
  std::memcpy(m_code, &value, sizeof(u32));
  m_code += sizeof(u32);
}

void Arm11Emitter::DP(u32 opcode, bool s, Reg rd, Reg rn, Operand2 op2, Cond cond)
{
  Write32(Cc(cond) | op2.bits | (opcode << 21) | (s ? (1U << 20) : 0) |
          (static_cast<u32>(rn) << 16) | (static_cast<u32>(rd) << 12));
}

void Arm11Emitter::ShiftMove(Reg rd, Reg rm, ShiftType type, u32 amount, Cond cond)
{
  MOV(rd, Operand2::Reg(rm, type, amount), cond);
}

void Arm11Emitter::LSL(Reg rd, Reg rm, u32 amount, Cond cond)
{
  ASSERT(amount < 32);
  ShiftMove(rd, rm, ST_LSL, amount, cond);
}

void Arm11Emitter::LSR(Reg rd, Reg rm, u32 amount, Cond cond)
{
  ASSERT(amount <= 32);
  ShiftMove(rd, rm, amount == 0 ? ST_LSL : ST_LSR, amount, cond);
}

void Arm11Emitter::ASR(Reg rd, Reg rm, u32 amount, Cond cond)
{
  ASSERT(amount <= 32);
  ShiftMove(rd, rm, amount == 0 ? ST_LSL : ST_ASR, amount, cond);
}

void Arm11Emitter::ROR(Reg rd, Reg rm, u32 amount, Cond cond)
{
  ShiftMove(rd, rm, ST_ROR, amount & 31, cond);
}

void Arm11Emitter::MUL(Reg rd, Reg rm, Reg rs, Cond cond)
{
  Write32(Cc(cond) | (static_cast<u32>(rd) << 16) | (static_cast<u32>(rs) << 8) | 0x90 | rm);
}

void Arm11Emitter::MULS(Reg rd, Reg rm, Reg rs, Cond cond)
{
  Write32(Cc(cond) | (1U << 20) | (static_cast<u32>(rd) << 16) | (static_cast<u32>(rs) << 8) |
          0x90 | rm);
}

void Arm11Emitter::UMULL(Reg rd_lo, Reg rd_hi, Reg rm, Reg rs, Cond cond)
{
  Write32(Cc(cond) | 0x00800090 | (static_cast<u32>(rd_hi) << 16) |
          (static_cast<u32>(rd_lo) << 12) | (static_cast<u32>(rs) << 8) | rm);
}

void Arm11Emitter::SMULL(Reg rd_lo, Reg rd_hi, Reg rm, Reg rs, Cond cond)
{
  Write32(Cc(cond) | 0x00C00090 | (static_cast<u32>(rd_hi) << 16) |
          (static_cast<u32>(rd_lo) << 12) | (static_cast<u32>(rs) << 8) | rm);
}

void Arm11Emitter::PLD(Reg rn, s32 offset)
{
  const u32 magnitude = offset < 0 ? static_cast<u32>(-offset) : static_cast<u32>(offset);
  ASSERT_MSG(DYNA_REC, magnitude < 4096, "Arm11Emitter: offset {} out of range", offset);
  Write32(0xF550F000 | (offset >= 0 ? (1U << 23) : 0) | (static_cast<u32>(rn) << 16) | magnitude);
}

// The P and W bits.
static u32 GetIndexingBits(Indexing indexing)
{
  return (indexing != Indexing::Post ? 1U << 24 : 0) | (indexing == Indexing::Pre ? 1U << 21 : 0);
}

void Arm11Emitter::MemW(bool load, bool byte, Reg rt, Reg rn, s32 offset, Cond cond,
                        Indexing indexing)
{
  const u32 magnitude = offset < 0 ? static_cast<u32>(-offset) : static_cast<u32>(offset);
  ASSERT_MSG(DYNA_REC, magnitude < 4096, "Arm11Emitter: offset {} out of range", offset);
  ASSERT(indexing == Indexing::Offset || rt != rn);
  Write32(Cc(cond) | 0x04000000 | GetIndexingBits(indexing) | (offset >= 0 ? (1U << 23) : 0) |
          (byte ? (1U << 22) : 0) | (load ? (1U << 20) : 0) | (static_cast<u32>(rn) << 16) |
          (static_cast<u32>(rt) << 12) | (magnitude & 0xFFF));
}

void Arm11Emitter::MemH(bool load, u32 sh_bits, Reg rt, Reg rn, s32 offset, Cond cond,
                        Indexing indexing)
{
  const u32 magnitude = offset < 0 ? static_cast<u32>(-offset) : static_cast<u32>(offset);
  ASSERT_MSG(DYNA_REC, magnitude < 256, "Arm11Emitter: offset {} out of range", offset);
  ASSERT(indexing == Indexing::Offset || rt != rn);
  Write32(Cc(cond) | 0x00400000 | GetIndexingBits(indexing) | (offset >= 0 ? (1U << 23) : 0) |
          (load ? (1U << 20) : 0) | (static_cast<u32>(rn) << 16) | (static_cast<u32>(rt) << 12) |
          ((magnitude >> 4) << 8) | (sh_bits << 4) | (magnitude & 0xF));
}

void Arm11Emitter::MemWReg(bool load, bool byte, Reg rt, Reg rn, Reg rm, u32 lsl, Cond cond)
{
  ASSERT(lsl < 32);
  Write32(Cc(cond) | 0x07800000 | (byte ? (1U << 22) : 0) | (load ? (1U << 20) : 0) |
          (static_cast<u32>(rn) << 16) | (static_cast<u32>(rt) << 12) | (lsl << 7) | rm);
}

void Arm11Emitter::MemHReg(bool load, u32 sh_bits, Reg rt, Reg rn, Reg rm, Cond cond)
{
  Write32(Cc(cond) | 0x01800000 | (load ? (1U << 20) : 0) | (static_cast<u32>(rn) << 16) |
          (static_cast<u32>(rt) << 12) | (sh_bits << 4) | rm);
}

FixupBranch Arm11Emitter::B(Cond cond)
{
  FixupBranch branch;
  if (m_code + sizeof(u32) <= m_code_end)
    branch.ptr = reinterpret_cast<u32*>(m_code);
  Write32(Cc(cond) | 0x0A000000);
  return branch;
}

bool Arm11Emitter::IsInBranchRange(const void* from, const void* to)
{
  const s64 distance = static_cast<s64>(reinterpret_cast<uintptr_t>(to)) -
                       static_cast<s64>(reinterpret_cast<uintptr_t>(from) + 8);
  return (distance & 3) == 0 && distance >= -0x2000000 && distance < 0x2000000;
}

static u32 BranchOffset(const void* from, const void* to)
{
  const s32 distance =
      static_cast<s32>(reinterpret_cast<uintptr_t>(to) - (reinterpret_cast<uintptr_t>(from) + 8));
  return (static_cast<u32>(distance) >> 2) & 0x00FFFFFF;
}

void Arm11Emitter::B(const void* target, Cond cond)
{
  ASSERT(IsInBranchRange(m_code, target));
  Write32(Cc(cond) | 0x0A000000 | BranchOffset(m_code, target));
}

void Arm11Emitter::BL(const void* target, Cond cond)
{
  ASSERT(IsInBranchRange(m_code, target));
  Write32(Cc(cond) | 0x0B000000 | BranchOffset(m_code, target));
}

void Arm11Emitter::SetJumpTarget(const FixupBranch& branch)
{
  SetJumpTarget(branch, m_code);
}

void Arm11Emitter::SetJumpTarget(const FixupBranch& branch, const void* target)
{
  if (!branch.ptr)
    return;
  ASSERT(IsInBranchRange(branch.ptr, target));
  u32 instruction;
  std::memcpy(&instruction, branch.ptr, sizeof(u32));
  instruction = (instruction & 0xFF000000) | BranchOffset(branch.ptr, target);
  std::memcpy(branch.ptr, &instruction, sizeof(u32));
}

void Arm11Emitter::QuickCall(const void* function)
{
  if (IsInBranchRange(m_code, function))
  {
    BL(function);
  }
  else
  {
    MOVI2R(R12, static_cast<u32>(reinterpret_cast<uintptr_t>(function)));
    BLX(R12);
  }
}

// The 8-bit chunks (at even bit positions) that make up value: as few as possible.
static int SplitImmediates(u32 value, u32 chunks[4])
{
  if (value == 0)
    return 0;
  // A chunk may have bits of both ends of the word: 0x80001234 only takes two if one of them is
  // 0x80000034. So this tries all bits as the first ones if there are any at both ends.
  const bool may_wrap = (value >> 26) != 0 && (value & 0x3F) != 0;
  Operand2 op2;
  const int least = Operand2::TryImm(value, &op2) ? 1 : 2;
  int best_count = 5;
  for (int start = std::countr_zero(value) & ~1; start < 32; start += 2)
  {
    u32 rest = std::rotr(value, start);
    if ((rest & 3) == 0)
      continue;
    u32 parts[4];
    int count = 0;
    while (rest != 0)
    {
      const u32 part = rest & (0xFFU << (std::countr_zero(rest) & ~1));
      parts[count++] = std::rotl(part, start);
      rest &= ~part;
    }
    if (count < best_count)
    {
      best_count = count;
      std::copy_n(parts, count, chunks);
    }
    if (!may_wrap || best_count == least)
      break;
  }
  return best_count;
}

bool Arm11Emitter::IsOneInstruction(u32 value)
{
  Operand2 op2;
  return Operand2::TryImm(value, &op2) || Operand2::TryImm(~value, &op2);
}

void Arm11Emitter::MOVI2R(Reg rd, u32 value, Cond cond)
{
  Operand2 op2;
  if (Operand2::TryImm(value, &op2))
  {
    MOV(rd, op2, cond);
    return;
  }
  if (Operand2::TryImm(~value, &op2))
  {
    MVN(rd, op2, cond);
    return;
  }

  u32 chunks[4];
  u32 inverted_chunks[4];
  const int count = SplitImmediates(value, chunks);
  const int inverted_count = count == 2 ? count : SplitImmediates(~value, inverted_chunks);
  if (inverted_count < count)
  {
    MVN(rd, Operand2::Imm(inverted_chunks[0]), cond);
    for (int i = 1; i < inverted_count; ++i)
      BIC(rd, rd, Operand2::Imm(inverted_chunks[i]), cond);
  }
  else
  {
    MOV(rd, Operand2::Imm(chunks[0]), cond);
    for (int i = 1; i < count; ++i)
      ORR(rd, rd, Operand2::Imm(chunks[i]), cond);
  }
}

void Arm11Emitter::ADDI2R(Reg rd, Reg rn, u32 value, Reg scratch)
{
  Operand2 op2;
  u32 chunks[4];
  if (value == 0)
  {
    if (rd != rn)
      MOV(rd, Op(rn));
  }
  else if (Operand2::TryImm(value, &op2))
  {
    ADD(rd, rn, op2);
  }
  else if (Operand2::TryImm(0U - value, &op2))
  {
    SUB(rd, rn, op2);
  }
  else if (SplitImmediates(value, chunks) == 2)
  {
    ADD(rd, rn, Operand2::Imm(chunks[0]));
    ADD(rd, rd, Operand2::Imm(chunks[1]));
  }
  else if (SplitImmediates(0U - value, chunks) == 2)
  {
    SUB(rd, rn, Operand2::Imm(chunks[0]));
    SUB(rd, rd, Operand2::Imm(chunks[1]));
  }
  else
  {
    ASSERT(scratch != rn);
    MOVI2R(scratch, value);
    ADD(rd, rn, Op(scratch));
  }
}

void Arm11Emitter::ADDI2R(Reg rd, Reg rn, u32 value)
{
  if (value == 0)
  {
    if (rd != rn)
      MOV(rd, Op(rn));
    return;
  }
  u32 chunks[4];
  u32 negative_chunks[4];
  const int count = SplitImmediates(value, chunks);
  const int negative_count = count == 1 ? count : SplitImmediates(0U - value, negative_chunks);
  if (count <= negative_count)
  {
    for (int i = 0; i < count; ++i)
      ADD(rd, i == 0 ? rn : rd, Operand2::Imm(chunks[i]));
  }
  else
  {
    for (int i = 0; i < negative_count; ++i)
      SUB(rd, i == 0 ? rn : rd, Operand2::Imm(negative_chunks[i]));
  }
}

void Arm11Emitter::ANDI2R(Reg rd, Reg rn, u32 value, Reg scratch)
{
  Operand2 op2;
  u32 chunks[4];
  if (Operand2::TryImm(value, &op2))
  {
    AND(rd, rn, op2);
  }
  else if (Operand2::TryImm(~value, &op2))
  {
    BIC(rd, rn, op2);
  }
  else if (value == 0xFFFF)
  {
    UXTH(rd, rn);
  }
  else if (SplitImmediates(~value, chunks) == 2)
  {
    BIC(rd, rn, Operand2::Imm(chunks[0]));
    BIC(rd, rd, Operand2::Imm(chunks[1]));
  }
  else
  {
    ASSERT(scratch != rn);
    MOVI2R(scratch, value);
    AND(rd, rn, Op(scratch));
  }
}

void Arm11Emitter::ORRI2R(Reg rd, Reg rn, u32 value, Reg scratch)
{
  Operand2 op2;
  u32 chunks[4];
  if (Operand2::TryImm(value, &op2))
  {
    ORR(rd, rn, op2);
  }
  else if (SplitImmediates(value, chunks) == 2)
  {
    ORR(rd, rn, Operand2::Imm(chunks[0]));
    ORR(rd, rd, Operand2::Imm(chunks[1]));
  }
  else
  {
    ASSERT(scratch != rn);
    MOVI2R(scratch, value);
    ORR(rd, rn, Op(scratch));
  }
}

void Arm11Emitter::EORI2R(Reg rd, Reg rn, u32 value, Reg scratch)
{
  Operand2 op2;
  u32 chunks[4];
  if (Operand2::TryImm(value, &op2))
  {
    EOR(rd, rn, op2);
  }
  else if (SplitImmediates(value, chunks) == 2)
  {
    EOR(rd, rn, Operand2::Imm(chunks[0]));
    EOR(rd, rd, Operand2::Imm(chunks[1]));
  }
  else
  {
    ASSERT(scratch != rn);
    MOVI2R(scratch, value);
    EOR(rd, rn, Op(scratch));
  }
}

void Arm11Emitter::CMPI2R(Reg rn, u32 value, Reg scratch)
{
  Operand2 op2;
  if (Operand2::TryImm(value, &op2))
  {
    CMP(rn, op2);
  }
  else if (Operand2::TryImm(0U - value, &op2))
  {
    CMN(rn, op2);
  }
  else
  {
    ASSERT(scratch != rn);
    MOVI2R(scratch, value);
    CMP(rn, Op(scratch));
  }
}

void Arm11Emitter::VMem(u32 base, u32 reg_bits, Reg rn, s32 offset)
{
  const u32 magnitude = static_cast<u32>(offset < 0 ? -offset : offset);
  ASSERT((magnitude & 3) == 0 && magnitude <= 1020);
  const u32 up = offset < 0 ? 0 : (1U << 23);
  Write32(base | up | (rn << 16) | reg_bits | (magnitude >> 2));
}
}  // namespace Arm11Gen
