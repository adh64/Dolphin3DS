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

bool Scheduler::DecodeDataProcessing(u32 word, Instruction* instruction)
{
  if ((word & 0x0FFF0FF0) == 0x016F0F10)  // clz
  {
    instruction->reads = RegBit(word, 0);
    instruction->writes = RegBit(word, 12);
    return true;
  }
  const u32 opcode = (word >> 21) & 15;
  const bool is_compare = opcode >= 8 && opcode <= 11;
  const bool sets_flags = IsSet(word, 20);
  if (is_compare && !sets_flags)
    return false;
  if (opcode != 13 && opcode != 15)  // mov and mvn have one operand
    instruction->reads = RegBit(word, 16);
  if (opcode >= 5 && opcode <= 7)  // adc, sbc, rsc
    instruction->reads |= 1U << FLAGS;
  if (!is_compare)
    instruction->writes = RegBit(word, 12);
  if (sets_flags)
    instruction->writes |= 1U << FLAGS;
  if (IsSet(word, 25))
    return true;

  const u32 shifted = RegBit(word, 0);
  instruction->reads |= shifted;
  if (IsSet(word, 4))  // by a register
  {
    instruction->reads |= RegBit(word, 8);
    instruction->early_reads = shifted | RegBit(word, 8);
    instruction->cycles = 2;
    instruction->latency = ALU_LATENCY + 1;
  }
  else if ((word & 0xFF0) != 0)
  {
    instruction->early_reads = shifted;
    if ((word & 0xFF0) == 0x060)  // rrx
      instruction->reads |= 1U << FLAGS;
  }
  return true;
}

bool Scheduler::DecodeMultiply(u32 word, Instruction* instruction)
{
  instruction->early_reads = instruction->reads = RegBit(word, 0) | RegBit(word, 8);
  instruction->writes = RegBit(word, 16);
  if ((word & 0x0FF000F0) == 0x00000090)  // mul
  {
    instruction->latency = MULTIPLY_LATENCY;
    instruction->cycles = 2;
    return true;
  }
  if ((word & 0x0FB000F0) == 0x00800090)  // umull, smull
  {
    instruction->writes |= RegBit(word, 12);
    instruction->latency = LONG_MULTIPLY_LATENCY;
    instruction->cycles = 3;
    return true;
  }
  return false;
}

bool Scheduler::DecodeMedia(u32 word, Instruction* instruction)
{
  instruction->reads = instruction->early_reads = RegBit(word, 0);
  instruction->writes = RegBit(word, 12);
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
    instruction->reads |= RegBit(word, 16);
    return true;
  }
  if ((word & 0x0FA00030) == 0x06A00010)  // ssat, usat
  {
    instruction->latency = SATURATE_LATENCY;
    return true;
  }
  return false;
}

void Scheduler::AddMemoryAccess(u32 base, s32 offset, u32 size, bool is_load,
                                Instruction* instruction) const
{
  instruction->reads |= 1U << base;
  instruction->early_reads |= 1U << base;
  u32 memory = 1U << OTHER_MEMORY;
  if (base == m_state_base)
  {
    const auto get_bit = [](s32 state_offset) {
      return 1U << (FIRST_STATE_WORD +
                    (static_cast<u32>(state_offset) / sizeof(u32)) % STATE_WORDS);
    };
    memory = get_bit(offset) | get_bit(offset + static_cast<s32>(size) - 1);
  }
  (is_load ? instruction->reads : instruction->writes) |= memory;
}

void Scheduler::AddBaseUpdate(u32 base, Instruction* instruction)
{
  instruction->writes |= 1U << base;
  instruction->quick_writes = 1U << base;
}

// Words and bytes.
bool Scheduler::DecodeLoadStore(u32 word, Instruction* instruction) const
{
  const bool is_load = IsSet(word, 20);
  const bool before = IsSet(word, 24);
  const u32 base = (word >> 16) & 15;
  s32 offset = 0;
  if (IsSet(word, 25))
  {
    if (base == m_state_base)
      return false;
    instruction->reads = instruction->early_reads = RegBit(word, 0);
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
  (is_load ? instruction->writes : instruction->reads) |= RegBit(word, 12);
  instruction->latency = LOAD_LATENCY + instruction->cycles - 1;
  AddMemoryAccess(base, offset, IsSet(word, 22) ? 1 : 4, is_load, instruction);
  if (!before || IsSet(word, 21))
    AddBaseUpdate(base, instruction);
  return true;
}
// Halfwords, signed bytes and pairs of registers.
bool Scheduler::DecodeExtraLoadStore(u32 word, Instruction* instruction) const
{
  const u32 type = (word >> 5) & 3;
  const bool before = IsSet(word, 24);
  const bool is_pair = !IsSet(word, 20) && type != 1;
  const bool is_load = IsSet(word, 20) || type == 2;
  const u32 base = (word >> 16) & 15;
  s32 offset = 0;
  if (!IsSet(word, 22))
  {
    if (base == m_state_base)
      return false;
    instruction->reads = instruction->early_reads = RegBit(word, 0);
  }
  else if (before)
  {
    offset = static_cast<s32>(((word >> 4) & 0xF0) | (word & 0x0F));
    offset = IsSet(word, 23) ? offset : -offset;
  }
  const u32 data = is_pair ? 3U << ((word >> 12) & 15) : RegBit(word, 12);
  (is_load ? instruction->writes : instruction->reads) |= data;
  instruction->latency = LOAD_LATENCY;
  AddMemoryAccess(base, offset, is_pair ? 8 : 1, is_load, instruction);
  if (!before || IsSet(word, 21))
    AddBaseUpdate(base, instruction);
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
  AddMemoryAccess((word >> 16) & 15, IsSet(word, 23) ? offset : -offset, is_double ? 8 : 4, is_load,
                  instruction);
  return true;
}

bool Scheduler::DecodeVFPTransfer(u32 word, Instruction* instruction)
{
  const bool to_core = IsSet(word, 20);
  if ((word & 0x0FE00FF0) == 0x0C400B10)  // vmov between two core registers and a D register
  {
    (to_core ? instruction->writes : instruction->reads) = RegBit(word, 12) | RegBit(word, 16);
    (to_core ? instruction->vfp_reads : instruction->vfp_writes) = FieldD(word, 0);
    instruction->cycles = 2;
    instruction->latency = VFP_TRANSFER_LATENCY + 1;
    return true;
  }
  if ((word & 0x0FE00F7F) == 0x0E000A10)  // vmov between a core register and an S register
  {
    (to_core ? instruction->writes : instruction->reads) = RegBit(word, 12);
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

Scheduler::Instruction Scheduler::Decode(u32 word) const
{
  Instruction instruction{};
  instruction.latency = ALU_LATENCY;
  instruction.cycles = 1;
  if ((word & 0xFF70F000) == 0xF550F000)  // pld
  {
    instruction.reads = instruction.early_reads = RegBit(word, 16);
    instruction.can_move = true;
    return instruction;
  }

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

// Reads stay after the last write, writes after that and all reads since then.
void Scheduler::FindDependencies(std::span<const Instruction> group)
{
  struct Accesses
  {
    u32 last_write;  // a bit for the instruction, or 0
    u32 reads_since;
  };
  std::array<Accesses, 32> core{};
  std::array<Accesses, 32> vfp{};
  u32 bit = 1;
  for (size_t i = 0; i < group.size(); ++i, bit <<= 1)
  {
    u32 before = 0;
    const auto add = [&](u32 reads, u32 writes, std::array<Accesses, 32>& accesses) {
      ForEachBit(reads, [&](u32 index) {
        before |= accesses[index].last_write;
        accesses[index].reads_since |= bit;
      });
      ForEachBit(writes, [&](u32 index) {
        before |= accesses[index].last_write | accesses[index].reads_since;
        accesses[index] = {bit, 0};
      });
    };
    add(group[i].reads, group[i].writes, core);
    add(group[i].vfp_reads, group[i].vfp_writes, vfp);
    m_before[i] = before & ~bit;
  }
}

void Scheduler::FindPriorities(std::span<const Instruction> group,
                               std::span<const Instruction> following)
{
  // How many cycles before the group's end each register's value is needed. (Not for those that
  // nobody needs, or only later.)
  constexpr s16 NOT_NEEDED = -0x100;
  std::array<s16, CORE_REGS> core_needs;
  std::array<s16, VFP_REGS> vfp_needs;
  core_needs.fill(NOT_NEEDED);
  vfp_needs.fill(NOT_NEEDED);
  const auto add_reads = [&](const Instruction& instruction, s32 time) {
    ForEachBit(instruction.reads & CORE_REGS_MASK, [&](u32 reg) {
      const s32 need = time + static_cast<s32>((instruction.early_reads >> reg) & 1);
      core_needs[reg] = std::max(core_needs[reg], static_cast<s16>(need));
    });
    ForEachBit(instruction.vfp_reads,
               [&](u32 reg) { vfp_needs[reg] = std::max(vfp_needs[reg], static_cast<s16>(time)); });
  };

  s32 time = 0;
  for (const Instruction& instruction : following)
  {
    add_reads(instruction, time);
    time -= instruction.cycles;
  }
  for (size_t i = group.size(); i-- > 0;)
  {
    const Instruction& instruction = group[i];
    s32 priority = instruction.cycles;
    ForEachBit(instruction.writes & CORE_REGS_MASK, [&](u32 reg) {
      const bool is_quick = ((instruction.quick_writes >> reg) & 1) != 0;
      priority =
          std::max<s32>(priority, core_needs[reg] + (is_quick ? ALU_LATENCY : instruction.latency));
      core_needs[reg] = NOT_NEEDED;
    });
    ForEachBit(instruction.vfp_writes, [&](u32 reg) {
      priority = std::max<s32>(priority, vfp_needs[reg] + instruction.latency);
      vfp_needs[reg] = NOT_NEEDED;
    });
    m_priority[i] = static_cast<s16>(priority);
    add_reads(instruction, priority);
  }
}

void Scheduler::ReorderGroup(std::span<u32> code, std::span<const Instruction> group,
                             std::span<const Instruction> following)
{
  FindDependencies(group);
  FindPriorities(group, following);

  // Whenever another instruction can start: of all those that needn't wait, the one that should
  // have started the longest ago.
  std::array<u32, MAX_GROUP> words;
  std::array<u32, MAX_GROUP> ready_time;
  std::copy(code.begin(), code.end(), words.begin());
  u32 waiting = ~0U >> (MAX_GROUP - group.size());
  u32 candidates = 0;
  for (u32& word : code)
  {
    ForEachBit(waiting & ~candidates, [&](u32 i) {
      if ((m_before[i] & waiting) != 0)
        return;
      ready_time[i] = GetReadyTime(group[i]);
      candidates |= 1U << i;
    });

    u32 best = 0;
    u32 best_time = ~0U;
    ForEachBit(candidates, [&](u32 i) {
      const u32 time = std::max(ready_time[i], m_now);
      if (time < best_time || (time == best_time && m_priority[i] > m_priority[best]))
      {
        best = i;
        best_time = time;
      }
    });
    word = words[best];
    waiting &= ~(1U << best);
    candidates &= ~(1U << best);
    Execute(group[best], best_time);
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

void Scheduler::Run(std::span<u32> code, size_t main_count, std::span<const u32> fixed)
{
  ASSERT(main_count <= code.size());
  FindMarks(code, main_count);
  m_instructions.resize(main_count);
  for (size_t i = 0; i < main_count; ++i)
    m_instructions[i] = Decode(m_marks[i] == Mark::Data ? NOP_INSTRUCTION : code[i]);
  for (const u32 i : fixed)
  {
    if (i < main_count)
      m_instructions[i].can_move = false;
  }

  const std::span<const Instruction> instructions = m_instructions;
  const auto forget_times = [this] {
    m_now = 0;
    m_core_ready.fill(0);
    m_vfp_ready.fill(0);
  };
  forget_times();
  for (size_t begin = 0; begin < main_count;)
  {
    size_t end = begin;
    while (end < main_count && end - begin < MAX_GROUP && instructions[end].can_move &&
           (end == begin || m_marks[end] != Mark::BranchTarget))
    {
      ++end;
    }
    if (end - begin >= 2)
    {
      size_t following = end;
      while (following < std::min(end + MAX_FOLLOWING, main_count) &&
             !instructions[following].goes_elsewhere)
      {
        ++following;
      }
      ReorderGroup(code.subspan(begin, end - begin), instructions.subspan(begin, end - begin),
                   instructions.subspan(end, following - end));
      begin = end;
      continue;
    }

    const Instruction& instruction = instructions[begin++];
    Execute(instruction, GetReadyTime(instruction));
    // By the time a call returns, everything's there.
    if (instruction.goes_elsewhere)
      forget_times();
  }
}
}  // namespace Arm11Gen
