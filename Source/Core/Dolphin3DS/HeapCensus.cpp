// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A census of the big heap allocations, for out-of-memory reports.
//
// The 3DS has no tools to look at a running process's heap, so when Dolphin3DS runs out of
// memory the error screen and log list the biggest live allocations and who made them. malloc
// and friends are wrapped at link time (-Wl,--wrap=..., see CMakeLists.txt). Only blocks of
// TRACK_MIN bytes or more are recorded, so the cost is a size check on every call.
//
// Code is built without frame pointers or unwind tables, so "who made them" is a guess: the
// return address of the allocation call plus the first few words on the stack that look like
// code addresses. arm-none-eabi-addr2line on those tells which functions were on the stack.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

#include <malloc.h>

extern "C" {
void* __real_malloc(size_t size);
void __real_free(void* ptr);
void* __real_calloc(size_t count, size_t size);
void* __real_realloc(void* ptr, size_t size);
void* __real_memalign(size_t alignment, size_t size);
void* __real_aligned_alloc(size_t alignment, size_t size);

void* __wrap_malloc(size_t size);
void __wrap_free(void* ptr);
void* __wrap_calloc(size_t count, size_t size);
void* __wrap_realloc(void* ptr, size_t size);
void* __wrap_memalign(size_t alignment, size_t size);
void* __wrap_aligned_alloc(size_t alignment, size_t size);
size_t Dolphin3DS_HeapInUseBytes(void);
size_t Dolphin3DS_HeapCensus(char* out, size_t out_size, int max_entries, int max_callers);

// Linker symbols around the code (3dsx.ld): .text starts at __start__ and ends with .fini.
extern char __start__[];
void _fini();
}

namespace
{
constexpr size_t TRACK_MIN = 64 * 1024;
constexpr int SLOTS = 256;
constexpr int CALLERS = 6;
constexpr int STACK_WORDS_SCANNED = 48;

struct Entry
{
  void* ptr;
  size_t size;
  uint32_t callers[CALLERS];
};

Entry s_entries[SLOTS];
std::atomic<int> s_live{0};  // Entries in use; free() skips the table while it's 0.
// A real (blocking) mutex: on the 3DS a spinning higher-priority thread would starve the holder.
// std::mutex is constant-initialised and never allocates, so it's safe inside malloc.
std::mutex s_lock;
using Lock = std::lock_guard<std::mutex>;

bool LooksLikeCode(uint32_t value)
{
  const uint32_t start = reinterpret_cast<uintptr_t>(__start__);
  const uint32_t end = reinterpret_cast<uintptr_t>(&_fini) + 0x100;
  return value >= start && value < end && (value & 1) == 0;
}

__attribute__((noinline)) void Track(void* ptr, size_t size, uint32_t return_address)
{
  Entry entry{ptr, size, {}};
  int count = 0;
  entry.callers[count++] = return_address;
  // Words above this frame belong to the callers' frames; saved LRs among them are code
  // addresses. Stack frames sit in mapped memory well past this many words.
  volatile uint32_t marker = 0;
  uintptr_t stack_address = reinterpret_cast<uintptr_t>(&marker);
  asm("" : "+r"(stack_address));  // Hide the pointer's origin: this deliberately reads past it.
  const volatile uint32_t* const stack = reinterpret_cast<const volatile uint32_t*>(stack_address);
  for (int i = 1; i < STACK_WORDS_SCANNED && count < CALLERS; ++i)
  {
    const uint32_t value = stack[i];
    if (LooksLikeCode(value) && value != entry.callers[count - 1])
      entry.callers[count++] = value;
  }

  Lock lk(s_lock);
  Entry* free_slot = nullptr;
  for (Entry& slot : s_entries)
  {
    if (slot.ptr == ptr)
    {
      slot = entry;  // Reused address (e.g. freed by newlib internally): replace.
      return;
    }
    if (!slot.ptr && !free_slot)
      free_slot = &slot;
  }
  if (free_slot)
  {
    *free_slot = entry;
    s_live.fetch_add(1, std::memory_order_relaxed);
  }
}

void Untrack(void* ptr)
{
  Lock lk(s_lock);
  for (Entry& slot : s_entries)
  {
    if (slot.ptr == ptr)
    {
      slot.ptr = nullptr;
      s_live.fetch_sub(1, std::memory_order_relaxed);
      return;
    }
  }
}

bool MaybeTracked(void* ptr)
{
  return ptr && s_live.load(std::memory_order_relaxed) != 0 && malloc_usable_size(ptr) >= TRACK_MIN;
}

uint32_t ReturnAddress(void* address)
{
  return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(address));
}
}  // namespace

extern "C" {
void* __wrap_malloc(size_t size)
{
  void* const ptr = __real_malloc(size);
  if (ptr && size >= TRACK_MIN)
    Track(ptr, size, ReturnAddress(__builtin_return_address(0)));
  return ptr;
}

void __wrap_free(void* ptr)
{
  if (MaybeTracked(ptr))
    Untrack(ptr);
  __real_free(ptr);
}

void* __wrap_calloc(size_t count, size_t size)
{
  void* const ptr = __real_calloc(count, size);
  if (ptr && count * size >= TRACK_MIN)
    Track(ptr, count * size, ReturnAddress(__builtin_return_address(0)));
  return ptr;
}

void* __wrap_realloc(void* old_ptr, size_t size)
{
  const bool old_tracked = MaybeTracked(old_ptr);
  void* const ptr = __real_realloc(old_ptr, size);
  if (!ptr && size != 0)
    return ptr;  // Failed: the old block is still there.
  if (old_tracked)
    Untrack(old_ptr);
  if (ptr && size >= TRACK_MIN)
    Track(ptr, size, ReturnAddress(__builtin_return_address(0)));
  return ptr;
}

void* __wrap_memalign(size_t alignment, size_t size)
{
  void* const ptr = __real_memalign(alignment, size);
  if (ptr && size >= TRACK_MIN)
    Track(ptr, size, ReturnAddress(__builtin_return_address(0)));
  return ptr;
}

void* __wrap_aligned_alloc(size_t alignment, size_t size)
{
  void* const ptr = __real_aligned_alloc(alignment, size);
  if (ptr && size >= TRACK_MIN)
    Track(ptr, size, ReturnAddress(__builtin_return_address(0)));
  return ptr;
}

// Bytes newlib's malloc has handed out and not had back (excludes free space inside the heap).
size_t Dolphin3DS_HeapInUseBytes(void)
{
  return static_cast<size_t>(mallinfo().uordblks);
}

// Writes the biggest tracked allocations, largest first, one per line:
//   "<KiB> KiB @<address>: <caller> <caller> ..." (at most max_callers callers)
// preceded by a summary line. Returns the number of characters written.
size_t Dolphin3DS_HeapCensus(char* out, size_t out_size, int max_entries, int max_callers)
{
  Entry copy[SLOTS];
  {
    Lock lk(s_lock);
    std::memcpy(copy, s_entries, sizeof(copy));
  }
  Entry* const end = std::remove_if(copy, copy + SLOTS, [](const Entry& e) { return !e.ptr; });
  std::sort(copy, end, [](const Entry& a, const Entry& b) { return a.size > b.size; });

  size_t total = 0;
  for (const Entry* e = copy; e != end; ++e)
    total += e->size;

  size_t written = 0;
  auto append = [&](const char* text) {
    const size_t length = std::strlen(text);
    if (written + length + 1 > out_size)
      return false;
    std::memcpy(out + written, text, length + 1);
    written += length;
    return true;
  };

  char line[160];
  std::snprintf(line, sizeof(line), "Blocks >= 64 KiB: %d, %u KiB of %u KiB in use\n",
                static_cast<int>(end - copy), static_cast<unsigned>(total >> 10),
                static_cast<unsigned>(Dolphin3DS_HeapInUseBytes() >> 10));
  append(line);

  int shown = 0;
  for (const Entry* e = copy; e != end && shown < max_entries; ++e, ++shown)
  {
    int length =
        std::snprintf(line, sizeof(line), "%6u KiB @%08x:", static_cast<unsigned>(e->size >> 10),
                      static_cast<unsigned>(reinterpret_cast<uintptr_t>(e->ptr)));
    for (int i = 0; i < std::min(CALLERS, max_callers) && e->callers[i] &&
                    length < static_cast<int>(sizeof(line)) - 12;
         ++i)
    {
      length += std::snprintf(line + length, sizeof(line) - length, " %08x",
                              static_cast<unsigned>(e->callers[i]));
    }
    std::snprintf(line + length, sizeof(line) - length, "\n");
    if (!append(line))
      break;
  }
  return written;
}
}  // extern "C"
