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
#include "Core/PowerPC/PPCTables.h"
#include "Core/PowerPC/PowerPC.h"

namespace CommandProcessor
{
class CommandProcessorManager;
}
namespace Core
{
class System;
}
namespace GPFifo
{
class GPFifoManager;
}

namespace DrawCode
{
class FrameRecorder
{
public:
  // Frames differ a bit from each other. One alone would say less about what a function does.
  static constexpr u32 NUM_FRAMES = CallRecord::MAX_FRAMES;
  // If there's no room for another one, these have to do.
  static constexpr u32 MIN_FRAMES = 2;

  explicit FrameRecorder(Core::System& system);

  // Goes on until the end of the next frame, and then records whole frames. The CPU thread calls
  // this between two timing slices. Returns nullptr if it has worked, or what's wrong.
  const char* Run();

  const CallRecord& GetRecord() const { return *m_record; }
  // How many of them are complete.
  u32 GetNumFrames() const { return m_num_frame_ends - 1; }
  CallRecord::Recording GetRecording() const { return m_record->GetRecording(GetNumFrames()); }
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

  // What makes up most of a program, see FrameRecorder_Plain.cpp. `a`, `b`, `c` and `value` are the
  // numbers that are part of an operation.
  enum class PlainKind : u8
  {
    // These aren't instructions.
    Stop,            // the next instruction is for RunInstruction()
    GoOn,            // to the next block
    CheckRegisters,  // `a` of them that others may have written, their numbers are in `value`
    MarkRegisters,   // the same for those that the innermost call writes

    Nothing,
    Function,      // number `a` of m_functions, `value` is the instruction
    FlushLine,     // the same for a line of the cache at b + c
    Multiply,      // the same for b * c
    SetImmediate,  // a = value
    AddImmediate,  // a = b + value
    Add,           // a = b + c
    Copy,  // a word in PowerPCState. The halves of `value` are its offset and the other one's
    RotateAndMask,   // a = rotate(b, c) & value
    CompareNumbers,  // field a = b <=> value, `c` is a mask of CompareFlags
    Float,           // `b` is a FloatOperation, and `a` and `value` are as for Function
            // `a` is a mask of AccessFlags, `b` the register, `c` the one for the address, if any,
            // and `value` the offset or another register.
    LoadByte,
    LoadHalf,
    LoadSignedHalf,
    LoadWord,
    LoadMultiple,
    LoadFloat,
    LoadDouble,
    LoadPair,
    StoreByte,
    StoreHalf,
    StoreWord,
    StoreMultiple,
    StoreFloat,
    StoreDouble,
    StorePair,

    // These end a block. `value` is where they lead to.
    Jump,            // `a` is a JumpKind
    BranchIf,        // if bit b of field a is c
    CountAndBranch,  // if CTR isn't 0 after that
    Return,
    OtherBranch,  // the same as for Function
  };
  enum CompareFlags : u8
  {
    IS_SIGNED = 1 << 0,
    WITH_REGISTER = 1 << 1,  // `value` is its number
  };
  enum AccessFlags : u8
  {
    IS_INDEXED = 1 << 0,  // `value` is a register
    IS_UPDATE = 1 << 1,
    // It may only move a register to or from the function's part of the stack.
    MAY_MOVE = 1 << 2,
    IS_FLOAT = 1 << 3,   // the register is an FPR
    IS_SINGLE = 1 << 4,  // one of a pair
    // The number of the GQR comes after these.
    GQR_SHIFT = 5,
  };
  enum class JumpKind : u8
  {
    Jump,
    Call,
    // Of a function that saves registers for others (see SavesRegisters).
    CallOfHelper,
  };
  enum class FloatOperation : u8
  {
    // With singles in ps0, or with pairs. `c` is a mask of FloatFlags.
    Add,
    Subtract,
    Multiply,
    MultiplyAdd,
    MultiplySubtract,
    NegativeMultiplyAdd,
    NegativeMultiplySubtract,
    // ps_sum0 and ps_sum1
    SumFirst,
    SumSecond,
    Merge,       // `c` says which half of A (bit 0) and B (bit 1) to take
    Move,        // ps0 only, `c` is a SignChange
    MovePair,    // both
    MakeSingle,  // frsp
    Compare,
  };
  enum FloatFlags : u8
  {
    IS_PAIR = 1 << 0,
    // The same half of C for both.
    FIRST_OF_C = 1 << 1,
    SECOND_OF_C = 1 << 2,
  };
  enum class SignChange : u8
  {
    None,
    Negate,
    Clear,
    Set,
  };
  struct PlainOp
  {
    u32 value = 0;
    PlainKind kind = PlainKind::Stop;
    u8 a = 0;
    u8 b = 0;
    u8 c = 0;
  };
  static_assert(sizeof(PlainOp) == 8, "the data cache is small");
  // One of them, and what a CallRecord has to know.
  struct DecodedOp
  {
    PlainOp op;
    // Masks of registers. Those that may only be moved aren't in the first two.
    u64 reads = 0;
    u64 writes = 0;
    u64 moves_from_stack = 0;
    u64 moves_to_stack = 0;
    u32 cycles = 0;
  };
  // Instructions that follow each other, up to a branch or one that isn't plain.
  struct PlainBlock
  {
    // The address of the first one. Bit 0 is set if the FPU is on.
    u32 tag = NO_ADDRESS;
    u32 first_op : 17 = 0;
    u32 num_instructions : 6 = 0;
    u32 num_cycles : 9 = 0;
  };
  static_assert(sizeof(PlainBlock) == 8);
  static constexpr u32 HAS_FPU = 1;
  static constexpr u32 MAX_BLOCK_SIZE = 32;
  // It ends after the instruction that reaches this. None takes 100.
  static constexpr u32 MAX_BLOCK_CYCLES = 400;
  // With as many as possible for registers.
  static constexpr u32 MAX_BLOCK_OPS = MAX_BLOCK_SIZE * 24;
  static constexpr u32 NUM_PLAIN_BLOCKS = 32 * 1024;
  static constexpr u32 NUM_PLAIN_OPS = 96 * 1024;
  static constexpr u32 LINE_SIZE = 32;
  static constexpr u32 NUM_CODE_LINES = 16 * 1024;

  // A page of memory at some effective address.
  static constexpr u32 PAGE_SIZE = CallRecord::PAGE_WORDS * sizeof(u32);
  static constexpr u32 NUM_PAGES = 256;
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
  bool GoesOn() const { return m_ppc_state.downcount > 0 && !m_is_done; }
  void Fail(const char* error)
  {
    m_error = error;
    m_is_done = true;
  }
  // One instruction, whatever it is. Returns true if that has been a jump.
  bool RunInstruction();

  // Returns true if the program can't go on after a jump, and false if the next instruction isn't
  // plain.
  bool RunPlainly();
  bool CanRunPlainly() const;
  // Up to the end of the block, or to the first one that can't be done here. Returns that one.
  const PlainOp* RunPlainOps(const PlainOp* op);
  void RunFunction(const PlainOp& op);
  void CompareNumbers(const PlainOp& op);
  // Returns false if the interpreter has to do it.
  bool RunFloatOp(const PlainOp& op);
  // These return nullptr or false if it isn't as simple as usual. Then nothing has happened yet.
  const u8* Load(const PlainOp& op, u32 size);
  bool Store(const PlainOp& op, u32 size, const void* data);
  bool LoadPair(const PlainOp& op);
  bool StorePair(const PlainOp& op);
  void SendToGatherPipe(const PlainOp& op, u32 size, const void* data);
  u32 GetAccessAddress(const PlainOp& op) const;
  const Page* FindPage(u32 address, bool is_store);
  void ForgetPages();
  // Something that another call has written.
  void UseRegister(const PlainOp& op, u32 reg);
  void UseWord(const PlainOp& op, CallRecord::Word word, u32 writer);
  // One of the GQRs.
  void UseState(const PlainOp& op, u32 index);
  // Of an instruction in the current block, or of the next one.
  u32 GetAddress(const PlainOp& op) const;
  // Those of the instructions before it in the current block.
  u32 CountCycles(const PlainOp& op) const;

  const PlainBlock& FindPlainBlock(u32 tag);
  PlainBlock DecodeBlock(u32 tag);
  bool DecodePlainly(u32 address, bool has_fpu, DecodedOp* decoded);
  bool DecodeIntegerOp(UGeckoInstruction inst, OpType type, PlainOp* op);
  static void DecodeFloatOp(UGeckoInstruction inst, PlainOp* op);
  static bool DecodeAccess(UGeckoInstruction inst, PlainOp* op);
  bool DecodeBranch(u32 address, UGeckoInstruction inst, PlainOp* op);
  bool SetFunction(PlainKind kind, UGeckoInstruction inst, PlainOp* op);
  void AddOp(const PlainOp& op) { m_plain_ops[m_num_plain_ops++] = op; }
  void AddRegisterOps(PlainKind kind, u64 registers);
  u32& FindCodeLine(u32 line);
  // If there are instructions of blocks in this line of the cache, forgets all blocks.
  void ForgetCode(u32 address);
  void ForgetBlocks();

  // Adds those from the last time to this address to the innermost call.
  void CountInstructions(u32 end)
  {
    m_record->CountInstructions((end - m_first_uncounted) / sizeof(UGeckoInstruction));
    m_first_uncounted = end;
  }
  void OnMemoryAccess(const Instruction& op, u64* reads, u64* writes);
  bool IsPivotCounter(u32 address, UGeckoInstruction inst) const;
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

  // What is on the stack isn't of interest.
  void NoteLastRead(CallRecord::Word word)
  {
    if (!m_record->IsBelowStackPointer(word))
      m_last_reads[m_num_reads++ % m_last_reads.size()] = word;
  }
  void OnGraphicsData(const u8* data, u32 size);
  bool IsCopyToScreen(const u8* data, u32 size);
  void IgnoreLibraryState();
  void OnFrameEnd();
  bool FindFrameEndFunction();

  Core::System& m_system;
  Interpreter& m_interpreter;
  CommandProcessor::CommandProcessorManager& m_command_processor;
  GPFifo::GPFifoManager& m_gp_fifo;
  PowerPC::PowerPCState& m_ppc_state;
  const PowerPC::BatTable& m_dbat_table;
  std::unique_ptr<CallRecord> m_record;
  // As soon as there's been the end of a frame.
  std::unique_ptr<CommandReader> m_reader;
  std::vector<Instruction> m_instructions;

  // The block that is running.
  const PlainOp* m_block_ops = nullptr;
  u32 m_block_address = 0;
  // The first instruction that CountInstructions() hasn't added yet.
  u32 m_first_uncounted = 0;
  // Where they are is a hash of the tag or of the address.
  std::vector<PlainBlock> m_plain_blocks;
  u32 m_num_plain_blocks = 0;
  std::vector<PlainOp> m_plain_ops;
  u32 m_num_plain_ops = 0;
  std::vector<u32> m_code_lines;
  u32 m_num_code_lines = 0;
  std::vector<Interpreter::Instruction> m_functions;
  // How many pages the record had when these were looked up.
  u32 m_num_record_pages = 0;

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
  bool m_is_done = false;

  std::array<Page, NUM_PAGES> m_pages{};
};
}  // namespace DrawCode
