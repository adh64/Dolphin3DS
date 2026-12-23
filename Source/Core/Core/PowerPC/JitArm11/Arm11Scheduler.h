// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstddef>
#include <span>
#include <vector>

#include "Common/CommonTypes.h"

namespace Arm11Gen
{
// Puts generated code in an order in which the CPU waits less.
//
// The ARM11 starts one instruction after the other, at most one per cycle. An instruction that
// needs a result which isn't there yet waits, and everything after it does, too: two cycles after a
// load, up to seven after most of what the VFP does. Often there is something else to do in the
// meantime, just a few instructions further on.
//
// Only what's between two instructions that have to stay where they are changes its order. These
// are the targets of branches, calls, most branches, and all instructions that Arm11Emitter has for
// special purposes. What the code does stays the same if it accesses the memory at state_base (the
// address in that register, plus or minus a constant) in no other way.
//
// Side exits, which are branches out of the main path that don't come back, can be moved, too. What
// the code there needs has happened before them, and nothing that it would notice.
class Scheduler
{
public:
  // scratch_registers: a bit for each of those that can be exchanged for one another. Often this is
  // what allows two instructions to change places.
  Scheduler(u8 state_base, u32 scratch_registers)
      : m_state_base(state_base), m_scratch_registers(scratch_registers)
  {
  }

  // Code that never comes back when it's called with BL, and which registers it reads besides SP
  // and the flags. (It may rely on everything that's in memory.)
  struct WayOut
  {
    const u8* code;
    u32 reads;
  };
  void SetWaysOut(std::span<const WayOut> ways_out);

  // A load or store that leaves the main path if it raises a data abort, as indices of
  // instructions.
  struct AccessExit
  {
    u32 access;
    u32 exit;
  };

  // code: all code that may branch to its first main_count instructions, which are the ones that
  // get reordered. access_exits: in the order of the accesses, and changed to where those are then.
  void Run(std::span<u32> code, size_t main_count, std::span<AccessExit> access_exits);

private:
  // What instructions read and write, as bits: r0-r14, the flags of the core and the VFP, and
  // memory. That's one bit per word for the CPU state, where words with the same bit are at least
  // this many words apart, and one for everything else.
  static constexpr u32 FLAGS = 16;
  static constexpr u32 VFP_FLAGS = 17;
  static constexpr u32 FIRST_STATE_WORD = 18;
  static constexpr u32 STATE_WORDS = 8;
  static constexpr u32 OTHER_MEMORY = FIRST_STATE_WORD + STATE_WORDS;
  static constexpr size_t CORE_REGS = 18;
  static constexpr u32 CORE_REGS_MASK = (1U << CORE_REGS) - 1;
  static constexpr size_t VFP_REGS = 32;
  static constexpr u32 ALL_STATE_WORDS = ((1U << STATE_WORDS) - 1) << FIRST_STATE_WORD;

  // Of this many instructions, beginning with the first one that isn't done yet, each can be the
  // next one. (More hardly ever help.) And how many after the last one that can move may matter.
  static constexpr size_t WINDOW = 16;
  static constexpr size_t MAX_FOLLOWING = 8;
  // How much code of a side exit is looked at.
  static constexpr u32 MAX_EXIT_LENGTH = 64;

  struct Instruction
  {
    u32 reads;
    u32 writes;
    u32 vfp_reads;  // S registers
    u32 vfp_writes;
    u32 exit_reads;  // what the code of a side exit reads: this only has to come first
    u32 vfp_exit_reads;
    u32 early_reads;   // these are needed a cycle earlier than the others
    u32 quick_writes;  // these can be used in the next cycle, whatever the latency
    u8 latency;        // cycles until the results can be used
    u8 cycles;         // cycles until the next instruction can start
    // Which of the fields for core registers it uses, and for what: a bit for every 4 bits.
    u8 read_fields;
    u8 write_fields;
    bool can_move;
    bool goes_elsewhere;  // the next instruction doesn't follow, or only after a call
  };

  // For the core register whose number is in the 4 bits from field on.
  static void AddRead(u32 word, u32 field, Instruction* instruction);
  static void AddEarlyRead(u32 word, u32 field, Instruction* instruction);
  static void AddWrite(u32 word, u32 field, Instruction* instruction);

  Instruction Decode(u32 word) const;
  // These return false for instructions they don't know.
  static bool DecodeDataProcessing(u32 word, Instruction* instruction);
  static bool DecodeMultiply(u32 word, Instruction* instruction);
  static bool DecodeMedia(u32 word, Instruction* instruction);
  static bool DecodeVFPDataProcessing(u32 word, Instruction* instruction);
  static bool DecodeVFPTransfer(u32 word, Instruction* instruction);
  bool DecodeLoadStore(u32 word, Instruction* instruction) const;
  bool DecodeExtraLoadStore(u32 word, Instruction* instruction) const;
  bool DecodeVFPLoadStore(u32 word, Instruction* instruction) const;
  static bool DecodePop(u32 word, Instruction* instruction);
  // offset: from the base register, before any change of it.
  void AddMemoryAccess(u32 word, s32 offset, u32 size, bool is_load,
                       Instruction* instruction) const;
  static void AddBaseUpdate(u32 word, Instruction* instruction);

  void FindMarks(std::span<const u32> code, size_t main_count);
  // Lets a branch or an access with a side exit move, if it's clear what the code there needs.
  void DecodeSideExit(std::span<const u32> code, size_t main_count, size_t exit,
                      Instruction* instruction) const;

  // The first cycle in which an instruction has everything it needs.
  u32 GetReadyTime(const Instruction& instruction) const;
  void Execute(const Instruction& instruction, u32 time);

  // These are for the instructions from begin to end, which can all move.
  void FindValues(size_t begin, size_t end, std::span<const u32> code);
  void AssignRegisters();
  void RenameRegisters(std::span<u32> code, size_t begin, size_t end);
  void FindPriorities(size_t begin, size_t end, size_t following_end);
  void Reorder(std::span<u32> code, size_t begin, size_t end);

  const u8 m_state_base;
  const u32 m_scratch_registers;
  std::vector<WayOut> m_ways_out;

  enum class Mark : u8
  {
    None,
    BranchTarget,
    Data,
  };
  std::vector<Mark> m_marks;
  std::vector<Instruction> m_instructions;
  // What a scratch register has, from the instruction that puts it there to the last one that needs
  // it.
  struct Value
  {
    size_t begin;
    size_t end;
    u32 reg;
    bool is_fixed;  // it has to stay in that register
  };
  std::vector<Value> m_values;
  std::vector<s16> m_priorities;     // how many cycles before the end each one should start
  std::vector<u32> m_new_positions;  // where each one is now

  // The cycle in which the next instruction can start, and those from which on the registers'
  // values can be used.
  u32 m_now;
  std::array<u32, CORE_REGS> m_core_ready;
  std::array<u32, VFP_REGS> m_vfp_ready;
};
}  // namespace Arm11Gen
