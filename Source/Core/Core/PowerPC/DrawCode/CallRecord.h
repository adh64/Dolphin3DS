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

#include <algorithm>
#include <array>
#include <bit>
#include <memory>
#include <span>
#include <string>
#include <utility>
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

  // How a call uses another one.
  enum class UseKind : u8
  {
    Memory,        // that it has written in the same frame
    Result,        // in a register or a local variable
    VertexFormat,  // it draws with a format that the other call has set
    SameCommand,   // both have sent parts of the same graphics command
    GameState,     // memory from the last frame that changes from frame to frame
    LastFrame,     // other memory from the last frame
    OlderFrame,    // memory from one before that
  };
  static constexpr u32 NUM_USE_KINDS = 7;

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
    // Of the last call.
    u32 return_address = 0;
    u16 parent = 0;
    u8 depth = 0;  // how many functions are above it
    u8 thread = 0;
    u8 flags = 0;
    SideEffect side_effect = SideEffect::None;
    // Bit n is set if there was a call in frame n.
    u8 frames = 0;
    // The same for calls that have drawn something.
    u8 drawn_frames = 0;
  };
  // The first one stands for nothing at all.
  static constexpr u16 NO_PATH = 0;

  // One of the instructions that these calls came from.
  struct CallSite
  {
    u32 return_address = 0;
    u16 path = NO_PATH;
    // It can call other functions as well.
    bool through_pointer = false;
  };

  struct Use
  {
    u16 from = NO_PATH;  // the call that has written something
    u16 to = NO_PATH;    // the one that uses it
    // Another one that has written the same value again in between.
    u16 also = NO_PATH;
    UseKind kind = UseKind::Memory;
    // It's the address of something in memory. Old ones may not be right any more.
    bool is_address = false;
    Word word = 0;      // an example
    u32 reader_pc = 0;  // where it was read
  };

  // Everything that is known about the recorded frames.
  struct Recording
  {
    std::span<const Path> paths;
    std::span<const Use> uses;
    // Only those in these frames.
    std::span<const CallSite> call_sites;
    u32 num_frames = 0;
    // There was no room for some of the uses or call sites.
    bool is_incomplete = false;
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
  // The handler of an interrupt uses the stack of the thread that it has interrupted. Then this
  // needs the physical address that the stack pointer had.
  u32 AddThread(const Stack& stack, u32 interrupted_stack_pointer = 0);
  // If it starts over.
  void RestartThread(u32 thread, const Stack& stack, u32 interrupted_stack_pointer = 0);
  void SwitchThread(u32 thread);
  const Stack& GetStack() const { return m_thread->stack; }

  // --- Calls ---

  struct NewCall
  {
    u32 function = 0;
    u32 return_address = 0;
    u32 stack_pointer = 0;  // a physical address
    bool through_pointer = false;
    bool interrupts_on = false;
  };
  void Call(const NewCall& call);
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
  u32 GetCall() const { return m_number; }
  u16 GetPath() const { return m_call->path; }

  // Before this, only the calls are of interest. It's also for the start of each frame after the
  // first one, and the end of the last one.
  static constexpr u32 MAX_FRAMES = 3;
  void StartFrame();

  // --- What instructions do ---

  // Before anything else that the instruction does.
  void StartInstruction(u32 pc) { m_pc = pc; }
  u32 GetPC() const { return m_pc; }
  // The innermost call has run this many more.
  void CountInstructions(u32 count) { m_path->instructions += count; }

  // Bit n stands for the byte n of a word. This returns which bytes of the word at word_address
  // are among those from the other address on.
  static constexpr u32 ALL_BYTES = 0xF;
  static constexpr u32 GetBytes(u32 word_address, u32 address, u32 size)
  {
    const u32 first = std::max(address, word_address) - word_address;
    const u32 end = std::min<u32>(address + size - word_address, sizeof(u32));
    return ALL_BYTES >> (sizeof(u32) - end) & ALL_BYTES << first;
  }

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
  // Who has written one of the GQRs.
  u32 GetStateWriter(u32 index) const
  {
    const u32* const page = m_areas[STATE_AREA].pages[0];
    return page ? page[index] : 0;
  }

  void Read(Word word, u32 bytes = ALL_BYTES)
  {
    const u32* const writer = FindWriter(word);
    if (writer && IsSplit(*writer))
      UseSplitWord(word, *writer, bytes);
    else if (writer && IsUse(word, *writer))
      UseWord(word, *writer);
    NoteRead(word);
  }
  // Whether it matters who has written something that the innermost call reads. If that's its
  // caller, it doesn't: without that one, this call wouldn't happen either.
  bool IsUse(Word word, u32 writer) const
  {
    const u32 number = writer & NUMBER_MASK;
    // (Whatever other calls have left in its part of the stack before it began means nothing.)
    return number != m_number && number != m_caller && writer != 0 &&
           (number > m_number || (writer & MOVED) != 0 || !IsBelowStackPointer(word));
  }
  // Returns whether nobody knew yet that this function uses something of the other one.
  bool UseWord(Word word, u32 writer, UseKind kind = UseKind::Memory);
  // Some of the bytes are from another call than the rest.
  static bool IsSplit(u32 writer) { return (writer & OTHER_BYTES) != 0; }
  bool UseSplitWord(Word word, u32 writer, u32 bytes);
  // The last word that the instruction reads.
  void NoteRead(Word word) { m_call->last_read = word; }
  // Before the word changes.
  void Write(Word word, u32 bytes = ALL_BYTES);
  void WriteBytes(Word word, u32* writer, u32 bytes);
  void Write(Word word, u32* writer)
  {
    if (word == m_call->last_read)
      m_call->last_update = word;
    if (!m_is_recording)
      return;
    const u32 old_writer = *writer;
    *writer = m_number | (old_writer & MARKS);
    if ((old_writer & NUMBER_MASK) < m_number && !IsOnStack(word))
      AddWrite(word, old_writer);
  }

  // The same for registers. ReadRegister() isn't needed if this isn't a use.
  bool IsUse(u32 reg) const
  {
    const u32 writer = m_register_writers[reg];
    return writer != 0 && writer != m_number && writer != m_caller;
  }
  bool ReadRegister(u32 reg)
  {
    return IsUse(reg) && AddUse({.number = m_register_writers[reg], .kind = UseKind::Result}, reg);
  }
  void WriteRegister(u32 reg) { m_register_writers[reg] = m_number; }
  // A register that's only moved to the function's own part of the stack or back isn't used yet.
  bool IsBelowStackPointer(Word word) const { return word - m_own_stack < m_own_stack_words; }
  void MoveToStack(u32 reg, u32* writer)
  {
    if (m_is_recording)
      *writer = m_register_writers[reg] | MOVED;
  }
  void MoveFromStack(u32 reg, u32 writer) { m_register_writers[reg] = writer & NUMBER_MASK; }

  void SetStateWord(u32 index, u32 value)
  {
    Write(STATE_START + index);
    m_state_words[index] = value;
  }
  void UseFormat(u32 index);

  // Copies a word along with others, so it may mean nothing. The innermost call only uses it if
  // someone reads the copy.
  void CopyDoubtfulWord(Word from, Word to);

  // The function might be a generator of random numbers. It doesn't matter much who uses those.
  void NoteMultiplication() { m_call->multiplies = true; }
  void AddSideEffect(SideEffect side_effect);

  // Nobody cares who uses these words.
  void IgnoreWords(Word start, u32 count)
  {
    m_ignored_start = start;
    m_ignored_words = count;
  }
  // The same for a single one. There can be some of them.
  void IgnoreWord(Word word)
  {
    if (!IsIgnored(word))
      m_other_ignored_words.push_back(word);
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
  Recording GetRecording(u32 num_frames) const
  {
    return {.paths = m_paths,
            .uses = m_uses,
            .call_sites = m_call_sites,
            .num_frames = num_frames,
            .is_incomplete = m_is_incomplete};
  }
  // Of the last use, if the instruction wasn't known when it was added.
  void SetLastReader(u32 pc) { m_uses.back().reader_pc = pc; }
  // How much there is, for the log.
  std::string DescribeSize() const;

private:
  // In the numbers of writers: whether the word had another value after a frame than before it,
  // and whether that was so for more than one frame.
  static constexpr u32 CHANGED = 1U << 31;
  static constexpr u32 CHANGED_AGAIN = 1U << 30;
  static constexpr u32 MARKS = CHANGED | CHANGED_AGAIN;
  // On the stack: someone has moved a register there that this call had written.
  static constexpr u32 MOVED = 1U << 29;
  // The bytes that this call hasn't written. For those, m_old_writers knows more.
  static constexpr u32 OTHER_BYTES_SHIFT = 24;
  static constexpr u32 OTHER_BYTES = ALL_BYTES << OTHER_BYTES_SHIFT;
  // The last frame in which another call has written the same value again: its number + 1, or 0.
  static constexpr u32 REWRITTEN_SHIFT = 20;
  static constexpr u32 REWRITTEN_MASK = 3U << REWRITTEN_SHIFT;
  static_assert(MAX_FRAMES <= REWRITTEN_MASK >> REWRITTEN_SHIFT);
  static constexpr u32 NUMBER_MASK = (1U << 20) - 1;

  static constexpr u32 PAGES_PER_BLOCK = 64;
  static constexpr u32 MAX_PAGES = 1024;
  static constexpr u32 MAX_PATHS = 24 * 1024;
  static constexpr u32 PATH_TABLE_SIZE = 64 * 1024;
  static constexpr u32 MAX_CALLS = 512 * 1024;
  static constexpr u32 MAX_CALL_SITES = 32 * 1024;
  static constexpr u32 CALL_SITE_TABLE_SIZE = 64 * 1024;
  static constexpr u32 MAX_WRITES = 128 * 1024;
  static constexpr u32 MAX_USES = 60 * 1024;
  // What functions without graphics commands leave behind is less interesting.
  static constexpr u32 MAX_OTHER_USES = 44 * 1024;
  static constexpr u32 USE_TABLE_SIZE = 128 * 1024;
  static constexpr u32 REWRITE_TABLE_SIZE = 16 * 1024;
  static constexpr u32 COPY_TABLE_SIZE = 4 * 1024;
  static constexpr u32 MAX_OLD_WRITERS = 8 * 1024;
  static constexpr u32 OLD_WRITER_TABLE_SIZE = 4 * 1024;
  static constexpr u32 LAST_USES_SIZE = 256;
  static constexpr u32 MAX_CHANGES = 32 * 1024;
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

  // A word that had another value at the end of a frame than before.
  struct Change
  {
    Word word;
    u32 old_value;
  };

  struct Thread
  {
    Stack stack;
    // What is below this on the stack means nothing if it's older than the first call.
    Word rubbish_end = 0;
    std::vector<RunningCall> calls;
    std::vector<WordWrite> writes;
    std::array<u32, NUM_REGISTERS> register_writers{};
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

  // See CopyDoubtfulWord().
  struct DoubtfulCopy
  {
    Word word = 0;
    u32 number = 0;  // of the call that has copied it
    // How that call would use the original.
    Use use;
    bool is_about_drawing = false;
  };

  // The one that had written a word before another call wrote a part of it.
  struct OldWriter
  {
    Word word = 0;
    u32 writer = 0;
    // The other one.
    u32 next_number = 0;
    // The one before that whose word has the same place in the table.
    u16 older = 0;
    // Those that are left.
    u8 bytes = 0;
  };

  const Area* FindArea(Word word) const
  {
    for (const Area& area : m_areas)
    {
      if (word - area.start < area.words)
        return &area;
    }
    return nullptr;
  }
  Area* FindArea(Word word) { return const_cast<Area*>(std::as_const(*this).FindArea(word)); }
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
  u32 GetValue(Word word) const
  {
    const Area* const area = FindArea(word);
    return area->values[word - area->start];
  }

  bool IsOnStack(Word word) const
  {
    return word >= m_thread->stack.start / 4 && word < m_thread->stack.end / 4;
  }
  bool IsIgnored(Word word) const
  {
    return word - m_ignored_start < m_ignored_words ||
           std::ranges::find(m_other_ignored_words, word) != m_other_ignored_words.end();
  }
  static u32 GetRewriteIndex(Word word) { return word * 0x9E3779B1U / (1U << 18); }
  static u32 GetCopyIndex(Word word) { return word * 0x9E3779B1U / (1U << 20); }
  static u32 GetOldWriterIndex(Word word) { return word % OLD_WRITER_TABLE_SIZE; }

  u32 AddNumber(u16 path);
  u16 GetPath(u16 parent, u32 function, u8 thread);
  void AddCallSite(const CallSite& site);
  void SelectCall();
  void Return(bool interrupts_on);
  void KeepChanges(const RunningCall& call, u32 caller);
  void MarkChanges();
  // Someone has written the same value again in this frame.
  static u32 GetRewrittenMark(u32 frame) { return (frame % MAX_FRAMES + 1) << REWRITTEN_SHIFT; }
  u32 MarkAsRewritten(u32 writer) const
  {
    // (If nobody knows who has written it before, it stays like that.)
    return (writer & NUMBER_MASK) != 0 ? (writer & ~REWRITTEN_MASK) | GetRewrittenMark(m_frame) :
                                         writer;
  }
  // Whether the word has changed back to what it was before the last frame.
  bool HasTakenTurns(Word word, u32 value) const;
  void ForgetCalls();

  void AddWrite(Word word, u32 old_writer);
  // Returns false if there's no room.
  bool AddOldWriter(Word word, u32 writer, u32 bytes);
  // The innermost call has written all of the word now.
  void RemoveOldWriters(Word word);
  // Where something comes from that the innermost call reads.
  struct Source
  {
    u32 number = 0;  // of the call that has written it
    u32 also = 0;    // of the other one, see Use
    UseKind kind = UseKind::Memory;
    bool is_address = false;
  };
  // Returns false if the word means nothing to anyone.
  bool FindSource(Word word, u32 writer, UseKind kind, Source* source) const;
  UseKind GetMemoryKind(u32 writer, u32 last_number) const;
  // Returns false if the innermost call wouldn't happen without the other one.
  bool MakeUse(const Source& source, Word word, Use* use) const;
  // Whether the call from which something is used has sent graphics commands, or whatever it was a
  // part of.
  bool IsAboutDrawing(const Source& source, const Use& use) const;

  // These return whether it's a new one.
  bool AddUse(const Source& source, Word word);
  bool AddUse(const Use& use, u16* slot, bool is_important);
  // Where it is in m_use_table, or where it would be.
  u16* FindUse(const Use& use);

  // The current thread and its innermost call.
  Thread* m_thread = nullptr;
  RunningCall* m_call = nullptr;
  Path* m_path = nullptr;
  // What nearly every instruction needs of them: the numbers of the call and of its caller, who
  // has written the registers, and the call's own part of the stack, with everything below it.
  u32 m_number = 0;
  u32 m_caller = 0;
  u32* m_register_writers = nullptr;
  Word m_own_stack = 0;
  u32 m_own_stack_words = 0;
  u32 m_pc = 0;
  bool m_is_recording = false;
  bool m_failed = false;
  bool m_is_incomplete = false;

  static constexpr u32 STATE_AREA = 3;
  std::array<Area, 4> m_areas;
  std::array<u32, NUM_STATE_WORDS> m_state_words{};
  std::vector<std::unique_ptr<u32[]>> m_page_blocks;
  u32 m_num_pages = 0;

  std::vector<Path> m_paths;
  std::vector<u16> m_path_table;
  // By the number of the call.
  std::vector<u16> m_paths_of_calls;
  // The number of the first call in this frame, and in the one before.
  u32 m_frame_start = 0;
  u32 m_last_frame_start = 0;
  u32 m_frame = 0;
  // Those of the last frame, sorted by the word.
  std::vector<Change> m_changes;
  std::array<Thread, MAX_THREADS> m_threads;
  u32 m_num_threads = 0;

  std::vector<CallSite> m_call_sites;
  std::vector<u16> m_call_site_table;

  std::vector<Use> m_uses;
  std::vector<u16> m_use_table;
  std::array<u64, LAST_USES_SIZE> m_last_uses{};
  std::vector<Rewrite> m_rewrites;
  std::vector<DoubtfulCopy> m_doubtful_copies;
  // In the order in which they were added.
  std::vector<OldWriter> m_old_writers;
  // The last one for each word: its index + 1, or 0.
  std::vector<u16> m_old_writer_table;

  Word m_ignored_start = 0;
  u32 m_ignored_words = 0;
  std::vector<Word> m_other_ignored_words;

  std::array<u32, PAGE_WORDS> m_no_writers{};
};
}  // namespace DrawCode
