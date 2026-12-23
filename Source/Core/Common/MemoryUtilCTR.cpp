// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// MemoryUtil for the Nintendo 3DS. Horizon has no mmap/mprotect for homebrew heap memory and
// Dolphin3DS has no JIT, so pages are plain aligned heap allocations and protection changes are
// accepted as no-ops (nothing in the interpreter path relies on faults).

#include "Common/MemoryUtil.h"

#include <cstdlib>
#include <cstring>
#include <malloc.h>

#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/CTRMemory.h"

#include "Common/CommonTypes.h"
#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"

namespace Common
{
constexpr size_t CTR_PAGE_SIZE = 0x1000;

void* AllocateExecutableMemory(size_t size)
{
  // Executable memory needs svcControlProcessMemory with a process handle that 3dsx homebrew
  // normally lacks. A future ARMv6K JIT would have to go through Luma3DS' svcMapProcessMemoryEx.
  PanicAlertFmt("Dolphin3DS has no JIT: refusing to allocate {} bytes of executable memory", size);
  return nullptr;
}

void JITPageWriteEnableExecuteDisable()
{
}

void JITPageWriteDisableExecuteEnable()
{
}

void* AllocateMemoryPages(size_t size)
{
  // Big blocks (ARAM, the GPU FIFO) come straight from the kernel, see CTR/CTRMemory.cpp.
  // Like mmap(), both paths return zeroed pages, which callers rely on.
  constexpr size_t LARGE_BLOCK_SIZE = 1024 * 1024;
  void* ptr = size >= LARGE_BLOCK_SIZE ? CTR::AllocateLargeBlock(size) : nullptr;
  if (!ptr)
  {
    ptr = memalign(CTR_PAGE_SIZE, size);
    if (ptr)
      std::memset(ptr, 0, size);
  }
  if (ptr == nullptr)
  {
    PanicAlertFmt("Failed to allocate {} KiB of raw memory ({} KiB free)", size >> 10,
                  CTR::GetFreeAppMemory() >> 10);
  }
  return ptr;
}

void* AllocateAlignedMemory(size_t size, size_t alignment)
{
  void* ptr = memalign(alignment, size);
  if (ptr == nullptr)
    PanicAlertFmt("Failed to allocate aligned memory");
  return ptr;
}

bool FreeMemoryPages(void* ptr, size_t size)
{
  if (!CTR::FreeLargeBlock(ptr))
    free(ptr);
  return true;
}

void FreeAlignedMemory(void* ptr)
{
  free(ptr);
}

bool ReadProtectMemory(void* ptr, size_t size)
{
  return true;
}

bool WriteProtectMemory(void* ptr, size_t size, bool allowExecute)
{
  return true;
}

bool UnWriteProtectMemory(void* ptr, size_t size, bool allowExecute)
{
  return true;
}

size_t MemPhysical()
{
  // What matters to Dolphin is how much the app itself can use: 124 MiB in the New 3DS
  // extended memory mode, 64 MiB otherwise.
  return osGetMemRegionSize(MEMREGION_APPLICATION);
}

}  // namespace Common
