// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Dolphin3DS memory layout.
//
// libctru normally maps all free application memory up front and splits it between newlib's heap
// (capped at 96 MiB) and the linear heap. That fixed split wastes memory either way: GameCube and
// Wii sessions need very different amounts of emulated RAM, and in the 124 MB mode about 6 MiB
// can't be used by the heap at all.
//
// Dolphin3DS instead
//  * maps only a small linear heap (framebuffers, DSP audio buffers) and a 4 MiB starting heap,
//  * grows (and shrinks) newlib's heap on demand through _sbrk_r, and
//  * leaves the rest of the memory to Common::CTR::AllocatePages, which takes the big emulated
//    memory blocks (MEM1/MEM2, ARAM, the GPU FIFO) straight from the kernel.
// So all free memory is shared, whoever needs it.

#include <cerrno>
#include <cstddef>
#include <cstdint>

#include <reent.h>

#include <3ds.h>

extern "C" {
extern char* fake_heap_start;
extern char* fake_heap_end;
extern u32 __ctru_heap;
extern u32 __ctru_heap_size;
extern u32 __ctru_linear_heap;
extern u32 __ctru_linear_heap_size;
}

namespace
{
constexpr u32 PAGE_SIZE = 0x1000;
// Framebuffers (~2 MiB in the emulation screen mode), audio buffers and the DSP firmware, and the
// GPU renderer's command lists, vertices and textures. The emulated RAM comes right after it,
// behind 256 KiB for the emulated L1 cache: with this size, MEM1 starts at a multiple of 16 MiB.
// The JIT turns a guest address into a host address with a single instruction then.
constexpr u32 LINEAR_HEAP_SIZE = (16 << 20) - (256 << 10);
// On bare metal, there's enough memory for many more textures and models: CTRGPU::Init() gives it
// to them. (The 3DS's own system never lets an application have as much as that.)
constexpr u32 LARGE_LINEAR_HEAP_SIZE = (48 << 20) - (256 << 10);
constexpr u32 MIN_MEMORY_FOR_LARGE_HEAP = 200 << 20;
// Includes the main thread's stack (__stacksize__). The heap grows from there as needed, so memory
// that Dolphin doesn't use stays free for emulated RAM.
constexpr u32 INITIAL_HEAP_SIZE = 4 << 20;
constexpr u32 HEAP_GROW_STEP = 1 << 20;
constexpr u32 HEAP_TRIM_SLACK = 1 << 20;
// On bare metal, the heap ends at a multiple of this. Then the CPU only needs one entry of its TLB
// for each such piece, and files go to and from the SD card in large pieces.
constexpr u32 SECTION_SIZE = 1 << 20;

u32 s_heap_end = 0;  // End of the committed part of newlib's heap.
char* s_brk = nullptr;
u32 s_heap_alignment = PAGE_SIZE;

constexpr u32 AlignUp(u32 value, u32 alignment)
{
  return (value + alignment - 1) & ~(alignment - 1);
}

bool CommitHeap(u32 size)
{
  if (s_heap_end + size > OS_HEAP_AREA_END)
    return false;
  u32 out = 0;
  if (R_FAILED(svcControlMemory(&out, s_heap_end, 0, size, MEMOP_ALLOC,
                                static_cast<MemPerm>(MEMPERM_READ | MEMPERM_WRITE))))
  {
    return false;
  }
  s_heap_end += size;
  __ctru_heap_size += size;  // ctru_exit.c frees [__ctru_heap, __ctru_heap + __ctru_heap_size).
  fake_heap_end = reinterpret_cast<char*>(s_heap_end);
  return true;
}

void DecommitHeap(u32 new_end)
{
  u32 out = 0;
  if (R_SUCCEEDED(svcControlMemory(&out, new_end, 0, s_heap_end - new_end, MEMOP_FREE,
                                   static_cast<MemPerm>(0))))
  {
    __ctru_heap_size -= s_heap_end - new_end;
    s_heap_end = new_end;
    fake_heap_end = reinterpret_cast<char*>(s_heap_end);
  }
}
}  // namespace

// Replaces libctru's weak __system_allocateHeaps (libctru/source/system/allocateHeaps.c).
extern "C" void __system_allocateHeaps(void)
{
  Handle reslimit = 0;
  if (R_FAILED(svcGetResourceLimit(&reslimit, CUR_PROCESS_HANDLE)))
    svcBreak(USERBREAK_PANIC);

  s64 max_commit = 0;
  s64 current_commit = 0;
  ResourceLimitType type = RESLIMIT_COMMIT;
  svcGetResourceLimitLimitValues(&max_commit, reslimit, &type, 1);
  svcGetResourceLimitCurrentValues(&current_commit, reslimit, &type, 1);
  svcCloseHandle(reslimit);

  const u32 remaining = static_cast<u32>(max_commit - current_commit) & ~(PAGE_SIZE - 1);
  u32 linear_size =
      remaining >= MIN_MEMORY_FOR_LARGE_HEAP ? LARGE_LINEAR_HEAP_SIZE : LINEAR_HEAP_SIZE;
  if (linear_size == LARGE_LINEAR_HEAP_SIZE)
    s_heap_alignment = SECTION_SIZE;
  if (linear_size > remaining / 4)
    linear_size = (remaining / 4) & ~(PAGE_SIZE - 1);
  u32 heap_size = remaining - linear_size;
  if (heap_size > INITIAL_HEAP_SIZE)
    heap_size = INITIAL_HEAP_SIZE;

  __ctru_heap_size = heap_size;
  __ctru_linear_heap_size = linear_size;

  if (R_FAILED(svcControlMemory(&__ctru_heap, OS_HEAP_AREA_BEGIN, 0, heap_size, MEMOP_ALLOC,
                                static_cast<MemPerm>(MEMPERM_READ | MEMPERM_WRITE))))
  {
    svcBreak(USERBREAK_PANIC);
  }
  if (R_FAILED(svcControlMemory(&__ctru_linear_heap, 0, 0, linear_size, MEMOP_ALLOC_LINEAR,
                                static_cast<MemPerm>(MEMPERM_READ | MEMPERM_WRITE))))
  {
    svcBreak(USERBREAK_PANIC);
  }

  mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);

  // libctru's initSystem then carves the main thread's stack (__stacksize__) off fake_heap_start.
  fake_heap_start = reinterpret_cast<char*>(__ctru_heap);
  fake_heap_end = fake_heap_start + heap_size;
  s_heap_end = __ctru_heap + heap_size;
}

// For the error screen (Fatal.cpp): how much of newlib's heap is in use and how much is mapped.
extern "C" u32 Dolphin3DS_HeapUsedBytes(void)
{
  const char* brk = s_brk ? s_brk : fake_heap_start;
  return static_cast<u32>(brk - reinterpret_cast<char*>(__ctru_heap));
}

extern "C" u32 Dolphin3DS_HeapCommittedBytes(void)
{
  return s_heap_end - __ctru_heap;
}

// Replaces libsysbase's weak _sbrk_r. newlib's malloc calls it with its lock held.
extern "C" void* _sbrk_r(struct _reent* r, ptrdiff_t incr)
{
  if (!s_brk)
    s_brk = fake_heap_start;

  char* const old_brk = s_brk;
  const std::uintptr_t start = reinterpret_cast<std::uintptr_t>(fake_heap_start);
  const std::uintptr_t brk = reinterpret_cast<std::uintptr_t>(old_brk);

  if (incr < 0 && static_cast<std::uintptr_t>(-incr) > brk - start)
  {
    r->_errno = EINVAL;
    return reinterpret_cast<void*>(-1);
  }
  if (incr > 0 && static_cast<std::uintptr_t>(incr) > OS_HEAP_AREA_END - brk)
  {
    r->_errno = ENOMEM;
    return reinterpret_cast<void*>(-1);
  }

  const u32 new_brk = static_cast<u32>(brk + incr);
  if (new_brk > s_heap_end)
  {
    const u32 needed = AlignUp(new_brk - s_heap_end, PAGE_SIZE);
    const u32 preferred = AlignUp(needed, HEAP_GROW_STEP);
    if (!CommitHeap(preferred) && (preferred == needed || !CommitHeap(needed)))
    {
      r->_errno = ENOMEM;
      return reinterpret_cast<void*>(-1);
    }
  }

  s_brk = reinterpret_cast<char*>(new_brk);

  // Give memory back once malloc trims the top of its heap, so emulated RAM can use it.
  const u32 keep_end = AlignUp(new_brk, s_heap_alignment) + HEAP_TRIM_SLACK;
  if (incr < 0 && s_heap_end > keep_end + HEAP_TRIM_SLACK)
    DecommitHeap(keep_end);

  return old_brk;
}
