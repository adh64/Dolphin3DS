// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Keeps the vertices of what a game draws again and again.
//
// Levels and models are in display lists and vertex arrays that hardly ever change, and a picture
// can have twenty thousand of such draws. So when the same run of draws has come up in a second
// frame, its vertices go into memory of their own, each of them only once. From then on the GPU
// takes them from there, as long as the game hasn't written to that part of its RAM
// (MemoryChanges.h). Whether the display list is still the same is what Draws::id is for.

#include "VideoBackends/Software/CTRGPUInternal.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <span>
#include <utility>

#include "Common/Logging/Log.h"
#include "Core/HW/Memmap.h"
#include "Core/HW/MemoryChanges.h"
#include "Core/System.h"

namespace SW::CTRGPU
{
namespace
{
// ---- Memory ----

struct Block
{
  u8* memory = nullptr;
  u32 used = 0;       // bytes
  u32 flushed = 0;    // the GPU can see what is before that
  u32 number = 0;     // another one each time that it starts from the beginning
  u32 num_drawn = 0;  // bytes, in this picture
  // GetSyncCount() and GetPictureCount() of its last use.
  u32 last_sync = 0;
  u32 last_picture = 0;
  bool is_given_up = false;
};
std::array<Block, KeptLimits{}.max_blocks> s_blocks;
u32 s_current_block = 0;
u32 s_last_number = 0;
// This picture has found no room for a run.
bool s_has_run_out = false;
// Textures have needed the memory, so there won't be more of it before this picture.
u32 s_no_blocks_before = 0;

// The GPU is done with everything that it has been told to take from there.
bool IsIdle(const Block& block)
{
  return block.last_sync != GetSyncCount();
}

void OnUse(Block& block)
{
  block.last_sync = GetSyncCount();
  block.last_picture = GetPictureCount();
}

void StartAgain(Block& block)
{
  block.used = block.flushed = block.num_drawn = 0;
  block.number = ++s_last_number;
  block.is_given_up = false;
}

void Free(Block& block)
{
  linearFree(block.memory);
  block = {};
}

// Returns null if there's no room for that many bytes.
Block* FindRoom(u32 size)
{
  // Pictures after which something that isn't drawn any more has to make room.
  constexpr u32 MAX_UNUSED = 30;
  const auto& [block_size, max_blocks, min_left] = g_kept_limits;
  Block& current = s_blocks[s_current_block];
  if (current.memory && !current.is_given_up && current.used + size <= block_size)
    return &current;
  if (size > block_size || s_has_run_out)
    return nullptr;

  const u32 picture = GetPictureCount();
  auto block = std::ranges::find_if(s_blocks, [&](const Block& other) {
    return other.memory && IsIdle(other) &&
           (other.is_given_up || picture - other.last_picture > MAX_UNUSED);
  });
  if (block == s_blocks.end() && picture >= s_no_blocks_before &&
      linearSpaceFree() >= block_size + min_left)
  {
    block = std::ranges::find(s_blocks, nullptr, &Block::memory);
    if (block - s_blocks.begin() < static_cast<s32>(max_blocks))
      block->memory = static_cast<u8*>(linearAlloc(block_size));
    else
      block = s_blocks.end();
  }
  if (block == s_blocks.end() || !block->memory)
  {
    s_has_run_out = true;
    return nullptr;
  }
  StartAgain(*block);
  s_current_block = static_cast<u32>(block - s_blocks.begin());
  return &*block;
}

// ---- Runs ----

constexpr u32 NUM_SETS_LOG2 = 9;
constexpr u32 NUM_WAYS = 4;

struct Run
{
  u32 id = 0;
  // When it was last drawn, in MemoryChanges' frames. If it's kept, its vertices still were right
  // then.
  u32 time = 0;
  VertexConverter::CopySource source;

  bool is_kept = false;
  u8 num_changes = 0;  // of its arrays, unless that was long ago
  u8 num_pages = 0;
  u8 block = 0;
  u32 block_number = 0;
  // When it was kept, or when that may be tried.
  u32 since = 0;
  KeptVertices vertices;
  // Where its vertices are from.
  std::array<MemoryChanges::Pages, 4> pages;
};
std::array<std::array<Run, NUM_WAYS>, 1u << NUM_SETS_LOG2> s_runs;

// The run that FindKept() was last asked about, if that was to be kept or compared.
Run* s_asked = nullptr;
// Keeping a run takes longer than drawing it, so a picture only does it for some of them.
constexpr u32 MAX_NEW_VERTICES = 0x4000;
u32 s_num_new_vertices = 0;

// Not for some frames, and for more of them each time.
void Postpone(Run& run, u32 now)
{
  constexpr u32 PAUSE = 16;
  constexpr u32 MAX_CHANGES = 4;
  constexpr u32 LONG_TIME = 512;
  if (run.is_kept && now - run.since > LONG_TIME)
    run.num_changes = 0;
  run.is_kept = false;
  run.since = now + (PAUSE << run.num_changes);
  run.num_changes = static_cast<u8>(std::min(run.num_changes + 1u, MAX_CHANGES));
}

bool HaveChanged(std::span<const MemoryChanges::Pages> pages, u32 time)
{
  return std::ranges::any_of(pages, [time](const MemoryChanges::Pages& some) {
    return MemoryChanges::HaveChanged(some, time);
  });
}

// Which pages some of the game's memory is in, if that is known.
std::optional<MemoryChanges::Pages> FindPages(const u8* begin, const u8* end)
{
  auto& memory = Core::System::GetInstance().GetMemory();
  const u32 size = static_cast<u32>(end - begin);
  const auto find = [&](const u8* area, u32 area_size,
                        u32 first) -> std::optional<MemoryChanges::Pages> {
    const uintptr_t offset = reinterpret_cast<uintptr_t>(begin) - reinterpret_cast<uintptr_t>(area);
    if (!area || offset >= area_size || size > area_size - offset)
      return std::nullopt;
    return MemoryChanges::GetPages(first + static_cast<u32>(offset), size);
  };
  if (const auto pages = find(memory.GetRAM(), memory.GetRamSizeReal(), 0))
    return pages;
  return find(memory.GetEXRAM(), memory.GetExRamSizeReal(), MemoryChanges::MEM1_SIZE);
}

// Puts together what overlaps, and then what is next to each other, until there's room for all of
// them. Returns how many there are.
u32 MergePages(std::span<MemoryChanges::Pages> pages, u32 max_count)
{
  std::ranges::sort(pages, {}, &MemoryChanges::Pages::first);
  u32 count = static_cast<u32>(pages.size());
  const auto get_gap = [&pages](u32 i) {
    return static_cast<s32>(pages[i + 1].first - (pages[i].first + pages[i].count));
  };
  while (count > 1)
  {
    u32 best = 0;
    for (u32 i = 1; i + 1 < count; ++i)
    {
      if (get_gap(i) < get_gap(best))
        best = i;
    }
    if (count <= max_count && get_gap(best) > 0)
      break;
    const u32 end = std::max(pages[best].first + pages[best].count,
                             pages[best + 1].first + pages[best + 1].count);
    pages[best].count = end - pages[best].first;
    std::shift_left(pages.begin() + best + 1, pages.begin() + count, 1);
    --count;
  }
  return count;
}

// Finds out where a run's vertices are from. Returns false if it can't be kept because of that.
bool FindRunPages(Run& run, const DirectDraw::Draws& draws, const VertexConverter& converter)
{
  VertexConverter::ArrayParts parts;
  std::array<MemoryChanges::Pages, std::tuple_size_v<VertexConverter::ArrayParts>> pages;
  const u32 num_parts = converter.FindArrayParts(draws.begin, draws.end, &parts);
  for (u32 i = 0; i < num_parts; ++i)
  {
    const auto found = FindPages(parts[i].begin, parts[i].end);
    if (!found)
      return false;
    pages[i] = *found;
  }
  run.num_pages = static_cast<u8>(
      MergePages(std::span(pages).first(num_parts), static_cast<u32>(run.pages.size())));
  std::ranges::copy_n(pages.begin(), run.num_pages, run.pages.begin());
  return true;
}

// Copies vertices to `out`, those that are the same only once. Sets which one of them each has
// become. Returns the number of vertices there.
constexpr u32 MAX_VERTICES = 0x2000;
u32 MergeVertices(const ConvertedVertices& in, u8* out, std::span<u16, MAX_VERTICES> numbers)
{
  constexpr u32 NUM_SLOTS_LOG2 = 11;
  constexpr u16 NONE = 0xFFFF;
  static std::array<u16, 1u << NUM_SLOTS_LOG2> s_slots;
  s_slots.fill(NONE);

  u32 count = 0;
  for (u32 i = 0; i < in.num_vertices; ++i)
  {
    const u8* const vertex = in.vertices + i * in.stride;
    u32 hash = 0;
    for (u32 pos = 0; pos < in.stride; pos += sizeof(u32))
    {
      u32 word;
      std::memcpy(&word, vertex + pos, sizeof(word));
      hash = (hash ^ word) * 0x9E3779B1u;
      hash ^= hash >> 15;
    }
    u16& slot = s_slots[hash >> (32 - NUM_SLOTS_LOG2)];
    if (slot == NONE || std::memcmp(out + slot * in.stride, vertex, in.stride) != 0)
    {
      std::memcpy(out + count * in.stride, vertex, in.stride);
      slot = static_cast<u16>(count++);
    }
    numbers[i] = slot;
  }
  return count;
}

bool AreSame(const KeptVertices& kept, const ConvertedVertices& converted)
{
  if (kept.num_indices != converted.num_indices)
    return false;
  for (u32 i = 0; i < kept.num_indices; ++i)
  {
    const u32 number = converted.indices[i] - converted.first_number;
    if (std::memcmp(kept.vertices + kept.indices[i] * converted.stride,
                    converted.vertices + number * converted.stride, converted.stride) != 0)
    {
      return false;
    }
  }
  return true;
}
}  // namespace

KeptState FindKept(u32 id, const VertexConverter::CopySource& source, KeptVertices* vertices)
{
  static MemoryChanges::SpotCheck<64> s_check;

  s_asked = nullptr;
  if (!MemoryChanges::IsReliable())
    return KeptState::Unknown;
  const u32 now = MemoryChanges::GetTime();
  auto& set = s_runs[(id * 0x9E3779B1u) >> (32 - NUM_SETS_LOG2)];
  Run* run = std::ranges::find_if(
      set, [&](const Run& other) { return other.id == id && other.source == source; });
  if (run == set.end())
  {
    // The one that hasn't been drawn for the longest time makes room, but not if it still is.
    constexpr u32 MIN_UNUSED = 8;
    run = std::ranges::max_element(set, {}, [now](const Run& other) { return now - other.time; });
    if (run->id == 0 || now - run->time >= MIN_UNUSED)
      *run = {.id = id, .time = now, .source = source, .since = now + 1};
    return KeptState::Unknown;
  }

  const u32 age = now - std::exchange(run->time, now);
  if (run->is_kept)
  {
    Block& block = s_blocks[run->block];
    if (age > MemoryChanges::MAX_AGE || block.number != run->block_number)
    {
      run->is_kept = false;
      run->since = now;
    }
    else if (HaveChanged(std::span(run->pages).first(run->num_pages), now - age))
    {
      Postpone(*run, now);
    }
    else
    {
      *vertices = run->vertices;
      OnUse(block);
      block.num_drawn += run->vertices.size;
      if (!s_check.IsNext()) [[likely]]
        return KeptState::Kept;
      s_asked = run;
      return KeptState::ToCompare;
    }
  }
  if (static_cast<s32>(now - run->since) < 0 || s_num_new_vertices >= MAX_NEW_VERTICES)
    return KeptState::Unknown;
  s_asked = run;
  return KeptState::ToKeep;
}

void Keep(const DirectDraw::Draws& draws, const VertexConverter& converter,
          const ConvertedVertices& converted)
{
  Run& run = *s_asked;
  const u32 now = MemoryChanges::GetTime();
  s_num_new_vertices += converted.num_vertices;
  // If the game has just written to its arrays, it may do that all the time.
  if (converted.num_vertices > MAX_VERTICES || !FindRunPages(run, draws, converter) ||
      HaveChanged(std::span(run.pages).first(run.num_pages), now - 1))
  {
    Postpone(run, now);
    return;
  }

  constexpr u32 ALIGNMENT = 16;
  const auto align = [](u32 size) { return (size + ALIGNMENT - 1) & ~(ALIGNMENT - 1); };
  const u32 indices_size = align(converted.num_indices * sizeof(u16));
  Block* const block = FindRoom(align(converted.num_vertices * converted.stride) + indices_size);
  if (!block)
  {
    Postpone(run, now);
    return;
  }

  static std::array<u16, MAX_VERTICES> s_numbers;
  u8* const vertices = block->memory + block->used;
  const u32 num_vertices = MergeVertices(converted, vertices, s_numbers);
  const u32 vertices_size = align(num_vertices * converted.stride);
  u16* const indices = reinterpret_cast<u16*>(vertices + vertices_size);
  for (u32 i = 0; i < converted.num_indices; ++i)
    indices[i] = s_numbers[converted.indices[i] - converted.first_number];

  block->used += vertices_size + indices_size;
  OnUse(*block);
  run.is_kept = true;
  run.since = now;
  run.block = static_cast<u8>(block - s_blocks.data());
  run.block_number = block->number;
  run.vertices = {.vertices = vertices,
                  .indices = indices,
                  .num_indices = converted.num_indices,
                  .size = vertices_size + indices_size};
}

void CompareKept(const DirectDraw::Draws& draws, const ConvertedVertices& converted)
{
  Run& run = *s_asked;
  if (AreSame(run.vertices, converted))
    return;
  std::array<MemoryChanges::Pages, 1 + std::tuple_size_v<decltype(run.pages)>> pages;
  std::ranges::copy_n(run.pages.begin(), run.num_pages, pages.begin());
  u32 num_pages = run.num_pages;
  if (const auto commands = FindPages(draws.begin, draws.end))
    pages[num_pages++] = *commands;
  const u32 now = MemoryChanges::GetTime();
  MemoryChanges::OnUnexpectedChange(std::span(pages).first(num_pages), now);
  Postpone(run, now);
}

void OnNotConverted()
{
  Postpone(*s_asked, MemoryChanges::GetTime());
}

void FlushKept()
{
  for (Block& block : s_blocks)
  {
    if (block.flushed != block.used)
      FlushMemory(block.memory + block.flushed, block.used - block.flushed);
    block.flushed = block.used;
  }
}

void OnKeptPictureEnd()
{
  if (s_has_run_out)
  {
    // Much of a block may be from things that aren't drawn any more. Those that still are get into
    // another one, or into the same one after that.
    const auto block = std::ranges::min_element(s_blocks, {}, [](const Block& other) {
      return other.memory && !other.is_given_up ? other.num_drawn : ~0u;
    });
    if (block->num_drawn <= g_kept_limits.block_size / 2 && block->memory && !block->is_given_up)
    {
      block->is_given_up = true;
      block->number = ++s_last_number;
    }
  }
  for (Block& block : s_blocks)
    block.num_drawn = 0;
  s_has_run_out = false;
  s_num_new_vertices = 0;
}

void FreeKeptMemory(bool only_unused)
{
  constexpr u32 MIN_UNUSED = 2;
  constexpr u32 PAUSE = 600;
  const u32 picture = GetPictureCount();
  const auto is_unused = [picture](const Block& block) {
    return block.is_given_up || picture - block.last_picture > MIN_UNUSED;
  };
  u32 num_freed = 0;
  for (Block& block : s_blocks)
  {
    if (block.memory && IsIdle(block) && is_unused(block))
    {
      Free(block);
      ++num_freed;
    }
  }
  if (only_unused)
    return;
  // At least half of them.
  for (Block& block : s_blocks)
  {
    if (num_freed * 2 >= static_cast<u32>(std::ranges::count_if(s_blocks, &Block::memory)))
      break;
    if (block.memory && IsIdle(block))
    {
      Free(block);
      ++num_freed;
    }
  }
  if (num_freed != 0)
    s_no_blocks_before = picture + PAUSE;
}

void ReleaseKept()
{
  for (Block& block : s_blocks)
  {
    if (block.memory)
      Free(block);
  }
  for (auto& set : s_runs)
    set.fill({});
  s_asked = nullptr;
  s_current_block = 0;
  s_has_run_out = false;
  s_no_blocks_before = 0;
  s_num_new_vertices = 0;
}
}  // namespace SW::CTRGPU
