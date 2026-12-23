// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>

#include "Common/CommonTypes.h"

namespace Fifo
{
// Notices when a game changes something in emulated RAM that the video thread has read late, that
// is, after the game was told that the GPU is done with the frame, or after it went on in the
// middle of the frame instead of waiting. The game may have been in the middle of changing it then.
class LateReadCheck
{
public:
  // The video thread reads `size` bytes of emulated RAM. Remembers a few of them.
  void Add(const u8* data, u32 size)
  {
    if (m_count == m_reads.size())
      return;
    // Not always the same part: much of a display list may never change.
    m_random = m_random * 0x9E3779B1u + 0x7F4A7C15u;
    const u32 offset = static_cast<u32>((u64{m_random} * size) >> 32);
    const auto* const word = reinterpret_cast<const volatile u32*>(
        reinterpret_cast<uintptr_t>(data + offset) & ~uintptr_t{3});
    m_reads[m_count++] = {word, *word};
  }

  // Whether some of that is different now.
  bool HasChanged() const
  {
    for (u32 i = 0; i < m_count; ++i)
    {
      if (*m_reads[i].word != m_reads[i].value)
        return true;
    }
    return false;
  }

  void Clear() { m_count = 0; }

private:
  struct Read
  {
    const volatile u32* word;
    u32 value;
  };

  // The first ones in a frame are the ones that the game has the most time to change.
  std::array<Read, 128> m_reads{};
  u32 m_count = 0;
  u32 m_random = 0;
};
}  // namespace Fifo
