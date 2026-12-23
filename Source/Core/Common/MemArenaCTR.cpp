// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// MemArena for the Nintendo 3DS (Horizon OS via libctru).
//
// Horizon gives homebrew no way to map the same physical pages at two virtual addresses from
// ordinary heap memory, and the 32-bit address space could never hold the 12 GiB fastmem layout
// anyway. Dolphin3DS therefore only supports the non-fastmem path: the "shared memory segment"
// is a single page-aligned block taken straight from the kernel (Common::CTR::AllocateLargeBlock)
// and every view is a plain pointer into it. Each
// physical region is viewed exactly once in that mode (see MemoryManager::Init), so no aliasing
// is required. All fastmem entry points report failure, which makes Dolphin fall back to the
// slow-path MMU code the interpreter uses anyway.

#include "Common/MemArena.h"

#include <cstdlib>
#include <cstring>
#include <malloc.h>

#include "Common/Assert.h"
#include "Common/CTR/CTRMemory.h"
#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"

namespace Common
{
namespace
{
constexpr size_t CTR_PAGE_SIZE = 0x1000;
}  // namespace

MemArena::MemArena() = default;
MemArena::~MemArena()
{
  ReleaseSHMSegment();
}

void MemArena::GrabSHMSegment(size_t size, std::string_view base_name)
{
  ReleaseSHMSegment();

  m_shm_base = static_cast<u8*>(CTR::AllocateLargeBlock(size));
  if (!m_shm_base)
  {
    PanicAlertFmt("Failed to allocate {} MiB for emulated memory ({}); {} MiB are free. Is the "
                  "app running with the New 3DS 124 MB memory mode?",
                  size >> 20, base_name, CTR::GetFreeAppMemory() >> 20);
    return;
  }
  m_shm_size = size;
  NOTICE_LOG_FMT(MEMMAP, "Dolphin3DS: emulated memory segment of {} KiB at {}", size >> 10,
                 fmt::ptr(m_shm_base));
}

void MemArena::ReleaseSHMSegment()
{
  if (m_shm_base)
    CTR::FreeLargeBlock(m_shm_base);
  m_shm_base = nullptr;
  m_shm_size = 0;
}

void* MemArena::CreateView(s64 offset, size_t size)
{
  if (!m_shm_base || offset < 0 || static_cast<size_t>(offset) + size > m_shm_size)
    return nullptr;
  return m_shm_base + offset;
}

void MemArena::ReleaseView(void* view, size_t size)
{
  // Views are plain pointers into the segment.
}

u8* MemArena::ReserveMemoryRegion(size_t memory_size)
{
  // Fastmem needs ~14 GiB of address space; the 3DS has 4 GiB total and no aliasing support.
  return nullptr;
}

void MemArena::ReleaseMemoryRegion()
{
}

void* MemArena::MapInMemoryRegion(s64 offset, size_t size, void* base, bool writeable)
{
  return nullptr;
}

bool MemArena::ChangeMappingProtection(void* view, size_t size, bool writeable)
{
  return false;
}

void MemArena::UnmapFromMemoryRegion(void* view, size_t size)
{
}

size_t MemArena::GetPageSize() const
{
  return CTR_PAGE_SIZE;
}

// LazyMemoryRegion is used by the JIT block caches to sparsely back multi-GiB tables. Horizon has
// no lazy commit, so we can only honour requests that fit in RAM outright. (The JITs' huge
// per-instruction bit sets use LazyMemoryRegionBitSet's sparse mode on the 3DS instead.)
LazyMemoryRegion::LazyMemoryRegion() = default;

LazyMemoryRegion::~LazyMemoryRegion()
{
  Release();
}

void* LazyMemoryRegion::Create(size_t size)
{
  ASSERT(!m_memory);

  constexpr size_t MAX_EAGER_SIZE = 16 * 1024 * 1024;
  if (size == 0 || size > MAX_EAGER_SIZE)
  {
    ERROR_LOG_FMT(MEMMAP, "LazyMemoryRegion of {} bytes is not supported on the 3DS", size);
    return nullptr;
  }

  void* memory = memalign(CTR_PAGE_SIZE, size);
  if (!memory)
    return nullptr;
  std::memset(memory, 0, size);

  m_memory = memory;
  m_size = size;
  return memory;
}

void LazyMemoryRegion::Clear()
{
  ASSERT(m_memory);
  std::memset(m_memory, 0, m_size);
}

void LazyMemoryRegion::Release()
{
  if (m_memory)
  {
    free(m_memory);
    m_memory = nullptr;
    m_size = 0;
  }
}

}  // namespace Common
