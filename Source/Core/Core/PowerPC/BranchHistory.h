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
#include "Core/PowerPC/Gekko.h"

namespace PPCAnalyst
{
// Where a program went at its branches, and where its functions were called from, the times that it
// ran in the interpreter. That's only good for guesses: the program may change its ways, and
// branches make room for others.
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

  void Clear() { m_sets = {}; }

  // There's other code at these addresses now.
  void Forget(u32 address, u32 length)
  {
    const auto forget_in = [&](Set& set) {
      for (Entry& entry : set)
      {
        if (entry.address - address < length)
          entry = {};
      }
    };
    if (length / sizeof(UGeckoInstruction) >= m_sets.size())
    {
      std::ranges::for_each(m_sets, forget_in);
      return;
    }
    for (u32 offset = 0; offset < length; offset += sizeof(UGeckoInstruction))
      forget_in(m_sets[GetIndex(address + offset)]);
  }

  // Everything it knows about the instructions and functions that is_wanted accepts, by address.
  template <typename Predicate>
  std::vector<Entry> GetEntries(const Predicate& is_wanted) const
  {
    std::vector<Entry> entries;
    for (const Set& set : m_sets)
    {
      std::ranges::copy_if(set, std::back_inserter(entries), [&](const Entry& entry) {
        return entry.count != 0 && is_wanted(entry.address);
      });
    }
    std::ranges::sort(entries, {}, &Entry::address);
    return entries;
  }

  // The instruction at the address has run, and the program went on at next.
  void AddStep(UGeckoInstruction inst, u32 address, u32 next)
  {
    constexpr u32 ALWAYS_TAKEN = BO_DONT_CHECK_CONDITION | BO_DONT_DECREMENT_FLAG;
    if (inst.OPCD == 18)
    {
      if (inst.LK)
        AddCall(next, address);
    }
    else if (inst.OPCD == 16 ||
             (inst.OPCD == 19 && (inst.SUBOP10 == 16 || inst.SUBOP10 == 528)))  // bc, bclr, bcctr
    {
      if ((inst.BO & ALWAYS_TAKEN) != ALWAYS_TAKEN)
        Add(address, next);
    }
  }

  // The branch at the address led to next.
  void Add(u32 address, u32 next)
  {
    Entry& entry = GetEntry(address, next);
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
    const Set& set = m_sets[GetIndex(address)];
    const auto entry = std::ranges::find(set, address, &Entry::address);
    if (entry == set.end())
      return std::nullopt;
    return Guess{entry->next,
                 entry->count >= SURE_COUNT && entry->count > SURE_RATIO * entry->count_elsewhere,
                 u32{entry->count} / std::max<u32>(entry->count_elsewhere, 1)};
  }

private:
  using Set = std::array<Entry, 2>;
  static constexpr std::size_t SETS = 8192;
  static constexpr u16 MAX_COUNT = 1000;
  static constexpr u16 SURE_COUNT = 3;
  static constexpr u32 SURE_RATIO = 5;

  // (Addresses of instructions are multiples of 4.)
  static constexpr u32 GetFunctionKey(u32 function) { return function | 2; }

  static constexpr std::size_t GetIndex(u32 address)
  {
    return ((address >> 2) ^ (address >> 15)) % SETS;
  }

  // The entry of the branch. A new one takes the place of the one in its set that has counted less.
  // The other one loses half of its count each time, so that it doesn't stay forever.
  Entry& GetEntry(u32 address, u32 next)
  {
    Set& set = m_sets[GetIndex(address)];
    const auto entry = std::ranges::find(set, address, &Entry::address);
    if (entry != set.end())
      return *entry;
    if (set[0].count < set[1].count)
      std::swap(set[0], set[1]);
    set[0].count -= set[0].count / 2;
    set[0].count_elsewhere /= 2;
    set[1] = {.address = address, .next = next};
    return set[1];
  }

  std::array<Set, SETS> m_sets{};
};
}  // namespace PPCAnalyst
