// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/CTR/CTRMemory.h"

#include <array>
#include <cstdlib>
#include <cstring>
#include <malloc.h>
#include <mutex>

#include "Common/CTR/CTRInclude.h"

#include "Common/Logging/Log.h"

namespace Common::CTR
{
namespace
{
constexpr std::size_t PAGE_SIZE = 0x1000;

struct Block
{
  void* ptr = nullptr;
  std::size_t size = 0;
  bool from_kernel = false;
};

// Only a handful of blocks exist at a time (emulated RAM, ARAM, the GPU FIFO, ...).
std::mutex s_lock;
std::array<Block, 32> s_blocks;
}  // namespace

void* AllocateLargeBlock(std::size_t size)
{
  const std::size_t aligned_size = (size + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

  std::lock_guard lk(s_lock);
  Block* slot = nullptr;
  for (Block& block : s_blocks)
  {
    if (!block.ptr)
    {
      slot = &block;
      break;
    }
  }
  if (!slot)
  {
    ERROR_LOG_FMT(COMMON, "Dolphin3DS: too many large blocks");
    return nullptr;
  }

  // Linear (physically contiguous) memory: the kernel picks the address, so this doesn't compete
  // with newlib's heap for the 96 MiB heap address range.
  ctru_u32 address = 0;
  const Result result = svcControlMemory(&address, 0, 0, aligned_size, MEMOP_ALLOC_LINEAR,
                                         static_cast<MemPerm>(MEMPERM_READ | MEMPERM_WRITE));
  bool from_kernel = R_SUCCEEDED(result);
  void* ptr = from_kernel ? reinterpret_cast<void*>(address) : nullptr;
  if (!ptr)
  {
    WARN_LOG_FMT(COMMON,
                 "Dolphin3DS: no {} KiB linear block (result {:08x}, {} KiB free); trying the heap",
                 aligned_size >> 10, static_cast<ctru_u32>(result), GetFreeAppMemory() >> 10);
    // Free memory is too fragmented for one contiguous block: use the (growable) heap instead.
    ptr = memalign(PAGE_SIZE, aligned_size);
    if (!ptr)
    {
      WARN_LOG_FMT(COMMON, "Dolphin3DS: no {} KiB heap block either", aligned_size >> 10);
      return nullptr;
    }
  }
  std::memset(ptr, 0, aligned_size);

  *slot = {ptr, aligned_size, from_kernel};
  NOTICE_LOG_FMT(COMMON, "Dolphin3DS: {} KiB block at {} ({}), {} KiB left", aligned_size >> 10,
                 fmt::ptr(ptr), from_kernel ? "linear" : "heap", GetFreeAppMemory() >> 10);
  return ptr;
}

bool FreeLargeBlock(void* ptr)
{
  if (!ptr)
    return false;

  std::lock_guard lk(s_lock);
  for (Block& block : s_blocks)
  {
    if (block.ptr != ptr)
      continue;

    if (block.from_kernel)
    {
      ctru_u32 out = 0;
      svcControlMemory(&out, reinterpret_cast<ctru_u32>(ptr), 0, block.size, MEMOP_FREE,
                       static_cast<MemPerm>(0));
    }
    else
    {
      free(ptr);
    }
    block = {};
    return true;
  }
  return false;
}

std::size_t GetFreeAppMemory()
{
  return osGetMemRegionFree(MEMREGION_APPLICATION);
}
std::size_t GetLargeBlockTotal()
{
  std::lock_guard lk(s_lock);
  std::size_t total = 0;
  for (const Block& block : s_blocks)
  {
    if (block.ptr)
      total += block.size;
  }
  return total;
}

}  // namespace Common::CTR
