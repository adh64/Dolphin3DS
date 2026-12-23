// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/LazyMemoryRegionBitSet.h"

#include <algorithm>
#include <cstring>

#include "Common/Align.h"
#include "Common/MsgHandler.h"

namespace Common
{
LazyMemoryRegionBitSet::LazyMemoryRegionBitSet(size_t bits) : m_bits(bits), m_valid(Create(bits))
{
}

bool LazyMemoryRegionBitSet::Create(size_t bits)
{
#ifdef __3DS__
  // Anything over 1 MiB of bits goes sparse; smaller sets (the block cache's valid_block, whose
  // raw memory the JITs read) stay one flat allocation.
  if (Common::AlignUp(bits, 32) / 8 > 1024 * 1024)
  {
    m_chunk_count = Common::DivideRoundingUp(bits, SPARSE_CHUNK_BITS);
    m_chunks = std::make_unique<std::unique_ptr<u32[]>[]>(m_chunk_count);
    return true;
  }
#endif
  m_pointer = reinterpret_cast<u32*>(m_region.Create(Common::AlignUp(bits, 32) / 8));
  if (!m_pointer)
  {
    PanicAlertFmt("LazyMemoryRegionBitSet failed to create backing region");
    return false;
  }

  return true;
}

void LazyMemoryRegionBitSet::Clear()
{
#ifdef __3DS__
  if (m_chunks)
  {
    for (size_t i = 0; i < m_chunk_count; ++i)
      m_chunks[i].reset();
    return;
  }
  if (!m_pointer)
    return;
#endif
  m_region.Clear();
}

#ifdef __3DS__
u32* LazyMemoryRegionBitSet::SparseChunk(size_t bit, bool create)
{
  std::unique_ptr<u32[]>& chunk = m_chunks[bit / SPARSE_CHUNK_BITS];
  if (!chunk && create)
    chunk = std::make_unique<u32[]>(SPARSE_CHUNK_BITS / 32);  // value-initialised: all zero
  return chunk.get();
}

void LazyMemoryRegionBitSet::SparseSetRange(size_t bits_start, size_t bits_end, bool value)
{
  size_t bit = bits_start;
  while (bit < bits_end)
  {
    const size_t chunk_end = std::min(Common::AlignDown(bit, SPARSE_CHUNK_BITS) + SPARSE_CHUNK_BITS,
                                      bits_end);
    u32* const chunk = SparseChunk(bit, value);
    if (chunk)
    {
      for (; bit < chunk_end; ++bit)
      {
        const u32 mask = 1U << (bit % 32);
        u32& word = chunk[(bit % SPARSE_CHUNK_BITS) / 32];
        word = value ? (word | mask) : (word & ~mask);
      }
    }
    bit = chunk_end;
  }
}
#endif

void LazyMemoryRegionBitSet::CheckBitIndicesWriteable(size_t bits_start, size_t bits_end)
{
  CheckBitIndexReadable(bits_end - 1);
  const size_t start_byte = Common::AlignDown(bits_start, 32) / 8;
  const size_t end_byte = Common::AlignUp(bits_end, 32) / 8;
  m_region.EnsureMemoryPagesWritable(start_byte, end_byte - start_byte);
}

void LazyMemoryRegionBitSet::SetBits(size_t bits_start, size_t bits_end)
{
  if (bits_start >= bits_end)
    return;
#ifdef __3DS__
  if (m_chunks)
  {
    CheckBitIndexReadable(bits_end - 1);
    SparseSetRange(bits_start, bits_end, true);
    return;
  }
#endif

  CheckBitIndicesWriteable(bits_start, bits_end);

  const u32 extra_first_word = 0xFFFFFFFF << bits_start % 32;
  const u32 extra_last_word = ~(0xFFFFFFFF << bits_end % 32);

  if (bits_start / 32 == bits_end / 32)
  {
    m_pointer[bits_start / 32] |= extra_first_word & extra_last_word;
    return;
  }

  if (bits_start % 32 != 0)
    m_pointer[bits_start / 32] |= extra_first_word;

  const size_t start_index = Common::DivideRoundingUp(bits_start, 32);
  const size_t end_index = bits_end / 32;
  std::memset(m_pointer + start_index, 0xFF, (end_index - start_index) * 4);

  if (bits_end % 32 != 0)
    m_pointer[bits_end / 32] |= extra_last_word;
}

void LazyMemoryRegionBitSet::ClearBits(size_t bits_start, size_t bits_end)
{
  if (bits_start >= bits_end)
    return;
#ifdef __3DS__
  if (m_chunks)
  {
    CheckBitIndexReadable(bits_end - 1);
    SparseSetRange(bits_start, bits_end, false);
    return;
  }
#endif

  CheckBitIndicesWriteable(bits_start, bits_end);

  const u32 extra_first_word = ~(0xFFFFFFFF << bits_start % 32);
  const u32 extra_last_word = 0xFFFFFFFF << bits_end % 32;

  if (bits_start / 32 == bits_end / 32)
  {
    m_pointer[bits_start / 32] &= extra_first_word | extra_last_word;
    return;
  }

  if (bits_start % 32 != 0)
    m_pointer[bits_start / 32] &= extra_first_word;

  const size_t start_index = Common::DivideRoundingUp(bits_start, 32);
  const size_t end_index = bits_end / 32;
  std::memset(m_pointer + start_index, 0x00, (end_index - start_index) * sizeof(u32));

  if (bits_end % 32 != 0)
    m_pointer[bits_end / 32] &= extra_last_word;
}

}  // namespace Common
