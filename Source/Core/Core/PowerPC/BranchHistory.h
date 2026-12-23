// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>
#include <optional>
#include <utility>
#include <vector>

#include "Common/CommonTypes.h"

namespace PPCAnalyst
{
// Where a program went at its branches, and where its functions were called from, the times it was
// watched. That's only good for guesses: the program may change its ways, and branches make room
// for others.
class BranchHistory
{
public:
  struct Guess
  {
    u32 next;      // where the branch mostly leads
    bool is_sure;  // whether it hardly ever leads elsewhere
    u32 in_a_row;  // about how often it leads there before it leads elsewhere once
  };

  struct Entry
  {
    u32 address = 1;  // (no instruction is there)
    u32 next = 0;
    u16 count = 0;
    u16 count_elsewhere = 0;
  };

  void Clear() { m_entries = {}; }

  // Everything it knows, by address.
  std::vector<Entry> GetEntries() const
  {
    std::vector<Entry> entries;
    std::ranges::copy_if(m_entries, std::back_inserter(entries),
                         [](const Entry& entry) { return entry.count != 0; });
    std::ranges::sort(entries, {}, &Entry::address);
    return entries;
  }

  // The branch at the address led to next.
  void Add(u32 address, u32 next)
  {
    Entry& entry = m_entries[GetIndex(address)];
    if (entry.address != address)
      entry = {.address = address, .next = next};
    if (entry.next == next)
      ++entry.count;
    else
      ++entry.count_elsewhere;
    if (entry.count_elsewhere > entry.count)
    {
      entry.next = next;
      std::swap(entry.count, entry.count_elsewhere);
    }
    if (entry.count == MAX_COUNT)
    {
      entry.count /= 2;
      entry.count_elsewhere /= 2;
    }
  }

  // The instruction at caller called the function.
  void AddCall(u32 function, u32 caller) { Add(GetFunctionKey(function), caller); }

  // Whether nearly all calls of the function come from there.
  bool IsUsualCaller(u32 function, u32 caller) const
  {
    const std::optional<Guess> guess = Find(GetFunctionKey(function));
    return guess && guess->is_sure && guess->next == caller;
  }

  std::optional<Guess> Find(u32 address) const
  {
    const Entry& entry = m_entries[GetIndex(address)];
    if (entry.address != address)
      return std::nullopt;
    return Guess{entry.next,
                 entry.count >= SURE_COUNT && entry.count > SURE_RATIO * entry.count_elsewhere,
                 u32{entry.count} / std::max<u32>(entry.count_elsewhere, 1)};
  }

private:
  static constexpr std::size_t SIZE = 4096;
  static constexpr u16 MAX_COUNT = 1000;
  static constexpr u16 SURE_COUNT = 3;
  static constexpr u32 SURE_RATIO = 5;

  // (Addresses of instructions are multiples of 4.)
  static constexpr u32 GetFunctionKey(u32 function) { return function | 2; }

  static constexpr std::size_t GetIndex(u32 address)
  {
    return ((address >> 2) ^ (address >> 14)) % SIZE;
  }

  std::array<Entry, SIZE> m_entries{};
};
}  // namespace PPCAnalyst
