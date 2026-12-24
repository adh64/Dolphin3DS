// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/HW/MemoryChanges.h"

#include <algorithm>
#include <array>

#include "Common/Logging/Log.h"

namespace MemoryChanges
{
namespace
{
// A change that nobody has noted yet.
struct Suspicion
{
  std::array<Pages, 8> pages;
  u32 num_pages = 0;
  // Since when it's missing, and when it was found.
  u32 time = 0;
  u32 found_at = 0;
};
Suspicion s_suspicion;
u32 s_num_missed = 0;
constexpr u32 MAX_MISSED = 3;

void CheckSuspicion(u32 now)
{
  constexpr u32 PATIENCE = 2;
  if (s_suspicion.num_pages == 0 || now - s_suspicion.found_at < PATIENCE)
    return;
  const auto pages = std::span(s_suspicion.pages).first(s_suspicion.num_pages);
  s_suspicion.num_pages = 0;
  if (std::ranges::any_of(pages, [](const Pages& p) { return HaveChanged(p, s_suspicion.time); }))
    return;
  ++s_num_missed;
  WARN_LOG_FMT(MEMMAP, "The game has changed something for the GPU without writing it back{}",
               IsReliable() ? "" : ". From now on, nothing is kept that was made from its RAM");
}
}  // namespace

void Reset()
{
  // Its RAM is new, and nobody has kept anything from it.
  s_state.time.store(GetTime() + 2 * MAX_AGE, std::memory_order_relaxed);
  s_suspicion = {};
  s_num_missed = 0;
}

void OnFrame()
{
  // What was written long ago stays at this age, so that it doesn't look new after 256 frames. Each
  // frame takes care of a part of all pages.
  constexpr u32 OLD_AGE = MAX_AGE + 4;
  constexpr u32 NUM_PARTS = 32;
  constexpr u32 PART_SIZE = NUM_PAGES / NUM_PARTS;
  static_assert(NUM_PAGES % NUM_PARTS == 0 && OLD_AGE + NUM_PARTS < 0x100);

  const u32 now = GetTime() + 1;
  s_state.time.store(now, std::memory_order_relaxed);
  const u32 first = now % NUM_PARTS * PART_SIZE;
  for (u32 page = first; page < first + PART_SIZE; ++page)
  {
    std::atomic<u8>& entry = s_state.pages[page];
    u8 written = entry.load(std::memory_order_relaxed);
    // (Another thread may write to it right now, and then that counts.)
    if (static_cast<u8>(now - written) > OLD_AGE)
    {
      entry.compare_exchange_strong(written, static_cast<u8>(now - OLD_AGE),
                                    std::memory_order_relaxed);
    }
  }
  CheckSuspicion(now);
}

void OnUnexpectedChange(std::span<const Pages> pages, u32 time)
{
  if (s_suspicion.num_pages != 0)
    return;
  s_suspicion.num_pages = static_cast<u32>(std::min(pages.size(), s_suspicion.pages.size()));
  std::ranges::copy(pages.first(s_suspicion.num_pages), s_suspicion.pages.begin());
  s_suspicion.time = time;
  s_suspicion.found_at = GetTime();
}

bool IsReliable()
{
  return s_num_missed < MAX_MISSED;
}
}  // namespace MemoryChanges
