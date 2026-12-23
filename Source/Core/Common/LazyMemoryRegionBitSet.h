// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#ifdef __3DS__
#include <memory>
#endif

#include "Common/Assert.h"
#include "Common/MemArena.h"

namespace Common
{
// A bit set backed by a LazyMemoryRegion.
class LazyMemoryRegionBitSet final
{
public:
  // Allocates backing memory and creates a bit set.
  // Allocating backing memory may fail; use IsValid to check for success.
  LazyMemoryRegionBitSet(size_t bits);

  bool IsValid() const { return m_valid; }

  void Clear();

  bool TestBit(size_t bit) const
  {
    CheckBitIndexReadable(bit);
#ifdef __3DS__
    if (m_chunks)
    {
      const u32* chunk = m_chunks[bit / SPARSE_CHUNK_BITS].get();
      return chunk && (chunk[(bit % SPARSE_CHUNK_BITS) / 32] & (1U << (bit % 32))) != 0;
    }
#endif
    return (m_pointer[bit / 32] & (1 << (bit % 32))) != 0;
  }

  void SetBit(size_t bit)
  {
    CheckBitIndexWriteable(bit);
#ifdef __3DS__
    if (m_chunks)
    {
      SparseChunk(bit, true)[(bit % SPARSE_CHUNK_BITS) / 32] |= 1U << (bit % 32);
      return;
    }
#endif
    m_region.EnsureMemoryPageWritable(bit / 8);
    m_pointer[bit / 32] |= (1 << (bit % 32));
  }

  void ClearBit(size_t bit)
  {
    CheckBitIndexWriteable(bit);
#ifdef __3DS__
    if (m_chunks)
    {
      if (u32* chunk = SparseChunk(bit, false))
        chunk[(bit % SPARSE_CHUNK_BITS) / 32] &= ~(1U << (bit % 32));
      return;
    }
#endif
    m_region.EnsureMemoryPageWritable(bit / 8);
    m_pointer[bit / 32] &= ~(1 << (bit % 32));
  }

  void SetBits(size_t bits_start, size_t bits_end);

  void ClearBits(size_t bits_start, size_t bits_end);

  // nullptr for a sparse bit set (3DS only), which isn't one flat array.
  const u32* GetRawMemory() const { return m_pointer; }

private:
  LazyMemoryRegion m_region;
  u32* m_pointer = nullptr;
#ifdef __3DS__
  // Horizon can't commit memory lazily, so a bit set too big to allocate outright (the JITs'
  // 2^30-bit per-instruction sets would need 128 MiB each) keeps its bits in 4 KiB chunks that
  // are allocated on first write. Unwritten chunks read as zero. (Declared before m_valid: the
  // constructor fills these in while initialising m_valid.)
  static constexpr size_t SPARSE_CHUNK_BITS = 4096 * 8;
  std::unique_ptr<std::unique_ptr<u32[]>[]> m_chunks;
  size_t m_chunk_count = 0;
#endif
  size_t m_bits;
  bool m_valid;

#ifdef __3DS__

  u32* SparseChunk(size_t bit, bool create);
  void SparseSetRange(size_t bits_start, size_t bits_end, bool value);
#endif

  bool Create(size_t bits);

  void CheckBitIndexReadable(size_t bit) const
  {
    DEBUG_ASSERT_MSG(COMMON, m_valid, "LazyMemoryRegionBitSet isn't valid");
    DEBUG_ASSERT_MSG(COMMON, bit < m_bits,
                     "Tried to access bit {} in a LazyMemoryRegionBitSet with only {} bits", bit,
                     m_bits);
  }

  void CheckBitIndexWriteable(size_t bit)
  {
    CheckBitIndexReadable(bit);
#ifdef __3DS__
    if (m_chunks)
      return;
#endif
    m_region.EnsureMemoryPageWritable(bit / 8);
  }

  void CheckBitIndicesWriteable(size_t bits_start, size_t bits_end);
};

}  // namespace Common
