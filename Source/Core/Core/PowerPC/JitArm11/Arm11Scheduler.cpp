// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/JitArm11/Arm11Scheduler.h"

#include <algorithm>
#include <bit>

#include "Common/Assert.h"
#include "Common/CommonTypes.h"
#include "Core/PowerPC/JitArm11/Arm11Emitter.h"

// Cycles are from the ARM11 MPCore Technical Reference Manual, chapters "Instruction Cycle Timing"
// and "VFP11 Instruction Execution".

namespace Arm11Gen
{
namespace
{
constexpr u32 COND_ALWAYS = 14;
constexpr u32 COND_NONE = 15;  // instructions without a condition: setend and the like
constexpr u32 PC_BIT = 1U << 15;
constexpr u32 SP_BIT = 1U << 13;

constexpr u8 ALU_LATENCY = 1;
constexpr u8 SATURATE_LATENCY = 2;
constexpr u8 LOAD_LATENCY = 3;
constexpr u8 MULTIPLY_LATENCY = 4;
constexpr u8 LONG_MULTIPLY_LATENCY = 5;
constexpr u8 VFP_LOAD_LATENCY = 4;
constexpr u8 VFP_TRANSFER_LATENCY = 3;
constexpr u8 VFP_MOVE_LATENCY = 4;
constexpr u8 VFP_COMPARE_LATENCY = 4;
constexpr u8 VFP_LATENCY = 8;
constexpr u8 VFP_DOUBLE_MULTIPLY_LATENCY = 9;
constexpr u8 VFP_DIVIDE_LATENCY = 19;
constexpr u8 VFP_DOUBLE_DIVIDE_LATENCY = 33;

constexpr bool IsSet(u32 word, u32 bit)
{
  return ((word >> bit) & 1) != 0;
}

constexpr u32 RegBit(u32 word, u32 shift)
{
  return 1U << ((word >> shift) & 15);
}

// The masks of VFP registers in an instruction's three fields.
constexpr u32 FieldD(u32 word, u32 shift)
{
  return 3U << (2 * ((word >> shift) & 15));
}
constexpr u32 FieldS(u32 word, u32 shift, u32 low_bit)
{
  return 1U << (2 * ((word >> shift) & 15) + ((word >> low_bit) & 1));
}

constexpr bool IsBranch(u32 word)
{
  return (word & 0x0E000000) == 0x0A000000 && (word >> 28) != COND_NONE;
}

constexpr bool IsBranchToRegister(u32 word)  // bx, blx
{
  return (word & 0x0FFFFFD0) == 0x012FFF10;
}

// Calls a function with the index of each set bit.
template <typename Function>
void ForEachBit(u32 mask, Function function)
{
  for (; mask != 0; mask &= mask - 1)
    function(static_cast<u32>(std::countr_zero(mask)));
}
}  // namespace

// --- Decoding ---

void Scheduler::AddRead(u32 word, u32 field, Instruction* instruction)
{
  instruction->reads |= RegBit(word, field);
  instruction->read_fields |= 1U << (field / 4);
}

void Scheduler::AddEarlyRead(u32 word, u32 field, Instruction* instruction)
{
  AddRead(word, field, instruction);
  instruction->early_reads |= RegBit(word, field);
}

void Scheduler::AddWrite(u32 word, u32 field, Instruction* instruction)
{
  instruction->writes |= RegBit(word, field);
  instruction->write_fields |= 1U << (field / 4);
}

bool Scheduler::DecodeDataProcessing(u32 word, Instruction* instruction)
{
  if ((word & 0x0FFF0FF0) == 0x016F0F10)  // clz
  {
    AddRead(word, 0, instruction);
    AddWrite(word, 12, instruction);
    return true;
  }
  const u32 opcode = (word >> 21) & 15;
  const bool is_compare = opcode >= 8 && opcode <= 11;
  const bool sets_flags = IsSet(word, 20);
  if (is_compare && !sets_flags)
    return false;
  if (opcode != 13 && opcode != 15)  // mov and mvn have one operand
    AddRead(word, 16, instruction);
  if (opcode >= 5 && opcode <= 7)  // adc, sbc, rsc
    instruction->reads |= 1U << FLAGS;
  if (!is_compare)
    AddWrite(word, 12, instruction);
  if (sets_flags)
    instruction->writes |= 1U << FLAGS;
  if (IsSet(word, 25))
    return true;

  if (IsSet(word, 4))  // shifted by a register
  {
    AddEarlyRead(word, 0, instruction);
    AddEarlyRead(word, 8, instruction);
    instruction->cycles = 2;
    instruction->latency = ALU_LATENCY + 1;
  }
  else if ((word & 0xFF0) != 0)  // by a constant
  {
    AddEarlyRead(word, 0, instruction);
    if ((word & 0xFF0) == 0x060)  // rrx
      instruction->reads |= 1U << FLAGS;
  }
  else
  {
    AddRead(word, 0, instruction);
  }
  return true;
}

bool Scheduler::DecodeMultiply(u32 word, Instruction* instruction)
{
  AddEarlyRead(word, 0, instruction);
  AddEarlyRead(word, 8, instruction);
  AddWrite(word, 16, instruction);
  if ((word & 0x0FF000F0) == 0x00000090)  // mul
  {
    instruction->latency = MULTIPLY_LATENCY;
    instruction->cycles = 2;
    return true;
  }
  if ((word & 0x0FB000F0) == 0x00800090)  // umull, smull
  {
    AddWrite(word, 12, instruction);
    instruction->latency = LONG_MULTIPLY_LATENCY;
    instruction->cycles = 3;
    return true;
  }
  return false;
}

bool Scheduler::DecodeMedia(u32 word, Instruction* instruction)
{
  AddEarlyRead(word, 0, instruction);
  AddWrite(word, 12, instruction);
  instruction->latency = ALU_LATENCY;
  switch (word & 0x0FFF0FF0)
  {
  case 0x06BF0F30:  // rev
  case 0x06BF0FB0:  // rev16
  case 0x06FF0FB0:  // revsh
    return true;
  default:
    break;
  }
  if ((word & 0x0F8F03F0) == 0x068F0070)  // sxtb, sxth, uxtb, uxth
    return true;
  if ((word & 0x0FF00030) == 0x06800010)  // pkhbt, pkhtb
  {
    AddRead(word, 16, instruction);
    return true;
  }
  if ((word & 0x0FA00030) == 0x06A00010)  // ssat, usat
  {
    instruction->latency = SATURATE_LATENCY;
    return true;
  }
  return false;
}

void Scheduler::AddMemoryAccess(u32 word, s32 offset, u32 size, bool is_load,
                                Instruction* instruction) const
{
  AddEarlyRead(word, 16, instruction);
  u32 memory = 1U << OTHER_MEMORY;
  if (((word >> 16) & 15) == m_state_base)
  {
    const auto get_bit = [](s32 state_offset) {
      return 1U << (FIRST_STATE_WORD +
                    (static_cast<u32>(state_offset) / sizeof(u32)) % STATE_WORDS);
    };
    memory = get_bit(offset) | get_bit(offset + static_cast<s32>(size) - 1);
  }
  (is_load ? instruction->reads : instruction->writes) |= memory;
}

void Scheduler::AddBaseUpdate(u32 word, Instruction* instruction)
{
  AddWrite(word, 16, instruction);
  instruction->quick_writes = RegBit(word, 16);
}

// Words and bytes.
bool Scheduler::DecodeLoadStore(u32 word, Instruction* instruction) const
{
  const bool is_load = IsSet(word, 20);
  const bool before = IsSet(word, 24);
  s32 offset = 0;
  if (IsSet(word, 25))
  {
    if (((word >> 16) & 15) == m_state_base)
      return false;
    AddEarlyRead(word, 0, instruction);
    // Only [base + (index << 2)] is as fast as an index that isn't shifted.
    const u32 shift = (word >> 5) & 0x7F;
    if (shift != 0 && shift != (2U << 2))
      instruction->cycles = 2;
  }
  else if (before)
  {
    offset = static_cast<s32>(word & 0xFFF);
    offset = IsSet(word, 23) ? offset : -offset;
  }
  is_load ? AddWrite(word, 12, instruction) : AddRead(word, 12, instruction);
  instruction->latency = LOAD_LATENCY + instruction->cycles - 1;
  AddMemoryAccess(word, offset, IsSet(word, 22) ? 1 : 4, is_load, instruction);
  if (!before || IsSet(word, 21))
    AddBaseUpdate(word, instruction);
  return true;
}

// Halfwords, signed bytes and pairs of registers.
bool Scheduler::DecodeExtraLoadStore(u32 word, Instruction* instruction) const
{
  const u32 type = (word >> 5) & 3;
  const bool before = IsSet(word, 24);
  const bool is_pair = !IsSet(word, 20) && type != 1;
  const bool is_load = IsSet(word, 20) || type == 2;
  s32 offset = 0;
  if (!IsSet(word, 22))
  {
    if (((word >> 16) & 15) == m_state_base)
      return false;
    AddEarlyRead(word, 0, instruction);
  }
  else if (before)
  {
    offset = static_cast<s32>(((word >> 4) & 0xF0) | (word & 0x0F));
    offset = IsSet(word, 23) ? offset : -offset;
  }
  if (is_pair)
    (is_load ? instruction->writes : instruction->reads) |= 3U << ((word >> 12) & 15);
  else
    is_load ? AddWrite(word, 12, instruction) : AddRead(word, 12, instruction);
  instruction->latency = LOAD_LATENCY;
  AddMemoryAccess(word, offset, is_pair ? 8 : 1, is_load, instruction);
  if (!before || IsSet(word, 21))
    AddBaseUpdate(word, instruction);
  return true;
}

bool Scheduler::DecodeVFPDataProcessing(u32 word, Instruction* instruction)
{
  if ((word & 0x0F000E10) != 0x0E000A00)
    return false;
  const bool is_double = IsSet(word, 8);
  const u32 single_d = FieldS(word, 12, 22);
  const u32 single_m = FieldS(word, 0, 5);
  const u32 d = is_double ? FieldD(word, 12) : single_d;
  const u32 n = is_double ? FieldD(word, 16) : FieldS(word, 16, 7);
  const u32 m = is_double ? FieldD(word, 0) : single_m;

  const u32 operation = ((word >> 21) & 4) | ((word >> 20) & 3);
  instruction->latency = VFP_LATENCY;
  instruction->vfp_reads = n | m;
  instruction->vfp_writes = d;
  switch (operation)
  {
  case 0:  // vmla, vmls
  case 1:  // vnmla, vnmls
    instruction->vfp_reads |= d;
    [[fallthrough]];
  case 2:  // vmul, vnmul
    if (is_double)
    {
      instruction->cycles = 2;
      instruction->latency = VFP_DOUBLE_MULTIPLY_LATENCY;
    }
    return true;
  case 3:  // vadd, vsub
    return true;
  case 4:  // vdiv
    instruction->latency = is_double ? VFP_DOUBLE_DIVIDE_LATENCY : VFP_DIVIDE_LATENCY;
    return !IsSet(word, 6);
  case 7:  // the others, with one operand
    break;
  default:
    return false;
  }
  if (!IsSet(word, 6))
    return false;

  instruction->vfp_reads = m;
  switch ((word >> 16) & 15)
  {
  case 0:  // vmov, vabs
    instruction->latency = VFP_MOVE_LATENCY;
    return true;
  case 1:  // vneg, vsqrt
    instruction->latency = VFP_MOVE_LATENCY;
    return !IsSet(word, 7);
  case 4:  // vcmp
  case 5:  // vcmp with 0
    instruction->vfp_reads = IsSet(word, 16) ? d : d | m;
    instruction->vfp_writes = 0;
    instruction->writes = 1U << VFP_FLAGS;
    instruction->latency = VFP_COMPARE_LATENCY;
    return true;
  case 7:  // vcvt between singles and doubles
    instruction->vfp_writes = is_double ? single_d : FieldD(word, 12);
    return true;
  case 8:  // vcvt from an integer
    instruction->vfp_reads = single_m;
    return true;
  case 12:  // vcvt to an integer
  case 13:
    instruction->vfp_writes = single_d;
    return true;
  default:
    return false;
  }
}

bool Scheduler::DecodeVFPLoadStore(u32 word, Instruction* instruction) const
{
  if ((word & 0x0F200E00) != 0x0D000A00)  // vldr, vstr
    return false;
  const bool is_double = IsSet(word, 8);
  const bool is_load = IsSet(word, 20);
  const s32 offset = static_cast<s32>((word & 0xFF) * 4);
  (is_load ? instruction->vfp_writes : instruction->vfp_reads) =
      is_double ? FieldD(word, 12) : FieldS(word, 12, 22);
  instruction->latency = VFP_LOAD_LATENCY;
  AddMemoryAccess(word, IsSet(word, 23) ? offset : -offset, is_double ? 8 : 4, is_load,
                  instruction);
  return true;
}

bool Scheduler::DecodeVFPTransfer(u32 word, Instruction* instruction)
{
  const bool to_core = IsSet(word, 20);
  if ((word & 0x0FE00FF0) == 0x0C400B10)  // vmov between two core registers and a D register
  {
    for (const u32 field : {12, 16})
      to_core ? AddWrite(word, field, instruction) : AddRead(word, field, instruction);
    (to_core ? instruction->vfp_reads : instruction->vfp_writes) = FieldD(word, 0);
    instruction->cycles = 2;
    instruction->latency = VFP_TRANSFER_LATENCY + 1;
    return true;
  }
  if ((word & 0x0FE00F7F) == 0x0E000A10)  // vmov between a core register and an S register
  {
    to_core ? AddWrite(word, 12, instruction) : AddRead(word, 12, instruction);
    (to_core ? instruction->vfp_reads : instruction->vfp_writes) = FieldS(word, 16, 7);
    instruction->latency = VFP_TRANSFER_LATENCY;
    return true;
  }
  if ((word & 0x0FFFFFFF) == 0x0EF1FA10)  // vmrs apsr_nzcv, fpscr
  {
    instruction->reads = 1U << VFP_FLAGS;
    instruction->writes = 1U << FLAGS;
    instruction->cycles = 2;
    instruction->latency = 3;
    return true;
  }
  return false;
}

// The code only uses the host's stack through SP, so this needs no other order than that of SP.
bool Scheduler::DecodePop(u32 word, Instruction* instruction)
{
  constexpr u32 POP = 0xE8BD0000;
  const u32 registers = word & 0xFFFF;
  if ((word & 0xFFFF0000) != POP || (registers & (PC_BIT | SP_BIT)) != 0 ||
      std::popcount(registers) != 2)
  {
    return false;
  }
  instruction->reads = SP_BIT;
  instruction->writes = registers | SP_BIT;
  instruction->quick_writes = SP_BIT;
  instruction->latency = LOAD_LATENCY;
  instruction->can_move = true;
  return true;
}

Scheduler::Instruction Scheduler::Decode(u32 word) const
{
  Instruction instruction{};
  instruction.latency = ALU_LATENCY;
  instruction.cycles = 1;
  if ((word & 0xFF70F000) == 0xF550F000)  // pld
  {
    AddEarlyRead(word, 16, &instruction);
    instruction.can_move = true;
    return instruction;
  }
  if (DecodePop(word, &instruction))
    return instruction;

  const u32 cond = word >> 28;
  const auto decode = [&] {
    if (cond == COND_NONE || word == NOP_INSTRUCTION)
      return false;
    switch ((word >> 25) & 7)
    {
    case 0:
      if ((word & 0x90) == 0x90)
      {
        return (word & 0x60) == 0 ? DecodeMultiply(word, &instruction) :
                                    DecodeExtraLoadStore(word, &instruction);
      }
      [[fallthrough]];
    case 1:
      return DecodeDataProcessing(word, &instruction);
    case 3:
      if (IsSet(word, 4))
        return DecodeMedia(word, &instruction);
      [[fallthrough]];
    case 2:
      return DecodeLoadStore(word, &instruction);
    case 6:
      return DecodeVFPLoadStore(word, &instruction) || DecodeVFPTransfer(word, &instruction);
    case 7:
      return DecodeVFPDataProcessing(word, &instruction) || DecodeVFPTransfer(word, &instruction);
    default:  // several registers at once, and branches
      return false;
    }
  };
  if (!decode() || ((instruction.reads | instruction.writes) & (PC_BIT | SP_BIT)) != 0)
  {
    // It stays where it is, so nobody needs to know what it does.
    instruction = {.latency = ALU_LATENCY, .cycles = 1};
    if (IsBranch(word) || IsBranchToRegister(word))
    {
      instruction.goes_elsewhere = cond == COND_ALWAYS;
      instruction.reads = cond == COND_ALWAYS ? 0 : 1U << FLAGS;
    }
    return instruction;
  }

  instruction.can_move = true;
  if (cond != COND_ALWAYS)
  {
    // The old value stays if it doesn't run.
    instruction.reads |= (1U << FLAGS) | instruction.writes;
    instruction.vfp_reads |= instruction.vfp_writes;
  }
  return instruction;
}

// --- Side exits ---

void Scheduler::SetWaysOut(std::span<const WayOut> ways_out)
{
  m_ways_out.assign(ways_out.begin(), ways_out.end());
}

// Goes through the code from exit on until it's certain that the rest doesn't use anything of what
// the main path has in registers.
void Scheduler::DecodeSideExit(std::span<const u32> code, size_t main_count, size_t exit,
                               Instruction* instruction) const
{
  // Functions in C++ get their arguments in R0-R3. The others that are called don't need more
  // than what may be changed by them, either.
  constexpr u32 CALL_READS = 0x500F | SP_BIT | (1U << FLAGS);
  constexpr u32 CALL_WRITES = 0x500F | (1U << FLAGS) | (1U << VFP_FLAGS);
  constexpr u32 CALL_VFP_WRITES = 0x0000FFFF;

  u32 reads = 0;
  u32 vfp_reads = 0;
  // What's in these isn't from the main path any more.
  u32 written = 0;
  u32 vfp_written = 0;
  bool goes_on = true;
  for (u32 count = 0; goes_on; ++count)
  {
    if (count == MAX_EXIT_LENGTH || exit < main_count || exit >= code.size())
      return;
    const u32 word = code[exit++];
    const bool is_certain = (word >> 28) == COND_ALWAYS;
    Instruction next{};
    if (IsBranch(word))
    {
      const size_t target = exit + 1 + static_cast<size_t>(static_cast<s32>(word << 8) >> 8);
      const bool is_call = IsSet(word, 24);
      if (!is_call)
      {
        if (!is_certain)
          return;
        exit = target;
        continue;
      }
      if (target < code.size())
        return;
      const auto way_out = std::ranges::find(
          m_ways_out, reinterpret_cast<const u8*>(code.data() + target), &WayOut::code);
      if (way_out != m_ways_out.end())
      {
        next.reads = way_out->reads | SP_BIT | (1U << FLAGS);
        goes_on = !is_certain;
      }
      else
      {
        next.reads = CALL_READS;
        next.writes = CALL_WRITES;
        next.vfp_writes = CALL_VFP_WRITES;
      }
    }
    else if (IsBranchToRegister(word))
    {
      if (!IsSet(word, 5))
        return;
      next.reads = CALL_READS | RegBit(word, 0);
      next.writes = CALL_WRITES;
      next.vfp_writes = CALL_VFP_WRITES;
    }
    else if ((word & 0x0F7F0000) == 0x051F0000)  // ldr with an address near this one
    {
      next.writes = RegBit(word, 12);
    }
    else if (word != NOP_INSTRUCTION)
    {
      next = Decode(word);
      if (!next.can_move)
        return;
    }
    reads |= next.reads & ~written;
    vfp_reads |= next.vfp_reads & ~vfp_written;
    if (is_certain)
    {
      written |= next.writes;
      vfp_written |= next.vfp_writes;
    }
  }

  instruction->exit_reads = (reads & CORE_REGS_MASK) | ALL_STATE_WORDS;
  instruction->vfp_exit_reads = vfp_reads;
  // Other accesses stay where they are, relative to this: they may only be possible after it, or
  // must not happen before.
  instruction->writes |= 1U << OTHER_MEMORY;
  instruction->can_move = true;
}

// --- Exchanging registers ---

namespace
{
// Whether an instruction changes something that it needs itself, and has only one register for it.
constexpr bool KeepsRegister(u32 word, u32 quick_writes, u32 reg)
{
  return (word >> 28) != COND_ALWAYS || ((quick_writes >> reg) & 1) != 0;
}

// The registers in these fields of an instruction.
u32 GetNamedRegisters(u32 word, u32 fields)
{
  u32 registers = 0;
  ForEachBit(fields, [&](u32 field) { registers |= RegBit(word, field * 4); });
  return registers;
}
}  // namespace

// In the order in which they begin.
void Scheduler::FindValues(size_t begin, size_t end, std::span<const u32> code)
{
  m_values.clear();
  std::array<size_t, 16> current{};
  ForEachBit(m_scratch_registers, [&](u32 reg) {
    current[reg] = m_values.size();
    m_values.push_back({begin, begin, reg, true});
  });
  for (size_t i = begin; i < end; ++i)
  {
    const Instruction& instruction = m_instructions[i];
    const u32 word = code[i];
    ForEachBit((instruction.reads | instruction.exit_reads) & m_scratch_registers, [&](u32 reg) {
      // The code of a side exit stays as it is.
      Value& value = m_values[current[reg]];
      value.end = i;
      const u32 named = GetNamedRegisters(word, instruction.read_fields | instruction.write_fields);
      if (((instruction.exit_reads | ~named) >> reg & 1) != 0)
        value.is_fixed = true;
    });
    const u32 named = GetNamedRegisters(word, instruction.write_fields);
    ForEachBit(instruction.writes & m_scratch_registers, [&](u32 reg) {
      if (KeepsRegister(word, instruction.quick_writes, reg))
        return;
      current[reg] = m_values.size();
      m_values.push_back({i, i, reg, ((named >> reg) & 1) == 0});
    });
  }
  // What's there in the end may be needed later.
  ForEachBit(m_scratch_registers, [&](u32 reg) {
    m_values[current[reg]].end = end;
    m_values[current[reg]].is_fixed = true;
  });
}

// Each value gets the register that has been free for the longest time, of those that aren't used
// before the value's end. So those that come later can always stay where they are.
void Scheduler::AssignRegisters()
{
  std::array<size_t, 16> busy_until{};
  std::array<size_t, 16> next_values{};
  for (size_t v = 0; v < m_values.size(); ++v)
  {
    Value& value = m_values[v];
    const size_t end = std::max(value.end, value.begin + 1);
    if (value.is_fixed)
    {
      busy_until[value.reg] = end;
      continue;
    }
    u32 best = value.reg;
    size_t best_time = ~size_t{0};
    ForEachBit(m_scratch_registers, [&](u32 reg) {
      if (busy_until[reg] > value.begin || busy_until[reg] >= best_time)
        return;
      size_t& next = next_values[reg];
      while (next < m_values.size() && (next <= v || m_values[next].reg != reg))
        ++next;
      if (next < m_values.size() && m_values[next].begin < end)
        return;
      best = reg;
      best_time = busy_until[reg];
    });
    value.reg = best;
    busy_until[best] = end;
  }
}

void Scheduler::RenameRegisters(std::span<u32> code, size_t begin, size_t end)
{
  FindValues(begin, end, code);
  AssignRegisters();
  // Now that the values know where to go, it takes the same steps as in FindValues.
  std::array<u32, 16> new_reg{};
  size_t next_value = 0;
  ForEachBit(m_scratch_registers, [&](u32 reg) { new_reg[reg] = m_values[next_value++].reg; });
  for (size_t i = begin; i < end; ++i)
  {
    Instruction& instruction = m_instructions[i];
    const u32 word = code[i];
    u32 new_word = word;
    const auto rename = [&](u32 field) {
      const u32 reg = (word >> (field * 4)) & 15;
      if (((m_scratch_registers >> reg) & 1) != 0)
        new_word = (new_word & ~(15U << (field * 4))) | (new_reg[reg] << (field * 4));
    };
    ForEachBit(instruction.read_fields, rename);
    ForEachBit(instruction.writes & m_scratch_registers, [&](u32 reg) {
      if (!KeepsRegister(word, instruction.quick_writes, reg))
        new_reg[reg] = m_values[next_value++].reg;
    });
    ForEachBit(instruction.write_fields, rename);
    if (new_word == word)
      continue;
    code[i] = new_word;
    Instruction renamed = Decode(new_word);
    renamed.writes |= instruction.writes & (1U << OTHER_MEMORY);
    renamed.exit_reads = instruction.exit_reads;
    renamed.vfp_exit_reads = instruction.vfp_exit_reads;
    instruction = renamed;
  }
}

// --- Reordering ---

u32 Scheduler::GetReadyTime(const Instruction& instruction) const
{
  u32 time = m_now;
  ForEachBit(instruction.reads & CORE_REGS_MASK, [&](u32 reg) {
    time = std::max(time, m_core_ready[reg] + ((instruction.early_reads >> reg) & 1));
  });
  ForEachBit(instruction.vfp_reads, [&](u32 reg) { time = std::max(time, m_vfp_ready[reg]); });
  return time;
}

void Scheduler::Execute(const Instruction& instruction, u32 time)
{
  const u32 ready = time + instruction.latency;
  ForEachBit(instruction.writes & CORE_REGS_MASK, [&](u32 reg) {
    const bool is_quick = ((instruction.quick_writes >> reg) & 1) != 0;
    m_core_ready[reg] = is_quick ? time + ALU_LATENCY : ready;
  });
  ForEachBit(instruction.vfp_writes, [&](u32 reg) { m_vfp_ready[reg] = ready; });
  m_now = time + instruction.cycles;
}

// How early each instruction from begin to end should start: as many cycles before the end as those
// that need it take, one after the other. (Those after the end count, too.)
void Scheduler::FindPriorities(size_t begin, size_t end, size_t following_end)
{
  // For each resource, when it's needed, and when the next instruction that has to come after
  // everything that uses it starts.
  constexpr s16 NEVER = -0x4000;
  struct Times
  {
    s16 value_needed = NEVER;
    s16 next_use = NEVER;
    s16 next_write = NEVER;
  };
  std::array<Times, 32> core;
  std::array<Times, 32> vfp;
  const auto keep_max = [](s16* time, s32 other) {
    *time = std::max(*time, static_cast<s16>(other));
  };

  s32 time = 0;
  for (size_t i = end; i < following_end; ++i)
  {
    const Instruction& instruction = m_instructions[i];
    ForEachBit(instruction.reads, [&](u32 reg) {
      const s32 early = static_cast<s32>((instruction.early_reads >> reg) & 1);
      keep_max(&core[reg].value_needed, time + early);
    });
    ForEachBit(instruction.vfp_reads, [&](u32 reg) { keep_max(&vfp[reg].value_needed, time); });
    time -= instruction.cycles;
  }

  for (size_t i = end; i-- > begin;)
  {
    const Instruction& instruction = m_instructions[i];
    s16 priority = instruction.cycles;
    const auto add_writes = [&](u32 writes, u32 quick_writes, std::array<Times, 32>& resources) {
      ForEachBit(writes, [&](u32 index) {
        const Times& times = resources[index];
        const bool is_quick = ((quick_writes >> index) & 1) != 0;
        keep_max(&priority, times.value_needed + (is_quick ? ALU_LATENCY : instruction.latency));
        keep_max(&priority, std::max(times.next_use, times.next_write) + instruction.cycles);
      });
    };
    const auto add_reads = [&](u32 reads, const std::array<Times, 32>& resources) {
      ForEachBit(reads, [&](u32 index) {
        keep_max(&priority, resources[index].next_write + instruction.cycles);
      });
    };
    add_writes(instruction.writes, instruction.quick_writes, core);
    add_writes(instruction.vfp_writes, 0, vfp);
    add_reads(instruction.reads | instruction.exit_reads, core);
    add_reads(instruction.vfp_reads | instruction.vfp_exit_reads, vfp);
    m_priorities[i] = priority;

    ForEachBit(instruction.writes, [&](u32 index) { core[index] = {.next_write = priority}; });
    ForEachBit(instruction.vfp_writes, [&](u32 index) { vfp[index] = {.next_write = priority}; });
    ForEachBit(instruction.reads, [&](u32 index) {
      // Memory has no latency.
      const s32 early = static_cast<s32>((instruction.early_reads >> index) & 1);
      keep_max(index < CORE_REGS ? &core[index].value_needed : &core[index].next_use,
               priority + early);
    });
    ForEachBit(instruction.vfp_reads,
               [&](u32 index) { keep_max(&vfp[index].value_needed, priority); });
    ForEachBit(instruction.exit_reads,
               [&](u32 index) { keep_max(&core[index].next_use, priority); });
    ForEachBit(instruction.vfp_exit_reads,
               [&](u32 index) { keep_max(&vfp[index].next_use, priority); });
  }
}

// Whenever another instruction can start: of all those in the window that needn't wait, the one
// that should have started the longest ago.
void Scheduler::Reorder(std::span<u32> code, size_t begin, size_t end)
{
  // Instructions in the window have a slot, which is a bit in these masks.
  constexpr auto get_slot = [](size_t index) { return static_cast<u32>(index % WINDOW); };
  struct Waiting
  {
    size_t index;
    u32 word;
    u32 before;      // the instructions that still have to come first
    u32 ready_time;  // set once those are done
  };
  std::array<Waiting, WINDOW> window;
  u32 waiting = 0;     // for others
  u32 candidates = 0;  // those that aren't
  const auto wait_for_registers = [&](u32 slot) {
    window[slot].ready_time = GetReadyTime(m_instructions[window[slot].index]);
    candidates |= 1U << slot;
  };

  // Of the instructions in the window: the last one that writes something, and all since then that
  // read it. Reads stay after the former, and writes after both.
  struct Accesses
  {
    u32 last_write = 0;
    u32 reads_since = 0;
  };
  std::array<Accesses, 32> core{};
  std::array<Accesses, 32> vfp{};
  const auto enter = [&](size_t index) {
    const Instruction& instruction = m_instructions[index];
    const u32 slot = get_slot(index);
    const u32 bit = 1U << slot;
    u32 before = 0;
    const auto add = [&](u32 reads, u32 writes, std::array<Accesses, 32>& accesses) {
      ForEachBit(reads, [&](u32 resource) {
        before |= accesses[resource].last_write;
        accesses[resource].reads_since |= bit;
      });
      ForEachBit(writes, [&](u32 resource) {
        before |= accesses[resource].last_write | accesses[resource].reads_since;
        accesses[resource] = {bit, 0};
      });
    };
    add(instruction.reads | instruction.exit_reads, instruction.writes, core);
    add(instruction.vfp_reads | instruction.vfp_exit_reads, instruction.vfp_writes, vfp);
    before &= ~bit;
    window[slot] = {index, code[index], before, 0};
    if (before != 0)
      waiting |= bit;
    else
      wait_for_registers(slot);
  };
  const auto leave = [&](u32 slot) {
    const Instruction& instruction = m_instructions[window[slot].index];
    const u32 others = ~(1U << slot);
    const auto remove = [&](u32 reads, u32 writes, std::array<Accesses, 32>& accesses) {
      ForEachBit(reads | writes, [&](u32 resource) {
        accesses[resource].last_write &= others;
        accesses[resource].reads_since &= others;
      });
    };
    remove(instruction.reads | instruction.exit_reads, instruction.writes, core);
    remove(instruction.vfp_reads | instruction.vfp_exit_reads, instruction.vfp_writes, vfp);
    candidates &= others;
    ForEachBit(waiting, [&](u32 other) {
      window[other].before &= others;
      if (window[other].before != 0)
        return;
      waiting &= ~(1U << other);
      wait_for_registers(other);
    });
  };

  size_t first = begin;  // in the window
  size_t entered = begin;
  for (size_t position = begin; position < end; ++position)
  {
    while (first < entered && (((waiting | candidates) >> get_slot(first)) & 1) == 0)
      ++first;
    while (entered < std::min(first + WINDOW, end))
      enter(entered++);

    u32 best = 0;
    u32 best_time = ~0U;
    ForEachBit(candidates, [&](u32 slot) {
      const Waiting& other = window[slot];
      const u32 time = std::max(other.ready_time, m_now);
      if (time > best_time)
        return;
      if (time == best_time)
      {
        const s16 priority = m_priorities[other.index];
        const s16 best_priority = m_priorities[window[best].index];
        if (priority < best_priority ||
            (priority == best_priority && other.index > window[best].index))
        {
          return;
        }
      }
      best = slot;
      best_time = time;
    });

    const Waiting& next = window[best];
    // A branch's distance is from where it is.
    code[position] = IsBranch(next.word) ?
                         (next.word & 0xFF000000) |
                             ((next.word + static_cast<u32>(next.index - position)) & 0x00FFFFFF) :
                         next.word;
    m_new_positions[next.index] = static_cast<u32>(position);
    Execute(m_instructions[next.index], best_time);
    leave(best);
  }
}

void Scheduler::FindMarks(std::span<const u32> code, size_t main_count)
{
  m_marks.assign(main_count, Mark::None);
  for (size_t i = 0; i < code.size(); ++i)
  {
    // (The data are addresses, with their lowest byte at the top. None looks like one of these, as
    // the two lowest bits are 0.)
    const u32 word = code[i];
    size_t other;
    Mark mark;
    if (IsBranch(word))
    {
      other = i + 2 + static_cast<size_t>(static_cast<s32>(word << 8) >> 8);
      mark = Mark::BranchTarget;
    }
    else if ((word & 0x0FFF0000) == 0x059F0000)  // ldr with an address after this one
    {
      other = i + 2 + (word & 0xFFF) / sizeof(u32);
      mark = Mark::Data;
    }
    else
    {
      continue;
    }
    if (other < main_count)
      m_marks[other] = mark;
  }
}

void Scheduler::Run(std::span<u32> code, size_t main_count, std::span<AccessExit> access_exits)
{
  ASSERT(main_count <= code.size());
  FindMarks(code, main_count);
  m_instructions.resize(main_count);
  m_priorities.resize(main_count);
  m_new_positions.resize(main_count);
  for (size_t i = 0; i < main_count; ++i)
  {
    const u32 word = code[i];
    m_instructions[i] = Decode(m_marks[i] == Mark::Data ? NOP_INSTRUCTION : word);
    m_new_positions[i] = static_cast<u32>(i);
    if (m_marks[i] != Mark::Data && IsBranch(word) && !IsSet(word, 24) &&
        (word >> 28) != COND_ALWAYS)
    {
      const size_t target = i + 2 + static_cast<size_t>(static_cast<s32>(word << 8) >> 8);
      DecodeSideExit(code, main_count, target, &m_instructions[i]);
    }
  }
  for (const AccessExit& access_exit : access_exits)
  {
    if (access_exit.access >= main_count || !m_instructions[access_exit.access].can_move)
      continue;
    Instruction& instruction = m_instructions[access_exit.access];
    instruction.can_move = false;
    DecodeSideExit(code, main_count, access_exit.exit, &instruction);
  }

  const auto forget_times = [this] {
    m_now = 0;
    m_core_ready.fill(0);
    m_vfp_ready.fill(0);
  };
  forget_times();
  for (size_t begin = 0; begin < main_count;)
  {
    size_t end = begin;
    while (end < main_count && m_instructions[end].can_move &&
           (end == begin || m_marks[end] != Mark::BranchTarget))
    {
      ++end;
    }
    if (end - begin >= 2)
    {
      size_t following = end;
      while (following < std::min(end + MAX_FOLLOWING, main_count) &&
             !m_instructions[following].goes_elsewhere)
      {
        ++following;
      }
      RenameRegisters(code, begin, end);
      FindPriorities(begin, end, following);
      Reorder(code, begin, end);
      begin = end;
      continue;
    }

    const Instruction& instruction = m_instructions[begin++];
    Execute(instruction, GetReadyTime(instruction));
    // By the time a call returns, everything's there.
    if (instruction.goes_elsewhere)
      forget_times();
  }

  for (AccessExit& access_exit : access_exits)
  {
    if (access_exit.access < main_count)
      access_exit.access = m_new_positions[access_exit.access];
  }
}
}  // namespace Arm11Gen
