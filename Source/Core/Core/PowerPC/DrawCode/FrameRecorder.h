// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Runs a game in the interpreter for a few frames, while a CallRecord watches what it does.

#pragma once

#include <array>
#include <memory>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/DrawCode/CallRecord.h"
#include "Core/PowerPC/DrawCode/CommandReader.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/Interpreter/Interpreter.h"
#include "Core/PowerPC/MMU.h"
#include "Core/PowerPC/PowerPC.h"

namespace Core
{
class System;
}
struct GekkoOPInfo;

namespace DrawCode
{
class FrameRecorder
{
public:
  // Frames differ a bit from each other. One alone would say less about what a function does.
  static constexpr u32 NUM_FRAMES = 3;
  // If there's no room for another one, these have to do.
  static constexpr u32 MIN_FRAMES = 2;

  explicit FrameRecorder(Core::System& system);

  // Goes on until the end of the next frame, and then records whole frames. The CPU thread calls
  // this between two timing slices. Returns nullptr if it has worked, or what's wrong.
  const char* Run();

  const CallRecord& GetRecord() const { return *m_record; }
  // How many of them are complete.
  u32 GetNumFrames() const { return m_num_frame_ends - 1; }
  // The function that the game calls once in each frame, for the command that makes it visible.
  u32 GetFrameEndFunction() const { return m_frame_end_function; }

private:
  enum class Access : u8
  {
    None,
    Load,
    Store,
    QuantizedLoad,
    QuantizedStore,
    ClearLine,
  };
  static constexpr u32 NO_ADDRESS = 0xFFFFFFFF;
  static constexpr u8 NO_REGISTER = 0xFF;
  struct AccessInfo
  {
    Access access = Access::None;
    u8 size = 0;
    bool is_indexed = false;
  };
  struct Instruction
  {
    u32 address = 1;
    UGeckoInstruction inst;
    AccessInfo access{};
    // The number of the register (for a CallRecord) if this only moves all of it.
    u8 moved_register = NO_REGISTER;
    // Does something that has nothing to do with memory or normal registers.
    bool is_special = false;
    // Masks of registers for a CallRecord.
    u64 reads = 0;
    u64 writes = 0;
  };

  // What makes up most of a program, see FrameRecorder_Plain.cpp.
  enum class PlainKind : u8
  {
    Unknown,    // hasn't been looked at yet
    Different,  // that's for RunInstruction()
    Integer,
    Multiply,
    FloatingPoint,
    Branch,
    CacheLine,
    LoadByte,
    LoadHalf,
    LoadSignedHalf,
    LoadWord,
    LoadFloat,
    LoadDouble,
    LoadPair,
    StoreByte,
    StoreHalf,
    StoreWord,
    StoreFloat,
    StoreDouble,
    StorePair,
  };
  struct PlainInstruction
  {
    UGeckoInstruction inst;
    Interpreter::Instruction function = nullptr;
    PlainKind kind = PlainKind::Unknown;
    u8 cycles = 0;
    // For loads and stores.
    bool is_indexed : 1 = false;
    bool is_update : 1 = false;
    // Whether it may only move a register to or from the function's part of the stack. It's that
    // one, and isn't in the lists.
    bool may_move : 1 = false;
    u8 moved_register = 0;
    s16 offset = 0;
    // The registers for a CallRecord. Those that stand for none fill the rest.
    CallRecord::RegisterList reads{};
    CallRecord::RegisterList writes{};
  };
  static constexpr u32 LINE_SIZE = 32;
  static constexpr u32 LINE_INSTRUCTIONS = LINE_SIZE / sizeof(UGeckoInstruction);
  static constexpr u32 NUM_LINES = 2048;

  // A page of memory at some effective address.
  static constexpr u32 PAGE_SIZE = CallRecord::PAGE_WORDS * sizeof(u32);
  static constexpr u32 NUM_PAGES = 64;
  struct Page
  {
    // Its address if it's known where it is, for loads and for stores.
    u32 load_address = NO_ADDRESS;
    u32 store_address = NO_ADDRESS;
    u8* data = nullptr;  // nullptr for the gather pipe
    u32* writers = nullptr;
    CallRecord::Word first_word = 0;
  };

  // The handler of an interrupt or another exception.
  struct Interrupt
  {
    // Numbers of threads in the record.
    u32 thread = 0;
    u32 interrupted_thread = 0;
    // What the game was at.
    u32 os_thread = 0;
    u32 address = 0;
    u32 stack_pointer = 0;
  };
  static constexpr u32 MAX_INTERRUPTS = 4;

  static AccessInfo GetAccess(UGeckoInstruction inst);
  const Instruction& Decode(u32 address, u32 hex);

  // The same if the CPU doesn't translate data addresses. NO_ADDRESS if there's nothing.
  u32 GetPhysicalAddress(u32 address) const
  {
    return m_ppc_state.msr.DR ? Translate(address) : address;
  }
  u32 Translate(u32 address) const
  {
    constexpr u32 OFFSET_MASK = PowerPC::BAT_PAGE_SIZE - 1;
    const u32 bat = m_dbat_table[address >> PowerPC::BAT_INDEX_SHIFT];
    if ((bat & PowerPC::BAT_MAPPED_BIT) == 0)
      return NO_ADDRESS;
    return (bat & ~OFFSET_MASK) | (address & OFFSET_MASK);
  }
  // Returns nullptr if this isn't memory.
  const u8* GetMemory(u32 physical_address, u32 size = 4) const;
  u32 ReadWord(u32 address) const;
  u32 GetStackPointer() const;

  // Whether the program may go on after a jump. Elsewhere, it always does.
  bool GoesOn() const
  {
    return m_ppc_state.downcount > 0 && !m_error && !m_record->HasFailed() &&
           m_num_frame_ends <= NUM_FRAMES;
  }
  // One instruction, whatever it is. Returns true if that has been a jump.
  bool RunInstruction();
  // Returns true if the program can't go on after a jump, and false if the next instruction isn't
  // plain.
  bool RunPlainly();
  bool CanRunPlainly() const;
  PlainInstruction* FindPlainInstruction(u32 address);
  void ReadLine(u32 line_address, PlainInstruction* line);
  void Decode(u32 address, PlainInstruction* op);
  // For loads and stores with two registers for the address, the one of those with an offset that
  // do the same.
  static u32 GetLoadStoreOpcode(UGeckoInstruction inst)
  {
    return inst.OPCD == 31 && inst.SUBOP10 % 32 == 23 ? 32 + inst.SUBOP10 / 32 : inst.OPCD;
  }
  static PlainKind GetPlainKind(UGeckoInstruction inst, const GekkoOPInfo& info);
  void ForgetLine(u32 address);
  const Page* FindPage(u32 page_address, bool is_store);
  void ForgetPages();
  u32 GetAccessAddress(const PlainInstruction& op) const;
  // These return false if it isn't as simple as usual. Then nothing has happened yet.
  template <typename T, typename SetRegister>
  bool Load(const PlainInstruction& op, SetRegister set_register);
  template <typename T>
  bool Store(const PlainInstruction& op, T value);
  template <typename T>
  void SendToGatherPipe(T value);
  // Whether the pairs that a psq_l or psq_st is for are floats.
  bool HasFloats(const PlainInstruction& op) const;

  // Adds those from the last time to this address to the innermost call.
  void CountInstructions(u32 end)
  {
    m_record->CountInstructions((end - m_first_uncounted) / sizeof(UGeckoInstruction));
    m_first_uncounted = end;
  }
  void OnMemoryAccess(const Instruction& op, u64* reads, u64* writes);
  void OnTransfer(u32 dmal_value);
  void BeforeSpecial(UGeckoInstruction inst);
  void OnJump(UGeckoInstruction inst, u32 address);
  bool SavesRegisters(u32 function) const;
  void OnLoop(u32 target);

  u32 GetOSThread() const;
  CallRecord::Stack FindStack(u32 os_thread) const;
  void SelectOSThread();
  void OnInterrupt();
  void OnReturnFromInterrupt(u32 address);

  void OnGraphicsData(const u8* data, u32 size);
  bool IsCopyToScreen(const u8* data, u32 size);
  void IgnoreLibraryState();
  void OnFrameEnd();
  bool FindFrameEndFunction();

  Core::System& m_system;
  PowerPC::PowerPCState& m_ppc_state;
  const PowerPC::BatTable& m_dbat_table;
  std::unique_ptr<CallRecord> m_record;
  // As soon as there's been the end of a frame.
  std::unique_ptr<CommandReader> m_reader;
  std::vector<Instruction> m_instructions;
  std::vector<PlainInstruction> m_plain_instructions;
  std::vector<u32> m_line_addresses;
  std::array<Page, NUM_PAGES> m_pages{};
  // How many the record had when these pages were looked up.
  u32 m_num_record_pages = 0;
  u32 m_first_uncounted = 0;

  std::vector<std::pair<u32, u32>> m_os_threads;  // addresses, and numbers in the record
  std::array<Interrupt, MAX_INTERRUPTS> m_interrupts{};
  u32 m_num_interrupts = 0;
  u32 m_num_interrupt_threads = 0;
  u32 m_thread = 0;

  // The registers when the program was at the end of a loop the last time.
  struct Loop
  {
    u32 target = 0;
    std::array<u32, 33> registers{};
    u32 num_rounds = 0;
    bool has_changed_memory = false;
  };
  Loop m_loop;

  // How much was in the gather pipe before the current instruction has put something there.
  u32 m_pipe_size = 0;
  bool m_sends_data = false;
  std::array<u8, 10> m_last_data{};
  // The words that the program has read last.
  std::array<CallRecord::Word, 16> m_last_reads{};
  u32 m_num_reads = 0;

  u32 m_num_frame_ends = 0;
  // Who has sent the last command.
  u16 m_frame_end_path = CallRecord::NO_PATH;
  u32 m_frame_end_function = 0;
  const char* m_error = nullptr;
};
}  // namespace DrawCode
