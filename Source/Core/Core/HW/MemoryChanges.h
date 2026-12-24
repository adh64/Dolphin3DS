// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Remembers when each part of emulated RAM has last been written to for the GPU, for whoever keeps
// something that was made from it.
//
// The console's GPU can't see what is only in the CPU's data cache. So a game that has changed
// something for the GPU always has the CPU write those cache lines back, or it has written to
// uncached addresses, or in a way that goes around the cache: with the write gather pipe, or as DMA
// from the locked cache, the disc or the sound memory. Each of these notes the time here for the
// pages that it is about.
//
// The time is the number of frames so far. A page only has its lowest byte, so that there is little
// to read. OnFrame() keeps that from going wrong when it starts at 0 again.

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <span>

#include "Common/CommonTypes.h"

namespace MemoryChanges
{
constexpr u32 PAGE_SHIFT = 10;
// MEM1 has room for 32 MiB here, like in the block cache, and MEM2 comes right after that.
constexpr u32 MEM1_SIZE = 0x02000000;
constexpr u32 MEM2_SIZE = 0x04000000;
constexpr u32 SIZE = MEM1_SIZE + MEM2_SIZE;
constexpr u32 NUM_PAGES = SIZE >> PAGE_SHIFT;
// Asking about longer ago than this many frames isn't possible.
constexpr u32 MAX_AGE = 60;

struct State
{
  // (The JIT's code only reads the lowest byte. It's the first one.)
  std::atomic<u32> time;
  alignas(4) std::array<std::atomic<u8>, NUM_PAGES> pages;
};
inline State s_state;

// Where an address is, counted from the start of MEM1, or at least SIZE if it's something else. It
// can be a physical address, or one that is mapped to it as in every game.
inline u32 GetOffset(u32 address)
{
  constexpr u32 MEM2_ADDRESS = 0x10000000;
  const u32 physical = address & 0x3FFFFFFF;
  if (physical < MEM1_SIZE)
    return physical;
  return physical - MEM2_ADDRESS < MEM2_SIZE ? physical - MEM2_ADDRESS + MEM1_SIZE : ~0u;
}

// To be called from any thread, after the new data is there.
inline void OnWritten(u32 address, u32 size)
{
  const u32 offset = GetOffset(address);
  if (size == 0 || offset >= SIZE)
    return;
  const u8 time = static_cast<u8>(s_state.time.load(std::memory_order_relaxed));
  const u32 last = std::min((offset + size - 1) >> PAGE_SHIFT, NUM_PAGES - 1);
  for (u32 page = offset >> PAGE_SHIFT; page <= last; ++page)
    s_state.pages[page].store(time, std::memory_order_relaxed);
}

// ---- For the video thread ----

// Before a game starts.
void Reset();

// After each frame of the game's.
void OnFrame();

inline u32 GetTime()
{
  return s_state.time.load(std::memory_order_relaxed);
}

// Some that follow each other.
struct Pages
{
  u32 first = 0;
  u32 count = 0;
};

// Those that these bytes are in, counted like GetOffset(). They must be in RAM.
constexpr Pages GetPages(u32 offset, u32 size)
{
  const u32 first = offset >> PAGE_SHIFT;
  return {.first = first, .count = size != 0 ? ((offset + size - 1) >> PAGE_SHIFT) + 1 - first : 0};
}

// Whether something may have been written to these pages since then. If it was in the frame of that
// time or the one before, the answer is yes, no matter if it was earlier in there.
inline bool HaveChanged(const Pages& pages, u32 time)
{
  const u32 now = GetTime();
  const u32 age = now - time;
  if (age > MAX_AGE)
    return true;
  if (pages.count == 0)
    return false;

  // Large models have many pages, and all of this is asked for each of their parts in each frame.
  // So this takes four pages at once, each in a byte of a word.
  constexpr u32 EACH = 0x01010101, SIGNS = 0x80808080;
  const u32 last = pages.first + pages.count - 1;
  const auto* const words = reinterpret_cast<const std::atomic<u32>*>(s_state.pages.data());
  const auto* word = words + pages.first / 4;
  const auto* const last_word = words + last / 4;
  // Those before the first page and after the last one don't count.
  u32 ignored = (1u << (8 * (pages.first % 4))) - 1;
  const u32 ignored_at_end = ~(0xFFFFFFFFu >> (8 * (3 - last % 4)));

  const u32 nows = static_cast<u8>(now) * EACH;
  // The other thread may have read the time just before it went on, so what is a frame older
  // counts, too: everything below this.
  const u32 limits = (age + 2) * EACH;
  u32 changed = 0;
  while (true)
  {
    if (word == last_word)
      ignored |= ignored_at_end;
    const u32 written = word->load(std::memory_order_relaxed);
    // now - written for each byte, without borrowing from the next one.
    const u32 ages =
        (((nows | SIGNS) - (written & ~SIGNS)) ^ (~(nows ^ written) & SIGNS)) | ignored;
    // This sets the sign of all that are below the limit. (The one after such a byte can get it,
    // too, but that makes no difference.)
    changed |= (ages - limits) & ~ages;
    if (word == last_word)
      return (changed & SIGNS) != 0;
    ignored = 0;
    ++word;
  }
}

// For whoever has found something else in these pages than at that time, although HaveChanged() has
// said no. The note about it may only come a moment later. If it doesn't, then the game has a way
// to write to its RAM that isn't noticed here.
void OnUnexpectedChange(std::span<const Pages> pages, u32 time);

// Whether that hasn't happened, or hardly ever. If it has, nobody should rely on HaveChanged().
bool IsReliable();

// Whoever keeps something compares it with what is in RAM now and then, so that such a change can't
// go unnoticed forever. This picks about one of PERIOD at random. (Counting isn't enough: a game
// that draws 128 things in each frame would always have the same two of them compared.)
template <u32 PERIOD>
class SpotCheck
{
public:
  bool IsNext()
  {
    if (--m_left != 0) [[likely]]
      return false;
    m_random = m_random * 0x41C64E6D + 0x3039;
    m_left = PERIOD / 2 + 1 + (m_random >> 16) % PERIOD;
    return true;
  }

private:
  u32 m_random = 1;
  u32 m_left = PERIOD;
};
}  // namespace MemoryChanges
