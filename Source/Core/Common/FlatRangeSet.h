// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <utility>
#include <vector>

namespace Common
{
// Like RangeSet, but for a few ranges, such as those of a JIT block: they're in one piece of memory
// instead of one piece for each. The ranges are sorted, and those that touch become one.
template <typename T>
class FlatRangeSet
{
public:
  using Range = std::pair<T, T>;
  using const_iterator = typename std::vector<Range>::const_iterator;

  void insert(T from, T to)
  {
    if (from >= to)
      return;
    // Those that touch the new one. (It's usually the last.)
    auto end = m_ranges.end();
    while (end != m_ranges.begin() && std::prev(end)->first > to)
      --end;
    auto begin = end;
    while (begin != m_ranges.begin() && std::prev(begin)->second >= from)
      --begin;
    if (begin == end)
    {
      m_ranges.insert(end, {from, to});
      return;
    }
    begin->first = std::min(begin->first, from);
    begin->second = std::max(std::prev(end)->second, to);
    m_ranges.erase(std::next(begin), end);
  }

  void clear() { m_ranges.clear(); }

  bool overlaps(T from, T to) const
  {
    return from < to && std::any_of(m_ranges.begin(), m_ranges.end(), [&](const Range& range) {
             return range.first < to && from < range.second;
           });
  }

  bool contains(T value) const
  {
    return std::any_of(m_ranges.begin(), m_ranges.end(), [&](const Range& range) {
      return range.first <= value && value < range.second;
    });
  }

  bool empty() const { return m_ranges.empty(); }
  const_iterator begin() const { return m_ranges.begin(); }
  const_iterator end() const { return m_ranges.end(); }

  // The size of all ranges together.
  std::size_t GetSize() const
  {
    std::size_t size = 0;
    for (const auto& [from, to] : m_ranges)
      size += static_cast<std::size_t>(to - from);
    return size;
  }

private:
  std::vector<Range> m_ranges;
};
}  // namespace Common
