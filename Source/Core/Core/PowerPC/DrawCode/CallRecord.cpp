// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/DrawCode/CallRecord.h"

#include <algorithm>
#include <new>
#include <string>

#include <fmt/format.h>

#include "Common/CommonTypes.h"

namespace DrawCode
{
CallRecord::CallRecord(const MemoryAreas& memory)
{
  const auto set_area = [this](u32 index, Word start, const void* values, u32 size) {
    Area& area = m_areas[index];
    area.start = start;
    area.words = values ? size / 4 : 0;
    area.values = static_cast<const u32*>(values);
    area.pages = std::make_unique<u32*[]>(area.words / PAGE_WORDS + 1);
  };
  set_area(0, 0, memory.mem1, memory.mem1_size);
  set_area(1, MEM2_START, memory.mem2, memory.mem2_size);
  set_area(2, LOCKED_CACHE_START, memory.locked_cache, memory.locked_cache_size);
  set_area(STATE_AREA, STATE_START, m_state_words.data(), sizeof(m_state_words));

  m_paths.reserve(MAX_PATHS);
  m_paths.emplace_back();
  m_path_table.resize(PATH_TABLE_SIZE);
  m_paths_of_calls.reserve(MAX_CALLS);
  m_paths_of_calls.push_back(NO_PATH);
  m_call_sites.reserve(MAX_CALL_SITES);
  m_call_site_table.resize(CALL_SITE_TABLE_SIZE);
  m_uses.reserve(MAX_USES);
  m_use_table.resize(USE_TABLE_SIZE);
  m_rewrites.resize(REWRITE_TABLE_SIZE);
  m_old_writers.reserve(MAX_OLD_WRITERS);
  m_old_writer_table.resize(OLD_WRITER_TABLE_SIZE);
}

std::string CallRecord::DescribeSize() const
{
  size_t writes = 0;
  for (const Thread& thread : m_threads)
    writes = std::max(writes, thread.writes.capacity());
  return fmt::format("{} calls from {} places, {} paths, {} uses, {} pages, {} writes, {} threads",
                     m_paths_of_calls.size(), m_call_sites.size(), m_paths.size(), m_uses.size(),
                     m_num_pages, writes, m_num_threads);
}

u32* CallRecord::GetWriter(Word word)
{
  Area* const area = FindArea(word);
  if (!area)
    return nullptr;
  const u32 offset = word - area->start;
  u32*& page = area->pages[offset / PAGE_WORDS];
  if (!page)
  {
    if (m_num_pages == MAX_PAGES)
    {
      m_failed = true;
      return nullptr;
    }
    if (m_num_pages % PAGES_PER_BLOCK == 0)
    {
      m_page_blocks.emplace_back(new (std::nothrow) u32[PAGES_PER_BLOCK * PAGE_WORDS]{});
      if (!m_page_blocks.back())
      {
        m_page_blocks.pop_back();
        m_failed = true;
        return nullptr;
      }
    }
    page = m_page_blocks.back().get() + m_num_pages % PAGES_PER_BLOCK * PAGE_WORDS;
    ++m_num_pages;
  }
  return page + offset % PAGE_WORDS;
}

// --- Threads ---

u32 CallRecord::AddThread(const Stack& stack)
{
  if (m_num_threads == MAX_THREADS)
  {
    m_failed = true;
    return 0;
  }
  const u32 index = m_num_threads++;
  m_threads[index].calls.reserve(MAX_DEPTH);
  RestartThread(index, stack);
  return index;
}

void CallRecord::RestartThread(u32 index, const Stack& stack)
{
  Thread& thread = m_threads[index];
  thread.stack = stack;
  thread.calls.clear();
  thread.register_writers = {};
  RunningCall call;
  call.path = GetPath(NO_PATH, 0, static_cast<u8>(index));
  call.number = AddNumber(call.path);
  call.stack_pointer = stack.end;
  call.first_write = static_cast<u32>(thread.writes.size());
  thread.calls.push_back(call);
  m_paths[call.path].flags |= IS_OPEN;
  if (m_thread == &thread)
    SelectCall();
}

void CallRecord::SwitchThread(u32 thread)
{
  m_thread = &m_threads[thread];
  SelectCall();
}

// --- Calls ---

void CallRecord::SelectCall()
{
  m_call = &m_thread->calls.back();
  m_path = &m_paths[m_call->path];
  m_number = m_call->number;
  m_caller = m_thread->calls.size() > 1 ? (m_call - 1)->number : 0;
  m_register_writers = m_thread->register_writers.data();
  m_own_stack = m_thread->stack.start / 4;
  m_own_stack_words = std::max(m_call->stack_pointer / 4, m_own_stack) - m_own_stack;
}

u32 CallRecord::AddNumber(u16 path)
{
  if (m_paths_of_calls.size() == MAX_CALLS)
  {
    m_failed = true;
    return MAX_CALLS - 1;
  }
  m_paths_of_calls.push_back(path);
  return static_cast<u32>(m_paths_of_calls.size() - 1);
}

u16 CallRecord::GetPath(u16 parent, u32 function, u8 thread)
{
  u32 slot = (function / 4 + parent * 0x9E3779B1U + thread * 0x1003FU) % PATH_TABLE_SIZE;
  for (;; slot = (slot + 1) % PATH_TABLE_SIZE)
  {
    const u16 index = m_path_table[slot];
    if (index == NO_PATH)
      break;
    const Path& path = m_paths[index];
    if (path.function == function && path.parent == parent && path.thread == thread)
      return index;
  }
  if (m_paths.size() == MAX_PATHS)
  {
    m_failed = true;
    return parent;
  }
  Path path;
  path.function = function;
  path.parent = parent;
  path.depth = parent == NO_PATH ? 0 : m_paths[parent].depth + 1;
  path.thread = thread;
  m_paths.push_back(path);
  m_path_table[slot] = static_cast<u16>(m_paths.size() - 1);
  return m_path_table[slot];
}

void CallRecord::AddCallSite(const CallSite& site)
{
  u32 slot = (site.return_address / 4 + site.path * 0x9E3779B1U) % CALL_SITE_TABLE_SIZE;
  for (; m_call_site_table[slot] != 0; slot = (slot + 1) % CALL_SITE_TABLE_SIZE)
  {
    const CallSite& other = m_call_sites[m_call_site_table[slot] - 1];
    if (other.return_address == site.return_address && other.path == site.path)
      return;
  }
  if (m_call_sites.size() == MAX_CALL_SITES)
    return;
  m_call_sites.push_back(site);
  m_call_site_table[slot] = static_cast<u16>(m_call_sites.size());
}

void CallRecord::Call(const NewCall& new_call)
{
  if (m_thread->calls.size() == MAX_DEPTH)
    return;
  m_call->calls_others = true;
  RunningCall call;
  call.path = GetPath(m_call->path, new_call.function, m_path->thread);
  call.number = AddNumber(call.path);
  call.return_address = new_call.return_address;
  call.stack_pointer = new_call.stack_pointer;
  call.first_write = static_cast<u32>(m_thread->writes.size());
  call.interrupts_on = new_call.interrupts_on;
  m_thread->calls.push_back(call);
  SelectCall();
  ++m_path->calls;
  // Most of the time, it's the same as before.
  if (m_path->return_address != call.return_address && m_is_recording)
  {
    m_path->return_address = call.return_address;
    AddCallSite({.return_address = call.return_address,
                 .path = call.path,
                 .through_pointer = new_call.through_pointer});
  }
}

void CallRecord::Return(bool interrupts_on)
{
  const RunningCall call = *m_call;
  m_path->flags |= call.flags;
  if ((call.flags & (SENDS_COMMANDS | DRAWS)) == SENDS_COMMANDS)
    m_path->flags |= SENDS_WITHOUT_DRAW;
  if (interrupts_on != call.interrupts_on)
    AddSideEffect(SideEffect::Interrupts);

  // seed = seed * a + b
  const std::vector<WordWrite>& writes = m_thread->writes;
  if (call.multiplies && !call.calls_others && writes.size() == call.first_write + 1 &&
      writes.back().word == call.last_update &&
      std::ranges::find(m_random_seeds, call.last_update) == m_random_seeds.end())
  {
    m_random_seeds.push_back(call.last_update);
  }

  RunningCall& caller = m_thread->calls[m_thread->calls.size() - 2];
  caller.flags |= call.flags;
  KeepChanges(call, caller.number);
  m_thread->calls.pop_back();
  SelectCall();
}

// Afterwards, what the call has written counts for its caller.
void CallRecord::KeepChanges(const RunningCall& call, u32 caller)
{
  std::vector<WordWrite>& writes = m_thread->writes;
  u32 end = call.first_write;
  for (u32 i = call.first_write; i < writes.size(); ++i)
  {
    const WordWrite write = writes[i];
    const Area& area = *FindArea(write.word);
    const u32 offset = write.word - area.start;
    u32* const writer = area.pages[offset / PAGE_WORDS] + offset % PAGE_WORDS;
    const u32 number = *writer & NUMBER_MASK;
    // Another thread may have written there since then.
    if (number < call.number)
      continue;
    if (area.values[offset] == write.old_value)
    {
      if (!IsSplit(*writer))
        m_rewrites[GetRewriteIndex(write.word)] = {write.word, number};
      *writer = write.old_writer;
    }
    else if ((write.old_writer & NUMBER_MASK) < caller)
    {
      writes[end++] = write;
    }
    // Otherwise the caller had written there before.
  }
  writes.resize(end);
}

u32 CallRecord::FindCommonCall(u32 number) const
{
  const std::vector<RunningCall>& calls = m_thread->calls;
  size_t i = calls.size() - 1;
  while (i > 0 && calls[i].number > number)
    --i;
  return calls[i].number;
}

void CallRecord::Draw(u32 number)
{
  for (RunningCall& call : m_thread->calls)
  {
    if (call.number == number)
      call.flags |= SENDS_COMMANDS | DRAWS;
  }
}

void CallRecord::ShareCommand(u32 number)
{
  AddUse(number, 0, UseKind::SameCommand, 0);
  // It's as bad if the second part is missing.
  Use use;
  use.from = m_call->path;
  use.to = m_paths_of_calls[number];
  use.kind = UseKind::SameCommand;
  use.reader_pc = m_pc;
  AddUse(use, FindUse(use), true);
}

void CallRecord::AddSideEffect(SideEffect side_effect)
{
  if (m_path->side_effect > SideEffect::Interrupts)
    return;
  m_path->side_effect = side_effect;
  m_path->side_effect_pc = m_pc;
}

// --- Frames ---

void CallRecord::StartFrame()
{
  if (m_is_recording)
    MarkChanges();
  else
    ForgetCalls();
  m_is_recording = true;

  // What the running calls have done so far belongs to the last frame.
  m_frame_start = static_cast<u32>(m_paths_of_calls.size());
  for (u32 i = 0; i < m_num_threads; ++i)
  {
    Thread& thread = m_threads[i];
    thread.writes.clear();
    for (RunningCall& call : thread.calls)
    {
      call.number = AddNumber(call.path);
      call.first_write = 0;
      m_paths[call.path].flags |= call.flags | IS_OPEN;
    }
  }
  SelectCall();
}

// Only the calls that are still running when the first frame begins are of interest.
void CallRecord::ForgetCalls()
{
  m_paths_of_calls.resize(1);
  for (Path& path : m_paths)
  {
    path.instructions = 0;
    path.calls = 0;
    path.side_effect = SideEffect::None;
    path.flags = 0;
  }
  for (Thread& thread : m_threads)
  {
    thread.register_writers = {};
    for (RunningCall& call : thread.calls)
      call.flags = 0;
  }
}

void CallRecord::MarkChanges()
{
  for (const Thread& thread : m_threads)
  {
    for (const WordWrite& write : thread.writes)
    {
      // Only the first write in the frame knows what was there before.
      if ((write.old_writer & NUMBER_MASK) >= m_frame_start)
        continue;
      u32* const writer = FindWriter(write.word);
      if (GetValue(write.word) == write.old_value)
        *writer = write.old_writer;
      else
        *writer |= (write.old_writer & CHANGED) != 0 ? MARKS : CHANGED;
    }
  }
}

// --- What instructions do ---

void CallRecord::Write(Word word, u32 bytes)
{
  u32 no_writer = 0;
  u32* const writer = m_is_recording ? GetWriter(word) : &no_writer;
  if (!writer)
    return;
  if (bytes == ALL_BYTES)
    Write(word, writer);
  else
    WriteBytes(word, writer, bytes);
}

void CallRecord::WriteBytes(Word word, u32* writer, u32 bytes)
{
  if (word == m_call->last_read)
    m_call->last_update = word;
  if (!m_is_recording)
    return;

  const u32 old_writer = *writer;
  const u32 old_number = old_writer & NUMBER_MASK;
  const u32 old_other_bytes = old_writer >> OTHER_BYTES_SHIFT & ALL_BYTES;
  u32 other_bytes = 0;
  if (old_number == m_number)
  {
    other_bytes = old_other_bytes & ~bytes;
    if (other_bytes == 0 && old_other_bytes != 0)
      RemoveOldWriters(word);
  }
  // (Nobody knows who has written the word before the first frame. And what others have left in the
  // call's own part of the stack means nothing.)
  else if (old_writer != 0 && (old_number > m_number || !IsBelowStackPointer(word)))
  {
    other_bytes = ALL_BYTES & ~bytes;
    if (const u32 old_bytes = other_bytes & ~old_other_bytes;
        old_bytes != 0 && !AddOldWriter(word, old_writer, old_bytes))
    {
      // Then it's as if this call needed them.
      UseSplitWord(word, old_writer, other_bytes);
      other_bytes = 0;
    }
  }
  *writer = m_number | other_bytes << OTHER_BYTES_SHIFT | (old_writer & MARKS);
  if (old_number < m_number && !IsOnStack(word))
    AddWrite(word, old_writer);
}

bool CallRecord::AddOldWriter(Word word, u32 writer, u32 bytes)
{
  if (m_old_writers.size() == MAX_OLD_WRITERS)
    return false;
  u16& last = m_old_writer_table[GetOldWriterIndex(word)];
  m_old_writers.push_back({.word = word,
                           .writer = writer,
                           .next_number = m_number,
                           .older = last,
                           .bytes = static_cast<u8>(bytes)});
  last = static_cast<u16>(m_old_writers.size());
  return true;
}

// Most of the time, a call that writes single bytes doesn't stop before the end of a word. So this
// keeps the list short.
void CallRecord::RemoveOldWriters(Word word)
{
  while (!m_old_writers.empty() && m_old_writers.back().word == word &&
         m_old_writers.back().next_number == m_number)
  {
    m_old_writer_table[GetOldWriterIndex(word)] = m_old_writers.back().older;
    m_old_writers.pop_back();
  }
}

// The first time that the call writes there.
void CallRecord::AddWrite(Word word, u32 old_writer)
{
  if (m_thread->writes.size() == MAX_WRITES)
  {
    m_failed = true;
    return;
  }
  m_thread->writes.push_back({word, GetValue(word), old_writer});
}

void CallRecord::UseFormat(u32 index)
{
  const Word word = STATE_START + NUM_GQRS + index;
  const u32* const writer = FindWriter(word);
  if (writer && *writer != 0 && (*writer & NUMBER_MASK) != m_number)
    UseWord(word, *writer, UseKind::VertexFormat);
}

bool CallRecord::UseWord(Word word, u32 writer, UseKind kind)
{
  if (word - m_ignored_start < m_ignored_words)
    return false;
  const u32 number = writer & NUMBER_MASK;
  if (IsOnStack(word))
  {
    // Whose part of the stack is this? Whatever was there before that call began means nothing.
    const std::vector<RunningCall>& calls = m_thread->calls;
    size_t owner = calls.size() - 1;
    while (owner > 0 && calls[owner].stack_pointer / 4 <= word)
      --owner;
    if (number < calls[owner].number && (writer & MOVED) == 0)
      return false;
  }
  if (std::ranges::find(m_random_seeds, word) != m_random_seeds.end())
    return false;

  const Rewrite& rewrite = m_rewrites[GetRewriteIndex(word)];
  const u32 also = rewrite.word == word && rewrite.number > number ? rewrite.number : 0;
  if (kind == UseKind::Memory && (writer & CHANGED_AGAIN) != 0 && number < m_frame_start &&
      also < m_frame_start)
  {
    kind = UseKind::GameState;
  }
  return AddUse(number, also, kind, word);
}

bool CallRecord::UseSplitWord(Word word, u32 writer, u32 bytes)
{
  u32 other_bytes = writer >> OTHER_BYTES_SHIFT & ALL_BYTES;
  bool is_new = (bytes & ~other_bytes) != 0 && IsUse(word, writer) && UseWord(word, writer);
  other_bytes &= bytes;
  for (u32 i = m_old_writer_table[GetOldWriterIndex(word)]; i != 0 && other_bytes != 0;
       i = m_old_writers[i - 1].older)
  {
    const OldWriter& old = m_old_writers[i - 1];
    if (old.word != word || (old.bytes & other_bytes) == 0)
      continue;
    other_bytes &= ~old.bytes;
    // Whether it changes from frame to frame is only known for the whole word.
    const u32 old_writer = (old.writer & ~MARKS) | (writer & MARKS);
    is_new |= IsUse(word, old_writer) && UseWord(word, old_writer);
  }
  return is_new;
}

bool CallRecord::AddUse(u32 writer, u32 also, UseKind kind, Word word)
{
  if (!m_is_recording)
    return false;
  // Most of the time, a call uses more than one thing from another one.
  static_assert(MAX_CALLS <= NUMBER_MASK + 1);
  const u64 key =
      u64{writer} | u64{also} << 20 | u64{m_number} << 40 | u64{static_cast<u8>(kind)} << 60;
  u64& last_use = m_last_uses[(writer ^ also ^ m_number * 7) % LAST_USES_SIZE];
  if (last_use == key)
    return false;
  last_use = key;

  Use use;
  use.from = m_paths_of_calls[writer];
  use.to = m_call->path;
  use.also = m_paths_of_calls[also];
  use.kind = kind;
  use.word = word;
  use.reader_pc = m_pc;
  // Without its callers, the innermost call wouldn't happen.
  const std::vector<RunningCall>& calls = m_thread->calls;
  const Path& from = m_paths[use.from];
  const bool is_same_thread = from.thread == m_path->thread;
  if (is_same_thread && from.depth < calls.size() && calls[from.depth].number == writer)
    return false;
  u16* const slot = FindUse(use);
  if (*slot != 0)
    return false;

  // Which running call was the other one a part of?
  int common_depth = -1;
  if (is_same_thread)
  {
    common_depth = static_cast<int>(calls.size()) - 1;
    while (common_depth >= 0 && calls[common_depth].number > writer)
      --common_depth;
  }
  // The outermost call that has ended since then. Its flags include those of all calls in it.
  const Path* part = &from;
  while (part->depth > common_depth + 1 && (m_paths[part->parent].flags & IS_OPEN) == 0)
    part = &m_paths[part->parent];
  return AddUse(use, slot, (part->flags & SENDS_COMMANDS) != 0);
}

bool CallRecord::AddUse(const Use& use, u16* slot, bool is_important)
{
  if (*slot != 0)
    return false;
  if (m_uses.size() >= (is_important ? MAX_USES : MAX_OTHER_USES))
  {
    m_failed |= is_important;
    return false;
  }
  m_uses.push_back(use);
  *slot = static_cast<u16>(m_uses.size());
  return true;
}

u16* CallRecord::FindUse(const Use& use)
{
  const u64 key = u64{use.from} | u64{use.to} << 16 | u64{use.also} << 32 |
                  u64{static_cast<u8>(use.kind)} << 48;
  u32 slot = static_cast<u32>(key * 0x9E3779B97F4A7C15ULL >> 47) % USE_TABLE_SIZE;
  for (; m_use_table[slot] != 0; slot = (slot + 1) % USE_TABLE_SIZE)
  {
    const Use& other = m_uses[m_use_table[slot] - 1];
    if (other.from == use.from && other.to == use.to && other.also == use.also &&
        other.kind == use.kind)
    {
      break;
    }
  }
  return &m_use_table[slot];
}
}  // namespace DrawCode
