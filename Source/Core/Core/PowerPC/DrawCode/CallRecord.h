// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Who uses what: while a game runs for a few frames in the interpreter (see FrameRecorder.h), this
// remembers which function call has written each word of memory last. When another call reads the
// word, it uses something that the first one has left behind. So this knows what would be missing
// if the first call was skipped.
//
// If a call leaves a word as it was before, the word still counts as written by whoever wrote it
// before that. An example is a setting that a function changes and restores.

#pragma once

#include <array>
#include <bit>
#include <memory>
#include <string>
#include <vector>

#include "Common/CommonTypes.h"

namespace DrawCode
{
class CallRecord
{
public:
  // The physical address of a word in memory, divided by 4. Other things that a call can leave
  // behind have made-up addresses.
  using Word = u32;
  static constexpr Word MEM2_START = 0x10000000 / 4;
  static constexpr Word LOCKED_CACHE_START = 0xE0000000 / 4;
  static constexpr Word STATE_START = 0xF0000000 / 4;
  // The GQRs come first, then the registers with the vertex formats.
  static constexpr u32 NUM_GQRS = 8;
  static constexpr u32 NUM_FORMAT_WORDS = 2 + 3 * 8;
  static constexpr u32 NUM_STATE_WORDS = NUM_GQRS + NUM_FORMAT_WORDS;

  // The registers that a function doesn't have to restore, as bits of a mask: GPRs, FPRs (from
  // FIRST_FPR on), CR fields, the counter and the carry.
  static constexpr u32 FIRST_FPR = 13;
  static constexpr u32 FIRST_CR_FIELD = 27;
  static constexpr u32 CTR = 35;
  static constexpr u32 CARRY = 36;
  static constexpr u32 NUM_REGISTERS = 37;
  // In lists of registers, these stand for none: nobody writes the first one, and nobody reads the
  // second one.
  static constexpr u32 READS_NOTHING = NUM_REGISTERS;
  static constexpr u32 WRITES_NOTHING = NUM_REGISTERS + 1;

  // How a call uses another one.
  enum class UseKind : u8
  {
    Memory,
    Register,      // such as the function's result
    VertexFormat,  // it draws with a format that the other call has set
    SameCommand,   // both have sent parts of the same graphics command
    GameState,     // memory from the last frame that changes from frame to frame
  };
  static constexpr u32 NUM_USE_KINDS = 5;

  // What a call does besides writing to memory and sending graphics commands.
  enum class SideEffect : u8
  {
    None,
    Interrupts,      // leaves them switched on or off (this one doesn't concern its callers)
    Hardware,        // writes to a hardware register
    FrameEnd,        // sends the command that makes a frame visible
    GpuSignal,       // makes the GPU say how far it is
    DisplayList,     // the graphics commands go somewhere else than into the FIFO
    SystemRegister,  // changes one that isn't restored
    ThreadSwitch,    // waits for something
  };
  static constexpr u32 NUM_SIDE_EFFECTS = 8;

  enum PathFlags : u8
  {
    SENDS_COMMANDS = 1 << 0,      // graphics commands
    DRAWS = 1 << 1,               // among them is something to draw
    SENDS_WITHOUT_DRAW = 1 << 2,  // at least one of the calls sends commands, but draws nothing
    IS_OPEN = 1 << 3,             // at least one of the calls doesn't end in the same frame
  };

  // The calls of a function that came about in the same way: from the same function, which was
  // called from the same function, and so on. The address is 0 for whatever a thread was in when
  // the recording began.
  struct Path
  {
    u32 function = 0;
    u32 instructions = 0;  // without the functions that this one calls
    u32 calls = 0;
    u32 side_effect_pc = 0;
    u16 parent = 0;
    u8 depth = 0;  // how many functions are above it
    u8 thread = 0;
    u8 flags = 0;
    SideEffect side_effect = SideEffect::None;
  };
  // The first one stands for nothing at all.
  static constexpr u16 NO_PATH = 0;

  struct Use
  {
    u16 from = NO_PATH;  // the call that has written something
    u16 to = NO_PATH;    // the one that uses it
    // Another one that has written the same value again in between.
    u16 also = NO_PATH;
    UseKind kind = UseKind::Memory;
    Word word = 0;      // an example
    u32 reader_pc = 0;  // where it was read
  };

  struct MemoryAreas
  {
    const u8* mem1 = nullptr;
    u32 mem1_size = 0;
    const u8* mem2 = nullptr;
    u32 mem2_size = 0;
    const u8* locked_cache = nullptr;
    u32 locked_cache_size = 0;
  };

  explicit CallRecord(const MemoryAreas& memory);
  CallRecord(const CallRecord&) = delete;
  CallRecord& operator=(const CallRecord&) = delete;

  // About as many bytes as all of this can need.
  static constexpr size_t MAX_MEMORY = 10 * 1024 * 1024;
  // There was too much to remember.
  bool HasFailed() const { return m_failed; }

  // --- Threads ---

  // The physical addresses that a thread's stack is between.
  struct Stack
  {
    u32 start = 0;
    u32 end = 0;
  };
  // Interrupts are threads of their own, so that they don't count as calls of the function that
  // they came in.
  static constexpr u32 MAX_THREADS = 32;
  u32 AddThread(const Stack& stack);
  // The handler of an interrupt starts over, on the stack of the thread that it has interrupted.
  void RestartThread(u32 thread, const Stack& stack);
  void SwitchThread(u32 thread);
  const Stack& GetStack() const { return m_thread->stack; }

  // --- Calls ---

  // `stack_pointer` is a physical address.
  void Call(u32 function, u32 return_address, u32 stack_pointer, bool interrupts_on);
  // Ends the calls that the program has returned from, now that it's at this address.
  void ReturnTo(u32 address, u32 stack_pointer, bool interrupts_on)
  {
    while (m_thread->calls.size() > 1 &&
           (stack_pointer > m_call->stack_pointer ||
            (stack_pointer == m_call->stack_pointer && address == m_call->return_address)))
    {
      Return(interrupts_on);
    }
  }
  // The number of the innermost call.
  u32 GetCall() const { return m_call->number; }
  u16 GetPath() const { return m_call->path; }

  // Before this, only the calls are of interest. It's also for the start of each frame after the
  // first one, and the end of the last one.
  void StartFrame();

  // --- What instructions do ---

  // Before anything else that the instruction does.
  void StartInstruction(u32 pc) { m_pc = pc; }
  u32 GetPC() const { return m_pc; }
  // The innermost call has run this many more.
  void CountInstructions(u32 count) { m_path->instructions += count; }

  // Who has written the words of a page of memory. That's only good for reading: where nobody has
  // written yet, it's always the same page with nothing in it.
  static constexpr u32 PAGE_WORDS = 1024;
  u32* FindWriters(Word first_word)
  {
    Area* const area = FindArea(first_word);
    u32* const page = area ? area->pages[(first_word - area->start) / PAGE_WORDS] : nullptr;
    return page ? page : m_no_writers.data();
  }
  // The same for writing until the first frame begins, or until there are more of these pages.
  // Returns nullptr if there's no room.
  u32* GetWriters(Word first_word)
  {
    return m_is_recording ? GetWriter(first_word) : m_no_writers.data();
  }
  u32 GetNumPages() const { return m_num_pages; }

  void Read(Word word)
  {
    const u32* const writer = FindWriter(word);
    Read(word, writer ? *writer : 0);
  }
  // For those who know the writer already.
  void Read(Word word, u32 writer)
  {
    m_call->last_read = word;
    const u32 number = writer & NUMBER_MASK;
    // (Whatever other calls have left in its part of the stack before it began means nothing.)
    if (number != m_call->number && writer != 0 &&
        (number > m_call->number || !IsBelowStackPointer(word)))
    {
      UseWord(word, writer);
    }
  }
  // Before the word changes.
  void Write(Word word);
  void Write(Word word, u32* writer)
  {
    if (word == m_call->last_read)
      m_call->last_update = word;
    if (!m_is_recording)
      return;
    const u32 old_writer = *writer;
    *writer = m_call->number | (old_writer & MARKS);
    if ((old_writer & NUMBER_MASK) < m_call->number && !IsOnStack(word))
      AddWrite(word, old_writer);
  }

  void ReadRegister(u32 reg)
  {
    const u32 writer = m_thread->register_writers[reg];
    if (writer != 0 && writer != m_call->number)
      AddUse(writer, 0, UseKind::Register, reg);
  }
  void WriteRegister(u32 reg) { m_thread->register_writers[reg] = m_call->number; }
  // The same for several at once.
  using RegisterList = std::array<u8, 3>;
  void ReadRegisters(const RegisterList& registers)
  {
    const std::array<u32, NUM_REGISTERS + 2>& writers = m_thread->register_writers;
    const u32 call = m_call->number;
    const auto read = [&](u32 reg) {
      const u32 writer = writers[reg];
      if (writer != 0 && writer != call)
        AddUse(writer, 0, UseKind::Register, reg);
    };
    read(registers[0]);
    read(registers[1]);
    read(registers[2]);
  }
  void WriteRegisters(const RegisterList& registers)
  {
    std::array<u32, NUM_REGISTERS + 2>& writers = m_thread->register_writers;
    const u32 call = m_call->number;
    writers[registers[0]] = call;
    writers[registers[1]] = call;
    writers[registers[2]] = call;
  }
  // A register that's only moved to the function's own part of the stack or back isn't used yet.
  bool IsBelowStackPointer(Word word) const
  {
    return word >= m_thread->stack.start / 4 && word < m_call->stack_pointer / 4;
  }
  void MoveToStack(u32 reg, u32* writer)
  {
    if (m_is_recording)
      *writer = m_thread->register_writers[reg];
  }
  void MoveFromStack(u32 reg, u32 writer)
  {
    m_thread->register_writers[reg] = writer & NUMBER_MASK;
  }

  void SetStateWord(u32 index, u32 value)
  {
    Write(STATE_START + index);
    m_state_words[index] = value;
  }
  void UseFormat(u32 index);

  // The function might be a generator of random numbers. It doesn't matter much who uses those.
  void NoteMultiplication() { m_call->multiplies = true; }
  void AddSideEffect(SideEffect side_effect);

  // Nobody cares who uses these words.
  void IgnoreWords(Word start, u32 count)
  {
    m_ignored_start = start;
    m_ignored_words = count;
  }

  // The innermost call sends graphics commands.
  void SendCommands() { m_call->flags |= SENDS_COMMANDS; }
  // The innermost one of the running calls that the other one was a part of, or was itself.
  u32 FindCommonCall(u32 number) const;
  // This call and those that it has made have sent something to draw.
  void Draw(u32 number);
  // The innermost call goes on with a command that the other one has begun.
  void ShareCommand(u32 number);

  // --- Results ---

  const std::vector<Path>& GetPaths() const { return m_paths; }
  const std::vector<Use>& GetUses() const { return m_uses; }
  // How much there is, for the log.
  std::string DescribeSize() const;

private:
  // In the numbers of writers: whether the word had another value after a frame than before it,
  // and whether that was so for more than one frame.
  static constexpr u32 CHANGED = 1U << 31;
  static constexpr u32 CHANGED_AGAIN = 1U << 30;
  static constexpr u32 MARKS = CHANGED | CHANGED_AGAIN;
  static constexpr u32 NUMBER_MASK = ~MARKS;

  static constexpr u32 PAGES_PER_BLOCK = 64;
  static constexpr u32 MAX_PAGES = 1024;
  static constexpr u32 MAX_PATHS = 24 * 1024;
  static constexpr u32 PATH_TABLE_SIZE = 64 * 1024;
  static constexpr u32 MAX_CALLS = 512 * 1024;
  static constexpr u32 MAX_WRITES = 128 * 1024;
  static constexpr u32 MAX_USES = 60 * 1024;
  // What functions without graphics commands leave behind is less interesting.
  static constexpr u32 MAX_OTHER_USES = 44 * 1024;
  static constexpr u32 USE_TABLE_SIZE = 128 * 1024;
  static constexpr u32 REWRITE_TABLE_SIZE = 16 * 1024;
  static constexpr u32 LAST_USES_SIZE = 256;
  static constexpr u32 MAX_DEPTH = 200;

  struct RunningCall
  {
    u32 number = 0;
    u32 return_address = 0;
    u32 stack_pointer = 0;
    // The first entry of the thread's writes since it began.
    u32 first_write = 0;
    Word last_read = 0;
    // The last word that it has written right after it had read it.
    Word last_update = 0;
    u16 path = NO_PATH;
    u8 flags = 0;
    bool interrupts_on = false;
    bool multiplies = false;
    bool calls_others = false;
  };

  // The first time that a call writes a word.
  struct WordWrite
  {
    Word word;
    u32 old_value;
    u32 old_writer;
  };

  struct Thread
  {
    Stack stack;
    std::vector<RunningCall> calls;
    std::vector<WordWrite> writes;
    std::array<u32, NUM_REGISTERS + 2> register_writers{};
  };

  struct Area
  {
    Word start = 0;
    u32 words = 0;
    const u32* values = nullptr;
    std::unique_ptr<u32*[]> pages;
  };

  // The last call that has written a word without changing it.
  struct Rewrite
  {
    Word word = 0;
    u32 number = 0;
  };

  Area* FindArea(Word word)
  {
    for (Area& area : m_areas)
    {
      if (word - area.start < area.words)
        return &area;
    }
    return nullptr;
  }
  // Returns nullptr if nobody has written there.
  u32* FindWriter(Word word)
  {
    Area* const area = FindArea(word);
    if (!area)
      return nullptr;
    const u32 offset = word - area->start;
    u32* const page = area->pages[offset / PAGE_WORDS];
    return page ? page + offset % PAGE_WORDS : nullptr;
  }
  // Returns nullptr if there's no such memory, or no room.
  u32* GetWriter(Word word);
  // The same bytes as in memory.
  u32 GetValue(Word word)
  {
    const Area* const area = FindArea(word);
    return area->values[word - area->start];
  }

  bool IsOnStack(Word word) const
  {
    return word >= m_thread->stack.start / 4 && word < m_thread->stack.end / 4;
  }
  static u32 GetRewriteIndex(Word word) { return word * 0x9E3779B1U / (1U << 18); }

  u32 AddNumber(u16 path);
  u16 GetPath(u16 parent, u32 function, u8 thread);
  void SelectCall();
  void Return(bool interrupts_on);
  void KeepChanges(const RunningCall& call, u32 caller);
  void MarkChanges();
  void ForgetCalls();

  void AddWrite(Word word, u32 old_writer);
  void UseWord(Word word, u32 writer, UseKind kind = UseKind::Memory);
  void AddUse(u32 writer, u32 also, UseKind kind, Word word);
  void AddUse(const Use& use, bool is_important);

  std::array<Area, 4> m_areas;
  std::array<u32, NUM_STATE_WORDS> m_state_words{};
  std::vector<std::unique_ptr<u32[]>> m_page_blocks;
  u32 m_num_pages = 0;
  std::array<u32, PAGE_WORDS> m_no_writers{};

  std::vector<Path> m_paths;
  std::vector<u16> m_path_table;
  // By the number of the call.
  std::vector<u16> m_paths_of_calls;
  // The number of the first call in this frame.
  u32 m_frame_start = 0;
  std::array<Thread, MAX_THREADS> m_threads;
  u32 m_num_threads = 0;

  std::vector<Use> m_uses;
  std::vector<u16> m_use_table;
  std::array<u64, LAST_USES_SIZE> m_last_uses{};
  std::vector<Rewrite> m_rewrites;

  Word m_ignored_start = 0;
  u32 m_ignored_words = 0;
  std::vector<Word> m_random_seeds;

  // The current thread and its innermost call.
  Thread* m_thread = nullptr;
  RunningCall* m_call = nullptr;
  Path* m_path = nullptr;
  u32 m_pc = 0;
  bool m_is_recording = false;
  bool m_failed = false;
};
}  // namespace DrawCode
