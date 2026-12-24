// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/JitArm11/Arm11Scheduler.h"

#include <algorithm>
#include <bit>

#include "Common/Assert.h"
#include "Common/CommonTypes.h"
#include "Common/Inline.h"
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

// Calls a function with the index of each set bit, beginning with the highest.
template <typename Function>
void ForEachBit(u32 mask, Function function)
{
  while (mask != 0)
  {
    const u32 bit = 31 - static_cast<u32>(std::countl_zero(mask));
    mask ^= 1U << bit;
    function(bit);
  }
}

// The same, but beginning with the lowest.
template <typename Function>
void ForEachBitUpwards(u32 mask, Function function)
{
  for (; mask != 0; mask &= mask - 1)
    function(static_cast<u32>(std::countr_zero(mask)));
}
}  // namespace

// --- Decoding ---

// The registers in the instruction's four fields for them. A field's name is that of its register
// in most instructions: the fourth one holds a shift's distance, for example.
enum Field : u32
{
  M = 0,
  S = 8,
  D = 12,
  N = 16,
};

// What's known about an instruction. The functions fill it in, and return false for instructions
// they don't know. (Everything here has to be inlined: then all of this is in registers.)
struct Scheduler::Decoder
{
  const u32 word;
  const u32 state_base;
  u32 reads = 0;
  u32 writes = 0;
  u32 vfp_reads = 0;
  u32 vfp_writes = 0;
  u32 early_reads = 0;
  u32 quick_writes = 0;
  u32 latency = ALU_LATENCY;
  u32 cycles = 1;
  u32 read_fields = 0;
  u32 write_fields = 0;
  bool goes_elsewhere = false;

  DOLPHIN_FORCE_INLINE void Read(Field field)
  {
    reads |= RegBit(word, field);
    read_fields |= 1U << (field / 4);
  }
  // Needed a cycle earlier than usual.
  DOLPHIN_FORCE_INLINE void ReadEarly(Field field)
  {
    Read(field);
    early_reads |= RegBit(word, field);
  }
  DOLPHIN_FORCE_INLINE void Write(Field field)
  {
    writes |= RegBit(word, field);
    write_fields |= 1U << (field / 4);
  }

  DOLPHIN_FORCE_INLINE bool DataProcessing()
  {
    // A bit for each opcode.
    constexpr u32 READS_N = 0x5FFF;      // all but mov and mvn
    constexpr u32 READS_CARRY = 0x00E0;  // adc, sbc, rsc
    constexpr u32 WRITES_D = 0xF0FF;     // all but tst, teq, cmp, cmn
    const u32 opcode = (word >> 21) & 15;
    const u32 sets_flags = (word >> 20) & 1;
    const u32 reads_n = (READS_N >> opcode) & 1;
    const u32 writes_d = (WRITES_D >> opcode) & 1;
    if ((writes_d | sets_flags) == 0)
    {
      if ((word & 0x0FFF0FF0) != 0x016F0F10)  // clz
        return false;
      Read(M);
      Write(D);
      return true;
    }
    reads = (reads_n << ((word >> N) & 15)) | (((READS_CARRY >> opcode) & 1) << FLAGS);
    read_fields = reads_n << (N / 4);
    writes = (writes_d << ((word >> D) & 15)) | (sets_flags << FLAGS);
    write_fields = writes_d << (D / 4);
    if (IsSet(word, 25))
      return true;

    if ((word & 0xFF0) == 0)
    {
      Read(M);
      return true;
    }
    ReadEarly(M);
    if (IsSet(word, 4))  // shifted by a register
    {
      ReadEarly(S);
      cycles = 2;
      latency = ALU_LATENCY + 1;
    }
    else if ((word & 0xFF0) == 0x060)  // rrx
    {
      reads |= 1U << FLAGS;
    }
    return true;
  }

  DOLPHIN_FORCE_INLINE bool Multiply()
  {
    ReadEarly(M);
    ReadEarly(S);
    Write(N);
    if ((word & 0x0FF000F0) == 0x00000090)  // mul
    {
      latency = MULTIPLY_LATENCY;
      cycles = 2;
      return true;
    }
    if ((word & 0x0FB000F0) == 0x00800090)  // umull, smull
    {
      Write(D);
      latency = LONG_MULTIPLY_LATENCY;
      cycles = 3;
      return true;
    }
    return false;
  }

  DOLPHIN_FORCE_INLINE bool Media()
  {
    ReadEarly(M);
    Write(D);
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
      Read(N);
      return true;
    }
    if ((word & 0x0FA00030) == 0x06A00010)  // ssat, usat
    {
      latency = SATURATE_LATENCY;
      return true;
    }
    return false;
  }

  // offset: from the base register, before any change of it.
  DOLPHIN_FORCE_INLINE void MemoryAccess(s32 offset, u32 size, bool is_load)
  {
    ReadEarly(N);
    u32 memory = 1U << OTHER_MEMORY;
    if (((word >> N) & 15) == state_base)
    {
      const auto get_bit = [](s32 state_offset) {
        return 1U << (FIRST_STATE_WORD +
                      (static_cast<u32>(state_offset) / sizeof(u32)) % STATE_WORDS);
      };
      memory = get_bit(offset) | get_bit(offset + static_cast<s32>(size) - 1);
    }
    (is_load ? reads : writes) |= memory;
  }

  DOLPHIN_FORCE_INLINE void BaseUpdate()
  {
    Write(N);
    quick_writes = RegBit(word, N);
  }

  // Words and bytes.
  DOLPHIN_FORCE_INLINE bool LoadStore()
  {
    const bool is_load = IsSet(word, 20);
    const bool before = IsSet(word, 24);
    s32 offset = 0;
    if (IsSet(word, 25))
    {
      if (((word >> N) & 15) == state_base)
        return false;
      ReadEarly(M);
      // Only [base + (index << 2)] is as fast as an index that isn't shifted.
      const u32 shift = (word >> 5) & 0x7F;
      if (shift != 0 && shift != (2U << 2))
        cycles = 2;
    }
    else if (before)
    {
      offset = static_cast<s32>(word & 0xFFF);
      offset = IsSet(word, 23) ? offset : -offset;
    }
    is_load ? Write(D) : Read(D);
    latency = LOAD_LATENCY + cycles - 1;
    MemoryAccess(offset, IsSet(word, 22) ? 1 : 4, is_load);
    if (!before || IsSet(word, 21))
      BaseUpdate();
    return true;
  }

  // Halfwords, signed bytes and pairs of registers.
  DOLPHIN_FORCE_INLINE bool ExtraLoadStore()
  {
    const u32 type = (word >> 5) & 3;
    const bool before = IsSet(word, 24);
    const bool is_pair = !IsSet(word, 20) && type != 1;
    const bool is_load = IsSet(word, 20) || type == 2;
    s32 offset = 0;
    if (!IsSet(word, 22))
    {
      if (((word >> N) & 15) == state_base)
        return false;
      ReadEarly(M);
    }
    else if (before)
    {
      offset = static_cast<s32>(((word >> 4) & 0xF0) | (word & 0x0F));
      offset = IsSet(word, 23) ? offset : -offset;
    }
    if (is_pair)
      (is_load ? writes : reads) |= 3U << ((word >> D) & 15);
    else
      is_load ? Write(D) : Read(D);
    latency = LOAD_LATENCY;
    MemoryAccess(offset, is_pair ? 8 : 1, is_load);
    if (!before || IsSet(word, 21))
      BaseUpdate();
    return true;
  }

  DOLPHIN_FORCE_INLINE bool VFPDataProcessing()
  {
    if ((word & 0x0F000E10) != 0x0E000A00)
      return false;
    const bool is_double = IsSet(word, 8);
    const u32 single_d = FieldS(word, D, 22);
    const u32 single_m = FieldS(word, M, 5);
    const u32 d = is_double ? FieldD(word, D) : single_d;
    const u32 n = is_double ? FieldD(word, N) : FieldS(word, N, 7);
    const u32 m = is_double ? FieldD(word, M) : single_m;

    const u32 operation = ((word >> 21) & 4) | ((word >> 20) & 3);
    latency = VFP_LATENCY;
    vfp_reads = n | m;
    vfp_writes = d;
    switch (operation)
    {
    case 0:  // vmla, vmls
    case 1:  // vnmla, vnmls
      vfp_reads |= d;
      [[fallthrough]];
    case 2:  // vmul, vnmul
      if (is_double)
      {
        cycles = 2;
        latency = VFP_DOUBLE_MULTIPLY_LATENCY;
      }
      return true;
    case 3:  // vadd, vsub
      return true;
    case 4:  // vdiv
      latency = is_double ? VFP_DOUBLE_DIVIDE_LATENCY : VFP_DIVIDE_LATENCY;
      return !IsSet(word, 6);
    case 7:  // the others, with one operand
      break;
    default:
      return false;
    }
    if (!IsSet(word, 6))
      return false;

    vfp_reads = m;
    switch ((word >> N) & 15)
    {
    case 0:  // vmov, vabs
      latency = VFP_MOVE_LATENCY;
      return true;
    case 1:  // vneg, vsqrt
      latency = VFP_MOVE_LATENCY;
      return !IsSet(word, 7);
    case 4:  // vcmp
    case 5:  // vcmp with 0
      vfp_reads = IsSet(word, 16) ? d : d | m;
      vfp_writes = 0;
      writes = 1U << VFP_FLAGS;
      latency = VFP_COMPARE_LATENCY;
      return true;
    case 7:  // vcvt between singles and doubles
      vfp_writes = is_double ? single_d : FieldD(word, D);
      return true;
    case 8:  // vcvt from an integer
      vfp_reads = single_m;
      return true;
    case 12:  // vcvt to an integer
    case 13:
      vfp_writes = single_d;
      return true;
    default:
      return false;
    }
  }

  DOLPHIN_FORCE_INLINE bool VFPLoadStore()
  {
    if ((word & 0x0F200E00) != 0x0D000A00)  // vldr, vstr
      return false;
    const bool is_double = IsSet(word, 8);
    const bool is_load = IsSet(word, 20);
    const s32 offset = static_cast<s32>((word & 0xFF) * 4);
    (is_load ? vfp_writes : vfp_reads) = is_double ? FieldD(word, D) : FieldS(word, D, 22);
    latency = VFP_LOAD_LATENCY;
    MemoryAccess(IsSet(word, 23) ? offset : -offset, is_double ? 8 : 4, is_load);
    return true;
  }

  DOLPHIN_FORCE_INLINE bool VFPTransfer()
  {
    const bool to_core = IsSet(word, 20);
    if ((word & 0x0FE00FF0) == 0x0C400B10)  // vmov between two core registers and a D register
    {
      for (const Field field : {D, N})
        to_core ? Write(field) : Read(field);
      (to_core ? vfp_reads : vfp_writes) = FieldD(word, M);
      cycles = 2;
      latency = VFP_TRANSFER_LATENCY + 1;
      return true;
    }
    if ((word & 0x0FE00F7F) == 0x0E000A10)  // vmov between a core register and an S register
    {
      to_core ? Write(D) : Read(D);
      (to_core ? vfp_reads : vfp_writes) = FieldS(word, N, 7);
      latency = VFP_TRANSFER_LATENCY;
      return true;
    }
    if ((word & 0x0FFFFFFF) == 0x0EF1FA10)  // vmrs apsr_nzcv, fpscr
    {
      reads = 1U << VFP_FLAGS;
      writes = 1U << FLAGS;
      cycles = 2;
      latency = 3;
      return true;
    }
    return false;
  }

  // The code only uses the host's stack through SP, so this needs no other order than that of SP.
  DOLPHIN_FORCE_INLINE bool Pop()
  {
    const u32 registers = word & 0xFFFF;
    if ((word & 0xFFFF0000) != 0xE8BD0000 || (registers & (PC_BIT | SP_BIT)) != 0 ||
        std::popcount(registers) != 2)
    {
      return false;
    }
    reads = SP_BIT;
    writes = registers | SP_BIT;
    quick_writes = SP_BIT;
    latency = LOAD_LATENCY;
    return true;
  }

  DOLPHIN_FORCE_INLINE bool DecodeKnown()
  {
    switch ((word >> 25) & 7)
    {
    case 0:
      if ((word & 0x90) == 0x90)
        return (word & 0x60) == 0 ? Multiply() : ExtraLoadStore();
      [[fallthrough]];
    case 1:
      return word != NOP_INSTRUCTION && DataProcessing();
    case 3:
      if (IsSet(word, 4))
        return Media();
      [[fallthrough]];
    case 2:
      return LoadStore();
    case 6:
      return VFPLoadStore() || VFPTransfer();
    case 7:
      return VFPDataProcessing() || VFPTransfer();
    default:  // several registers at once, and branches
      return false;
    }
  }

  // Returns whether the instruction can move. If not, nothing here has a meaning, except for
  // goes_elsewhere and whether it reads the flags.
  DOLPHIN_FORCE_INLINE bool Decode()
  {
    const u32 cond = word >> 28;
    if (cond == COND_NONE)
    {
      if ((word & 0xFF70F000) != 0xF550F000)  // pld
        return false;
      ReadEarly(N);
      return true;
    }
    if (DecodeKnown() && ((reads | writes) & (PC_BIT | SP_BIT)) == 0)
    {
      if (cond != COND_ALWAYS)
      {
        // The old value stays if it doesn't run.
        reads |= (1U << FLAGS) | writes;
        vfp_reads |= vfp_writes;
      }
      return true;
    }
    read_fields = 0;
    write_fields = 0;
    early_reads = 0;
    vfp_reads = 0;
    vfp_writes = 0;
    cycles = 1;
    latency = ALU_LATENCY;
    if (IsBranch(word) || IsBranchToRegister(word))
    {
      goes_elsewhere = cond == COND_ALWAYS;
      reads = goes_elsewhere ? 0 : 1U << FLAGS;
      writes = 0;
      return false;
    }
    if (Pop())
      return true;
    reads = 0;
    writes = 0;
    return false;
  }

  DOLPHIN_FORCE_INLINE void Store(Instruction* result) const
  {
    result->reads = reads;
    result->writes = writes;
    result->vfp_reads = vfp_reads;
    result->vfp_writes = vfp_writes;
    result->early_reads = static_cast<u16>(early_reads);
    result->quick_writes = static_cast<u16>(quick_writes);
    result->latency = static_cast<u8>(latency);
    result->cycles = static_cast<u8>(cycles);
    result->read_fields = static_cast<u8>(read_fields);
    result->write_fields = static_cast<u8>(write_fields);
    result->goes_elsewhere = goes_elsewhere;
  }
};

void Scheduler::Decode(u32 word, Instruction* result) const
{
  Decoder decoder{word, m_state_base};
  result->can_move = decoder.Decode();
  decoder.Store(result);
  result->exit_reads = 0;
  result->vfp_exit_reads = 0;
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
    Instruction next;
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
      next = {};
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
      next = {};
      next.reads = CALL_READS | RegBit(word, 0);
      next.writes = CALL_WRITES;
      next.vfp_writes = CALL_VFP_WRITES;
    }
    else if ((word & 0x0F7F0000) == 0x051F0000)  // ldr with an address near this one
    {
      next = {};
      next.writes = RegBit(word, 12);
    }
    else if (word != NOP_INSTRUCTION)
    {
      Decode(word, &next);
      if (!next.can_move)
        return;
    }
    else
    {
      continue;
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
  ForEachBitUpwards(fields, [&](u32 field) { registers |= RegBit(word, field * 4); });
  return registers;
}
}  // namespace

// In the order in which they begin.
void Scheduler::FindValues(size_t begin, size_t end, std::span<const u32> code)
{
  m_values.clear();
  std::array<size_t, 16> current{};
  ForEachBitUpwards(m_scratch_registers, [&](u32 reg) {
    current[reg] = m_values.size();
    m_values.push_back({begin, begin, reg, true});
  });
  for (size_t i = begin; i < end; ++i)
  {
    const Instruction& instruction = m_instructions[i];
    const u32 word = code[i];
    ForEachBitUpwards(
        (instruction.reads | instruction.exit_reads) & m_scratch_registers, [&](u32 reg) {
          // The code of a side exit stays as it is.
          Value& value = m_values[current[reg]];
          value.end = i;
          const u32 named =
              GetNamedRegisters(word, instruction.read_fields | instruction.write_fields);
          if (((instruction.exit_reads | ~named) >> reg & 1) != 0)
            value.is_fixed = true;
        });
    const u32 named = GetNamedRegisters(word, instruction.write_fields);
    ForEachBitUpwards(instruction.writes & m_scratch_registers, [&](u32 reg) {
      if (KeepsRegister(word, instruction.quick_writes, reg))
        return;
      current[reg] = m_values.size();
      m_values.push_back({i, i, reg, ((named >> reg) & 1) == 0});
    });
  }
  // What's there in the end may be needed later.
  ForEachBitUpwards(m_scratch_registers, [&](u32 reg) {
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
    ForEachBitUpwards(m_scratch_registers, [&](u32 reg) {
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
  ForEachBitUpwards(m_scratch_registers,
                    [&](u32 reg) { new_reg[reg] = m_values[next_value++].reg; });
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
    ForEachBitUpwards(instruction.read_fields, rename);
    ForEachBitUpwards(instruction.writes & m_scratch_registers, [&](u32 reg) {
      if (!KeepsRegister(word, instruction.quick_writes, reg))
        new_reg[reg] = m_values[next_value++].reg;
    });
    ForEachBitUpwards(instruction.write_fields, rename);
    if (new_word == word)
      continue;
    code[i] = new_word;
    const Instruction old = instruction;
    Decode(new_word, &instruction);
    instruction.writes |= old.writes & (1U << OTHER_MEMORY);
    instruction.exit_reads = old.exit_reads;
    instruction.vfp_exit_reads = old.vfp_exit_reads;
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
  // The time of the end. It's later than anything that never happens, which is at 0.
  constexpr u32 END_TIME = 64;
  u32 core_used = 0;
  u32 vfp_used = 0;
  const auto need = [](Times* times, u32 time) {
    if (time > times->value_needed)
      times->value_needed = static_cast<u16>(time);
  };

  u32 time = END_TIME;
  for (size_t i = end; i < following_end; ++i)
  {
    const Instruction& instruction = m_instructions[i];
    core_used |= instruction.reads;
    vfp_used |= instruction.vfp_reads;
    ForEachBit(instruction.reads, [&](u32 reg) {
      need(&m_core_times[reg], time + ((u32{instruction.early_reads} >> reg) & 1));
    });
    ForEachBit(instruction.vfp_reads, [&](u32 reg) { need(&m_vfp_times[reg], time); });
    time -= instruction.cycles;
  }

  for (size_t i = end; i-- > begin;)
  {
    const Instruction& instruction = m_instructions[i];
    const u32 reads = instruction.reads | instruction.exit_reads;
    const u32 vfp_reads = instruction.vfp_reads | instruction.vfp_exit_reads;
    core_used |= reads | instruction.writes;
    vfp_used |= vfp_reads | instruction.vfp_writes;

    // When the next one starts that has to come after this one, and when a result is needed.
    u32 next = END_TIME;
    u32 needed = 0;
    ForEachBit(instruction.writes, [&](u32 index) {
      const Times& times = m_core_times[index];
      const bool is_quick = ((u32{instruction.quick_writes} >> index) & 1) != 0;
      needed = std::max<u32>(needed,
                             times.value_needed + (is_quick ? ALU_LATENCY : instruction.latency));
      next = std::max({next, u32{times.next_use}, times.next_write});
    });
    ForEachBit(instruction.vfp_writes, [&](u32 index) {
      const Times& times = m_vfp_times[index];
      needed = std::max<u32>(needed, times.value_needed + instruction.latency);
      next = std::max({next, u32{times.next_use}, times.next_write});
    });
    ForEachBit(reads, [&](u32 index) { next = std::max(next, m_core_times[index].next_write); });
    ForEachBit(vfp_reads, [&](u32 index) { next = std::max(next, m_vfp_times[index].next_write); });
    const u32 priority = std::max(next + instruction.cycles, needed);
    m_priorities[i] = static_cast<u16>(priority);

    ForEachBit(instruction.writes, [&](u32 index) { m_core_times[index] = {0, 0, priority}; });
    ForEachBit(instruction.vfp_writes, [&](u32 index) { m_vfp_times[index] = {0, 0, priority}; });
    ForEachBit(instruction.reads & CORE_REGS_MASK, [&](u32 index) {
      need(&m_core_times[index], priority + ((u32{instruction.early_reads} >> index) & 1));
    });
    ForEachBit(instruction.vfp_reads, [&](u32 index) { need(&m_vfp_times[index], priority); });
    // Memory has no latency.
    const auto use = [&](Times* times) {
      if (priority > times->next_use)
        times->next_use = static_cast<u16>(priority);
    };
    ForEachBit((instruction.reads & ~CORE_REGS_MASK) | instruction.exit_reads,
               [&](u32 index) { use(&m_core_times[index]); });
    ForEachBit(instruction.vfp_exit_reads, [&](u32 index) { use(&m_vfp_times[index]); });
  }

  ForEachBit(core_used, [&](u32 index) { m_core_times[index] = {}; });
  ForEachBit(vfp_used, [&](u32 index) { m_vfp_times[index] = {}; });
}

// Whenever another instruction can start: of all those in the window that needn't wait, the one
// that should have started the longest ago.
void Scheduler::Reorder(std::span<u32> code, size_t begin, size_t end)
{
  // Instructions in the window have a slot, which is a bit in these masks.
  static_assert(WINDOW <= 16);
  constexpr u32 ALL_SLOTS = (1U << WINDOW) - 1;
  struct Waiting
  {
    const Instruction* instruction;
    size_t index;
    u32 word;
    u32 before;      // the instructions that still have to come first
    u32 after;       // those that have to wait for this one
    u32 ready_time;  // set once nothing has to come first any more
  };
  std::array<Waiting, WINDOW> window;
  u32 waiting = 0;     // for others
  u32 candidates = 0;  // those that aren't

  const auto enter = [&](size_t index) {
    const Instruction& instruction = m_instructions[index];
    const u32 slot = static_cast<u32>(index % WINDOW);
    const u32 bit = 1U << slot;
    // Reads stay after the last write, and writes after that and all reads since then.
    u32 before_reads = 0;
    u32 before_writes = 0;
    const auto add = [&](u32 reads, u32 writes, std::array<u32, 32>& accesses) {
      ForEachBit(reads, [&](u32 resource) {
        before_reads |= accesses[resource];
        accesses[resource] |= bit << 16;
      });
      ForEachBit(writes, [&](u32 resource) {
        before_writes |= accesses[resource];
        accesses[resource] = bit;
      });
    };
    add(instruction.reads | instruction.exit_reads, instruction.writes, m_core_accesses);
    add(instruction.vfp_reads | instruction.vfp_exit_reads, instruction.vfp_writes, m_vfp_accesses);
    const u32 before = (before_reads | before_writes | (before_writes >> 16)) & (ALL_SLOTS & ~bit);
    window[slot] = {&instruction, index, code[index], before, 0, 0};
    if (before == 0)
    {
      window[slot].ready_time = GetReadyTime(instruction);
      candidates |= bit;
      return;
    }
    waiting |= bit;
    ForEachBit(before, [&](u32 other) { window[other].after |= bit; });
  };
  const auto leave = [&](u32 slot) {
    const Instruction& instruction = *window[slot].instruction;
    const u32 bit = 1U << slot;
    const u32 others = ~(bit | (bit << 16));
    ForEachBit(instruction.reads | instruction.exit_reads | instruction.writes,
               [&](u32 resource) { m_core_accesses[resource] &= others; });
    ForEachBit(instruction.vfp_reads | instruction.vfp_exit_reads | instruction.vfp_writes,
               [&](u32 resource) { m_vfp_accesses[resource] &= others; });
    candidates &= ~bit;
    ForEachBit(window[slot].after, [&](u32 other) {
      window[other].before &= ~bit;
      if (window[other].before != 0)
        return;
      window[other].ready_time = GetReadyTime(*window[other].instruction);
      candidates |= 1U << other;
      waiting &= ~(1U << other);
    });
  };

  size_t first = begin;  // in the window
  size_t entered = begin;
  for (size_t position = begin; position < end; ++position)
  {
    while (first < entered && (((waiting | candidates) >> (first % WINDOW)) & 1) == 0)
      ++first;
    while (entered < std::min(first + WINDOW, end))
      enter(entered++);

    u32 best = 0;
    u32 best_time = ~0U;
    u32 best_priority = 0;
    ForEachBit(candidates, [&](u32 slot) {
      const Waiting& other = window[slot];
      const u32 time = std::max(other.ready_time, m_now);
      if (time > best_time)
        return;
      const u32 priority = m_priorities[other.index];
      if (time == best_time && (priority < best_priority ||
                                (priority == best_priority && other.index > window[best].index)))
      {
        return;
      }
      best = slot;
      best_time = time;
      best_priority = priority;
    });

    const Waiting& next = window[best];
    // A branch's distance is from where it is.
    code[position] = IsBranch(next.word) ?
                         (next.word & 0xFF000000) |
                             ((next.word + static_cast<u32>(next.index - position)) & 0x00FFFFFF) :
                         next.word;
    m_new_positions[next.index] = static_cast<u32>(position);
    Execute(*next.instruction, best_time);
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
      mark = Mark::Fixed;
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
    Decode(m_marks[i] == Mark::Fixed ? NOP_INSTRUCTION : word, &m_instructions[i]);
    m_new_positions[i] = static_cast<u32>(i);
    if (m_marks[i] != Mark::Fixed && IsBranch(word) && !IsSet(word, 24) &&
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

// --- The quick way ---

// Which registers don't have their values yet, as time goes by.
struct Scheduler::Arrivals
{
  // Of the core: those that didn't a cycle ago, don't now, and won't in the next one.
  u32 missing_before = 0;
  u32 missing = 0;
  u32 missing_after = 0;
  // Of the VFP: those that don't now, and which ones get their values in each of the next cycles.
  static constexpr u32 VFP_CYCLES = 16;
  u32 vfp_missing = 0;
  u32 now = 0;
  std::array<u32, VFP_CYCLES> vfp{};

  // Whether an instruction has everything it needs. (Decoder and Waiting have the same names.)
  DOLPHIN_FORCE_INLINE bool HaveArrived(const auto& instruction) const
  {
    return ((instruction.reads & missing) | (instruction.early_reads & missing_before) |
            (instruction.vfp_reads & vfp_missing)) == 0;
  }

  DOLPHIN_FORCE_INLINE void PassCycle()
  {
    missing_before = missing;
    missing = missing_after;
    missing_after = 0;
    if (vfp_missing != 0)
    {
      now = (now + 1) % VFP_CYCLES;
      vfp_missing &= ~vfp[now];
      vfp[now] = 0;
    }
  }

  // Goes on to when the next instruction could start.
  DOLPHIN_FORCE_INLINE void Start(const auto& instruction)
  {
    const u32 cycles = instruction.cycles;
    for (u32 i = 0; i < cycles; ++i)
      PassCycle();

    // Nothing that the core's registers get takes longer than this.
    const u32 more_cycles = instruction.latency - cycles;
    const u32 written = instruction.writes & CORE_REGS_MASK;
    const u32 late = written & ~u32{instruction.quick_writes};
    missing_before |= written;
    if (more_cycles >= 1)
      missing |= late;
    if (more_cycles >= 2)
      missing_after |= late;
    if (instruction.vfp_writes != 0)
    {
      vfp_missing |= instruction.vfp_writes;
      vfp[(now + std::min(more_cycles, VFP_CYCLES - 1)) % VFP_CYCLES] |= instruction.vfp_writes;
    }
  }
};

// The instructions that have been looked at, but not done yet, and what comes after them.
struct Scheduler::QuickWindow
{
  struct Waiting
  {
    u32 word;
    u32 reads;
    u32 writes;
    u32 vfp_reads;
    u32 vfp_writes;
    u16 early_reads;
    u16 quick_writes;
    u8 latency;
    u8 cycles;
    bool can_move;
  };

  const Scheduler& scheduler;
  const u32* next;
  const Mark* next_mark;
  u32 count = 0;
  // In the order of the code. Behind them are the places that are free.
  std::array<Waiting*, QUICK_WINDOW> order;
  std::array<Waiting, QUICK_WINDOW> places;

  QuickWindow(const Scheduler& scheduler_, std::span<const u32> code)
      : scheduler(scheduler_), next(code.data()), next_mark(scheduler.m_marks.data())
  {
    for (u32 i = 0; i < QUICK_WINDOW; ++i)
      order[i] = &places[i];
  }

  DOLPHIN_FORCE_INLINE bool IsEmpty() const { return count == 0; }

  // The next instruction doesn't have to wait here.
  DOLPHIN_FORCE_INLINE void Skip()
  {
    ++next;
    ++next_mark;
  }

  DOLPHIN_FORCE_INLINE void Enter(const Decoder& decoder, bool can_move)
  {
    Waiting& waiting = *order[count++];
    waiting.word = decoder.word;
    waiting.reads = decoder.reads;
    waiting.writes = decoder.writes;
    waiting.vfp_reads = decoder.vfp_reads;
    waiting.vfp_writes = decoder.vfp_writes;
    waiting.early_reads = static_cast<u16>(decoder.early_reads);
    waiting.quick_writes = static_cast<u16>(decoder.quick_writes);
    waiting.latency = static_cast<u8>(decoder.latency);
    waiting.cycles = static_cast<u8>(decoder.cycles);
    waiting.can_move = can_move && *next_mark != Mark::Fixed;
    Skip();
  }

  // Lets another instruction in, unless it has to stay after all of these anyway.
  bool EnterNext()
  {
    if (count == QUICK_WINDOW || *next_mark != Mark::None)
      return false;
    Decoder decoder{*next, scheduler.m_state_base};
    const bool can_move = decoder.Decode();
    Enter(decoder, can_move);
    return true;
  }

  // Finds the first one that has everything it needs, or passes cycles until there is one.
  DOLPHIN_FORCE_INLINE u32 Choose(Arrivals* arrivals)
  {
    constexpr u32 FIRST_BIT = 1U << 31;
    u32 candidates = 0;  // those that needn't stay after one before them
    u32 reads = 0;
    u32 writes = 0;
    u32 vfp_reads = 0;
    u32 vfp_writes = 0;
    for (u32 i = 0; i < count || EnterNext(); ++i)
    {
      const Waiting& waiting = *order[i];
      if (i != 0 && !waiting.can_move)
        break;
      if ((((waiting.reads | waiting.writes) & writes) | (waiting.writes & reads) |
           ((waiting.vfp_reads | waiting.vfp_writes) & vfp_writes) |
           (waiting.vfp_writes & vfp_reads)) == 0)
      {
        if (arrivals->HaveArrived(waiting))
          return i;
        candidates |= FIRST_BIT >> i;
      }
      if (!waiting.can_move)
        break;
      reads |= waiting.reads;
      writes |= waiting.writes;
      vfp_reads |= waiting.vfp_reads;
      vfp_writes |= waiting.vfp_writes;
    }

    while (true)
    {
      arrivals->PassCycle();
      for (u32 rest = candidates; rest != 0;)
      {
        const u32 i = static_cast<u32>(std::countl_zero(rest));
        if (arrivals->HaveArrived(*order[i]))
          return i;
        rest &= ~(FIRST_BIT >> i);
      }
    }
  }

  // What this returns is there until the next one enters.
  DOLPHIN_FORCE_INLINE const Waiting& Take(u32 index)
  {
    --count;
    for (u32 i = index; i < count; ++i)
      std::swap(order[i], order[i + 1]);
    return *order[count];
  }
};

void Scheduler::RunQuickly(std::span<u32> code, size_t main_count,
                           std::span<const AccessExit> access_exits)
{
  ASSERT(main_count <= code.size());
  FindMarks(code, main_count);
  for (const AccessExit& access_exit : access_exits)
  {
    if (access_exit.access < main_count)
      m_marks[access_exit.access] = Mark::Fixed;
  }
  // Behind the last one.
  m_marks.push_back(Mark::Fixed);

  Arrivals arrivals;
  QuickWindow window{*this, code.first(main_count)};
  for (u32& word : code.first(main_count))
  {
    if (window.IsEmpty())
    {
      Decoder decoder{word, m_state_base};
      const bool can_move = decoder.Decode();
      if (arrivals.HaveArrived(decoder))
      {
        arrivals.Start(decoder);
        window.Skip();
        continue;
      }
      window.Enter(decoder, can_move);
    }
    const QuickWindow::Waiting& next = window.Take(window.Choose(&arrivals));
    word = next.word;
    arrivals.Start(next);
  }
}
}  // namespace Arm11Gen
