// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Memory.h"

#include <algorithm>
#include <cstring>
#include <initializer_list>

#include "Crash.h"
#include "CrossCall.h"
#include "Scheduler.h"
#include "Time.h"

extern "C" u8 g_vectors[];

namespace Firm
{
// First level entries.
constexpr u32 L1_TABLE = 1;
constexpr u32 L1_SECTION = 2;
constexpr u32 SECTION_CACHED = 1 << 12 | 1 << 3 | 1 << 2;  // Write back, allocate on write.
constexpr u32 SECTION_UNCACHED = 1 << 12;
constexpr u32 SECTION_DEVICE = 1 << 2;
constexpr u32 SECTION_NEVER_EXECUTE = 1 << 4;
constexpr u32 SECTION_ACCESS = 1 << 10;  // Kernel and apps, which run in system mode, only.
constexpr u32 SECTION_READ_ONLY = 1 << 15;
constexpr u32 SECTION_SHARED = 1 << 16;
// Second level entries.
constexpr u32 PAGE_ENTRY = 2;
constexpr u32 PAGE_NEVER_EXECUTE = 1;
constexpr u32 PAGE_CACHED = 1 << 6 | 1 << 3 | 1 << 2;
constexpr u32 PAGE_UNCACHED = 1 << 6;
constexpr u32 PAGE_ACCESS = 1 << 4;
constexpr u32 PAGE_READ_ONLY = 1 << 9;
constexpr u32 PAGE_SHARED = 1 << 10;

constexpr u32 NUM_TABLES = 144;
constexpr u32 ENTRIES_PER_TABLE = 256;
constexpr u32 PAGES_PER_SECTION = SECTION_SIZE / PAGE_SIZE;

// Not cached, because the cores read the tables straight from memory.
__attribute__((section(".tables"),
               aligned(1024))) static volatile u32 s_tables[NUM_TABLES][ENTRIES_PER_TABLE];
static u16 s_used_entries[NUM_TABLES];
static bool s_table_in_use[NUM_TABLES];
static volatile u32* const s_first_level = reinterpret_cast<volatile u32*>(PAGE_TABLE);

constexpr u32 NUM_PAGES = FCRAM_SIZE / PAGE_SIZE;
static u32 s_used_pages[NUM_PAGES / 32];
static u32 s_free_pages = NUM_PAGES;
static MemorySpeed s_speed;
static bool s_extra_ram_is_free;

// The L2 cache controller.
constexpr u32 L2_REGISTERS = MPCORE_REGISTERS + 0x10000;
constexpr u32 L2_CONTROL = L2_REGISTERS + 0x100;
constexpr u32 L2_AUXILIARY = L2_REGISTERS + 0x104;
constexpr u32 L2_TAG_LATENCY = L2_REGISTERS + 0x108;
constexpr u32 L2_DATA_LATENCY = L2_REGISTERS + 0x10C;
constexpr u32 L2_CLEAR_INTERRUPTS = L2_REGISTERS + 0x220;
constexpr u32 L2_SYNC = L2_REGISTERS + 0x730;
constexpr u32 L2_INVALIDATE_LINE = L2_REGISTERS + 0x770;
constexpr u32 L2_INVALIDATE_WAYS = L2_REGISTERS + 0x77C;
constexpr u32 L2_CLEAN_LINE = L2_REGISTERS + 0x7B0;
constexpr u32 L2_CLEAN_WAYS = L2_REGISTERS + 0x7BC;
constexpr u32 L2_CLEAN_AND_INVALIDATE_LINE = L2_REGISTERS + 0x7F0;
constexpr u32 L2_PREFETCH = L2_REGISTERS + 0xF60;
constexpr u32 L2_ALL_WAYS = 0xFFFF;
static bool s_has_l2;

// From this size on, going through the whole L1 cache (32 KiB) is quicker than line by line.
constexpr u32 WHOLE_L1_SIZE = 0x8000;

static u32 MakeSection(u32 physical_address, u32 permissions)
{
  return physical_address | SECTION_CACHED | SECTION_ACCESS | SECTION_SHARED | L1_SECTION |
         ((permissions & PERMISSION_WRITE) != 0 ? 0 : SECTION_READ_ONLY) |
         ((permissions & PERMISSION_EXECUTE) != 0 ? 0 : SECTION_NEVER_EXECUTE);
}

static u32 MakePage(u32 physical_address, u32 permissions)
{
  return physical_address | PAGE_CACHED | PAGE_ACCESS | PAGE_SHARED | PAGE_ENTRY |
         ((permissions & PERMISSION_WRITE) != 0 ? 0 : PAGE_READ_ONLY) |
         ((permissions & PERMISSION_EXECUTE) != 0 ? 0 : PAGE_NEVER_EXECUTE);
}

static bool IsSection(u32 entry)
{
  return (entry & 3) == L1_SECTION;
}

static bool IsTable(u32 entry)
{
  return (entry & 3) == L1_TABLE;
}

static u32 GetTableIndex(u32 entry)
{
  return ((entry & ~0x3FFu) - reinterpret_cast<u32>(s_tables)) / sizeof(s_tables[0]);
}

static u32 AllocateTable()
{
  for (u32 i = 0; i < NUM_TABLES; ++i)
  {
    if (s_table_in_use[i])
      continue;
    s_table_in_use[i] = true;
    s_used_entries[i] = 0;
    for (u32 entry = 0; entry < ENTRIES_PER_TABLE; ++entry)
      s_tables[i][entry] = 0;
    return i;
  }
  Panic("No page table left", 0);
}

// The second level table for an address, made from a section or nothing if needed.
static u32 GetTable(u32 address)
{
  const u32 entry = s_first_level[address >> 20];
  if (IsTable(entry))
    return GetTableIndex(entry);
  const u32 table = AllocateTable();
  if (IsSection(entry))
  {
    const u32 permissions = PERMISSION_READ |
                            ((entry & SECTION_READ_ONLY) != 0 ? 0 : PERMISSION_WRITE) |
                            ((entry & SECTION_NEVER_EXECUTE) != 0 ? 0 : PERMISSION_EXECUTE);
    for (u32 i = 0; i < ENTRIES_PER_TABLE; ++i)
      s_tables[table][i] = MakePage(AlignDown(entry, SECTION_SIZE) + i * PAGE_SIZE, permissions);
    s_used_entries[table] = ENTRIES_PER_TABLE;
  }
  SyncBarrier();
  s_first_level[address >> 20] = reinterpret_cast<u32>(s_tables[table]) | L1_TABLE;
  return table;
}

static void SetPage(u32 address, u32 value)
{
  const u32 table = GetTable(address);
  volatile u32& entry = s_tables[table][address / PAGE_SIZE % ENTRIES_PER_TABLE];
  if (entry == 0 && value != 0)
    ++s_used_entries[table];
  else if (entry != 0 && value == 0)
    --s_used_entries[table];
  entry = value;
}

static void MapDevice(u32 address, u32 physical_address, u32 size, u32 kind)
{
  for (u32 i = 0; i < size; i += SECTION_SIZE)
  {
    s_first_level[(address + i) >> 20] = (physical_address + i) | kind | SECTION_ACCESS |
                                         SECTION_SHARED | SECTION_NEVER_EXECUTE | L1_SECTION;
  }
}

extern "C" u8 __text_start[];
extern "C" u8 __text_end[];
extern "C" u8 __tables_end[];

static void MarkPages(u32 first, u32 count, bool used);

void InitPageTables()
{
  for (u32 i = 0; i < 4096; ++i)
    s_first_level[i] = 0;

  MapDevice(0x10100000, 0x10100000, 0x400000, SECTION_DEVICE);
  MapDevice(MPCORE_REGISTERS, MPCORE_REGISTERS, SECTION_SIZE, SECTION_DEVICE);
  MapDevice(VRAM_START, VRAM_START, VRAM_SIZE, SECTION_UNCACHED);
  MapDevice(APP_VRAM_START, VRAM_START, VRAM_SIZE, SECTION_UNCACHED);

  constexpr u32 EVERYTHING = PERMISSION_READ | PERMISSION_WRITE | PERMISSION_EXECUTE;
  for (u32 page = AXI_RAM_START; page != AXI_RAM_END; page += PAGE_SIZE)
  {
    const bool text =
        page >= reinterpret_cast<u32>(__text_start) && page < reinterpret_cast<u32>(__text_end);
    const bool uncached =
        (page >= PXI_PAGE && page < reinterpret_cast<u32>(__text_start)) ||
        (page >= reinterpret_cast<u32>(s_tables) && page < reinterpret_cast<u32>(__tables_end));
    if (uncached)
    {
      SetPage(page,
              page | PAGE_UNCACHED | PAGE_ACCESS | PAGE_SHARED | PAGE_NEVER_EXECUTE | PAGE_ENTRY);
    }
    else
    {
      SetPage(page, MakePage(page, text ? PERMISSION_READ | PERMISSION_EXECUTE :
                                          PERMISSION_READ | PERMISSION_WRITE));
    }
  }
  for (u32 page = FAR_RAM_START; page != FAR_RAM_START + FAR_RAM_SIZE; page += PAGE_SIZE)
    SetPage(page, MakePage(page, PERMISSION_READ | PERMISSION_WRITE));
  MarkPages((FAR_RAM_START - FCRAM_START) / PAGE_SIZE, FAR_RAM_SIZE / PAGE_SIZE, true);
  SetPage(VECTORS, MakePage(reinterpret_cast<u32>(g_vectors), EVERYTHING & ~PERMISSION_WRITE));
}

void JoinIntoSections(u32 address, u32 size)
{
  for (u32 section = AlignUp(address, SECTION_SIZE); section + SECTION_SIZE <= address + size;
       section += SECTION_SIZE)
  {
    if (!IsTable(s_first_level[section >> 20]))
      continue;
    const u32 physical = GetPhysicalAddress(section);
    u32 permissions = 0;
    bool fits = physical % SECTION_SIZE == 0;
    for (u32 i = 0; i < SECTION_SIZE && fits; i += PAGE_SIZE)
    {
      fits = IsMapped(section + i, PAGE_SIZE) && GetPhysicalAddress(section + i) == physical + i;
      permissions |= GetPermissions(section + i);
    }
    if (!fits)
      continue;
    Unmap(section, SECTION_SIZE);
    Map(section, physical, SECTION_SIZE, permissions);
  }
}

u32 GetTranslationTableBase()
{
  return PAGE_TABLE | 2;  // Shared, not cached.
}

static bool IsPageUsed(u32 page)
{
  return (s_used_pages[page / 32] & 1u << page % 32) != 0;
}

static void MarkPages(u32 first, u32 count, bool used)
{
  for (u32 page = first; page < first + count; ++page)
  {
    if (IsPageUsed(page) == used)
      Panic("Memory handed out or given back twice", FCRAM_START + page * PAGE_SIZE);
    s_used_pages[page / 32] ^= 1u << page % 32;
  }
  s_free_pages += used ? 0 - count : count;
}

// How many pages are free from here on, up to the wanted number.
static u32 CountFree(u32 first, u32 count)
{
  for (u32 i = 0; i < count; ++i)
  {
    if (IsPageUsed(first + i))
      return i;
  }
  return count;
}

static u32 AllocatePages(u32 count, u32 alignment, bool from_the_top)
{
  if (count == 0 || count > s_free_pages)
    return 0;
  const u32 last = AlignDown(NUM_PAGES - count, alignment);
  for (u32 i = 0; i <= last; i += alignment)
  {
    const u32 first = from_the_top ? last - i : i;
    if (CountFree(first, count) != count)
      continue;
    MarkPages(first, count, true);
    return FCRAM_START + first * PAGE_SIZE;
  }
  return 0;
}

u32 AllocatePhysical(u32 size, u32 alignment, bool from_the_top)
{
  SchedulerLock lock;
  return AllocatePages(size / PAGE_SIZE, alignment / PAGE_SIZE, from_the_top);
}

void ReservePhysical(u32 address, u32 size)
{
  SchedulerLock lock;
  MarkPages((address - FCRAM_START) / PAGE_SIZE, size / PAGE_SIZE, true);
}

void FreePhysical(u32 address, u32 size)
{
  SchedulerLock lock;
  MarkPages((address - FCRAM_START) / PAGE_SIZE, size / PAGE_SIZE, false);
}

u32 GetFreeMemory()
{
  return s_free_pages * PAGE_SIZE;
}

// The functions whose names end in Locked need the scheduler's lock.

static void ForgetMappings(u32, u32)
{
  SyncBarrier();
  __asm__ volatile("mcr p15, 0, %0, c8, c7, 0" : : "r"(0));
  // Branch targets go by virtual addresses.
  __asm__ volatile("mcr p15, 0, %0, c7, c5, 6" : : "r"(0));
  SyncBarrier();
  FlushPrefetchBuffer();
}

static void MapLocked(u32 address, u32 physical_address, u32 size, u32 permissions)
{
  for (u32 done = 0; done < size;)
  {
    const u32 to = address + done;
    const u32 from = physical_address + done;
    const u32 entry = s_first_level[to >> 20];
    if (((to | from) & (SECTION_SIZE - 1)) == 0 && size - done >= SECTION_SIZE && !IsTable(entry))
    {
      s_first_level[to >> 20] = MakeSection(from, permissions);
      done += SECTION_SIZE;
    }
    else
    {
      SetPage(to, MakePage(from, permissions));
      done += PAGE_SIZE;
    }
  }
  SyncBarrier();
}

void Map(u32 address, u32 physical_address, u32 size, u32 permissions)
{
  SchedulerLock lock;
  MapLocked(address, physical_address, size, permissions);
}

// Tables without entries are only reused after all cores have forgotten them.
static void UnmapLocked(u32 address, u32 size)
{
  for (u32 done = 0; done < size;)
  {
    const u32 from = address + done;
    const u32 entry = s_first_level[from >> 20];
    if (entry == 0)
    {
      done = AlignUp(from + 1, SECTION_SIZE) - address;
    }
    else if ((from & (SECTION_SIZE - 1)) == 0 && size - done >= SECTION_SIZE)
    {
      s_first_level[from >> 20] = 0;
      if (IsTable(entry))
        s_used_entries[GetTableIndex(entry)] = 0;
      done += SECTION_SIZE;
    }
    else
    {
      SetPage(from, 0);
      done += PAGE_SIZE;
    }
  }
  for (u32 section = address >> 20; section <= (address + size - 1) >> 20; ++section)
  {
    const u32 entry = s_first_level[section];
    if (IsTable(entry) && s_used_entries[GetTableIndex(entry)] == 0)
      s_first_level[section] = 0;
  }
  CallOnAllCores(ForgetMappings, 0, 0);
  for (u32 i = 0; i < NUM_TABLES; ++i)
  {
    if (s_used_entries[i] == 0)
      s_table_in_use[i] = false;
  }
}

void Unmap(u32 address, u32 size)
{
  SchedulerLock lock;
  UnmapLocked(address, size);
}

// 0 if there's nothing, otherwise a second level entry, also for sections.
static u32 GetEntry(u32 address)
{
  const u32 entry = s_first_level[address >> 20];
  if (IsTable(entry))
    return s_tables[GetTableIndex(entry)][address / PAGE_SIZE % ENTRIES_PER_TABLE];
  if (!IsSection(entry))
    return 0;
  return AlignDown(entry, SECTION_SIZE) + AlignDown(address & (SECTION_SIZE - 1), PAGE_SIZE) +
         (PAGE_ENTRY | ((entry & SECTION_READ_ONLY) != 0 ? PAGE_READ_ONLY : 0) |
          ((entry & SECTION_NEVER_EXECUTE) != 0 ? PAGE_NEVER_EXECUTE : 0));
}

static u32 GetEntryPermissions(u32 entry)
{
  return PERMISSION_READ | ((entry & PAGE_READ_ONLY) != 0 ? 0 : PERMISSION_WRITE) |
         ((entry & PAGE_NEVER_EXECUTE) != 0 ? 0 : PERMISSION_EXECUTE);
}

u32 GetPhysicalAddress(u32 address)
{
  const u32 entry = GetEntry(address);
  return entry == 0 ? 0 : AlignDown(entry, PAGE_SIZE) + address % PAGE_SIZE;
}

u32 GetPermissions(u32 address)
{
  const u32 entry = GetEntry(address);
  return entry == 0 ? 0 : GetEntryPermissions(entry);
}

bool IsMapped(u32 address, u32 size)
{
  if (size == 0)
    return true;
  const u32 end = address + size - 1;
  if (end < address)
    return false;
  for (u32 page = address / PAGE_SIZE; page <= end / PAGE_SIZE; ++page)
  {
    if (GetEntry(page * PAGE_SIZE) == 0)
      return false;
  }
  return true;
}

// How far it is from `address` to the end of the area with the same permissions, or to its start.
static u32 FindEdge(u32 address, u32 permissions, bool forwards)
{
  const u32 limit = forwards ? APP_LINEAR_END : 0;
  while (address != limit)
  {
    const u32 next = forwards ? address : address - PAGE_SIZE;
    const u32 entry = s_first_level[next >> 20];
    if (!IsTable(entry))
    {
      if ((entry == 0 ? 0 : GetPermissions(next)) != permissions)
        return address;
      address = forwards ? AlignUp(next + 1, SECTION_SIZE) : AlignDown(next, SECTION_SIZE);
      continue;
    }
    if (GetPermissions(next) != permissions)
      return address;
    address = forwards ? address + PAGE_SIZE : next;
  }
  return address;
}

MemoryRegion QueryMemory(u32 address)
{
  SchedulerLock lock;
  MemoryRegion region;
  address = AlignDown(address, PAGE_SIZE);
  if (address >= APP_LINEAR_END)
  {
    // Only second addresses for memory that's also below.
    region.start = APP_LINEAR_END;
    region.size = 0 - APP_LINEAR_END;
    region.permissions = 0;
    region.free = true;
    return region;
  }
  region.permissions = GetPermissions(address);
  region.free = region.permissions == 0;
  region.start = FindEdge(address, region.permissions, false);
  region.size = FindEdge(address, region.permissions, true) - region.start;
  return region;
}

static bool IsFreeRange(u32 address, u32 size)
{
  for (u32 page = address; page != address + size; page += PAGE_SIZE)
  {
    if (GetEntry(page) != 0)
      return false;
  }
  return true;
}

bool AllocateHeap(u32 address, u32 size, u32 permissions)
{
  {
    SchedulerLock lock;
    if (size / PAGE_SIZE > s_free_pages || !IsFreeRange(address, size))
      return false;
    for (u32 done = 0; done < size;)
    {
      // Whole sections where they fit, otherwise the largest pieces that there are: the SD card
      // needs a request for each piece of a file's buffer. From the top, because linear memory
      // grows from the bottom.
      const u32 to = address + done;
      const bool whole = (to & (SECTION_SIZE - 1)) == 0 && size - done >= SECTION_SIZE;
      u32 piece = whole ? SECTION_SIZE : std::min(size - done, SECTION_SIZE - to % SECTION_SIZE);
      u32 physical =
          AllocatePages(piece / PAGE_SIZE, whole ? u32{PAGES_PER_SECTION} : u32{1}, true);
      while (physical == 0)
      {
        piece = AlignUp(piece / 2, PAGE_SIZE);
        physical = AllocatePages(piece / PAGE_SIZE, 1, true);
      }
      MapLocked(to, physical, piece, permissions);
      done += piece;
    }
  }
  std::memset(reinterpret_cast<void*>(address), 0, size);
  return true;
}

u32 AllocateLinear(u32 address, u32 size, u32 permissions)
{
  {
    SchedulerLock lock;
    u32 physical;
    if (address != 0)
    {
      physical = address - APP_LINEAR_START + FCRAM_START;
      const u32 first = (physical - FCRAM_START) / PAGE_SIZE;
      if (CountFree(first, size / PAGE_SIZE) != size / PAGE_SIZE)
        return 0;
      MarkPages(first, size / PAGE_SIZE, true);
    }
    else
    {
      // (At the start of a section, large blocks may also be mapped elsewhere in sections.)
      const u32 alignment = size >= SECTION_SIZE ? PAGES_PER_SECTION : 1;
      physical = AllocatePages(size / PAGE_SIZE, alignment, false);
      if (physical == 0)
        return 0;
      address = physical - FCRAM_START + APP_LINEAR_START;
    }
    MapLocked(address, physical, size, permissions);
  }
  std::memset(reinterpret_cast<void*>(address), 0, size);
  return address;
}

bool FreeAppMemory(u32 address, u32 size)
{
  // The next owner of these pages must not get this one's old data from a cache later.
  if (!IsMapped(address, size))
    return false;
  SchedulerLock lock;
  // The pages are only given back once no core can reach them under this address any more. Until
  // then the tables have to say which they are, so this goes piece by piece.
  constexpr u32 MAX_PIECES = 64;
  u32 start[MAX_PIECES];
  u32 length[MAX_PIECES];
  u32 done = 0;
  while (done < size)
  {
    u32 pieces = 0;
    const u32 first = done;
    for (; done < size; done += PAGE_SIZE)
    {
      const u32 physical = GetPhysicalAddress(address + done);
      if (pieces != 0 && start[pieces - 1] + length[pieces - 1] == physical)
      {
        length[pieces - 1] += PAGE_SIZE;
        continue;
      }
      if (pieces == MAX_PIECES)
        break;
      start[pieces] = physical;
      length[pieces] = PAGE_SIZE;
      ++pieces;
    }
    UnmapLocked(address + first, done - first);
    for (u32 i = 0; i < pieces; ++i)
      MarkPages((start[i] - FCRAM_START) / PAGE_SIZE, length[i] / PAGE_SIZE, false);
  }
  return true;
}

bool AllocateCode(u32 address, u32 size)
{
  constexpr u32 PERMISSIONS = PERMISSION_READ | PERMISSION_WRITE | PERMISSION_EXECUTE;
  const u32 end = address + size;
  // (The app is built for the extra memory to start at a section.)
  const bool uses_extra = s_extra_ram_is_free && size > EXTRA_RAM_SIZE && end % SECTION_SIZE == 0;
  const u32 main_size = uses_extra ? size - EXTRA_RAM_SIZE : size;
  if (!AllocateHeap(address, main_size, PERMISSIONS))
    return false;
  if (uses_extra)
  {
    s_extra_ram_is_free = false;
    Map(address + main_size, EXTRA_RAM_START, EXTRA_RAM_SIZE, PERMISSIONS);
    std::memset(reinterpret_cast<void*>(address + main_size), 0, EXTRA_RAM_SIZE);
  }
  return true;
}

bool MapTwice(u32 memory, u32 size, u32 address)
{
  if (memory < APP_LINEAR_START || memory >= APP_LINEAR_END || size > APP_LINEAR_END - memory ||
      address < APP_SECOND_START || address >= APP_SECOND_END || size > APP_SECOND_END - address ||
      // Otherwise, the same byte could be in two places of the L1 cache.
      (memory ^ address) % SECTION_SIZE != 0 || !IsMapped(memory, size))
  {
    return false;
  }
  SchedulerLock lock;
  if (!IsFreeRange(address, size))
    return false;
  MapLocked(address, GetPhysicalAddress(memory), size, PERMISSION_READ | PERMISSION_WRITE);
  return true;
}

bool UnmapSecond(u32 address, u32 size)
{
  if (address < APP_SECOND_START || address >= APP_SECOND_END || size > APP_SECOND_END - address)
    return false;
  Unmap(address, size);
  return true;
}

// Follows a chain through all of the memory, in an order that no cache can guess.
static u32 MeasurePicoseconds(u32 physical_address)
{
  // (The L2 cache may get two lines at once.)
  constexpr u32 STEP = 2 * LINE_SIZE;
  constexpr u32 COUNT = EXTRA_RAM_SIZE / STEP;
  Map(MEASURED_RAM, physical_address, EXTRA_RAM_SIZE, PERMISSION_READ | PERMISSION_WRITE);
  const auto link = [](u32 i) -> u32& { return *reinterpret_cast<u32*>(MEASURED_RAM + i * STEP); };
  for (u32 i = 0; i < COUNT; ++i)
    link(i) = MEASURED_RAM + i * STEP;
  // Every exchange makes one ring of two.
  u32 random = 1;
  for (u32 i = COUNT - 1; i != 0; --i)
  {
    random = random * 1664525 + 1013904223;
    const u32 other = static_cast<u32>(u64{random} * i >> 32);
    const u32 old = link(i);
    link(i) = link(other);
    link(other) = old;
  }
  const u64 start = GetTicks();
  u32 next = MEASURED_RAM;
  for (u32 i = 0; i < COUNT; ++i)
    next = *reinterpret_cast<volatile u32*>(next);
  const u64 ticks = GetTicks() - start;
  const bool is_right = next == MEASURED_RAM;
  // Nothing of this may get written back into what the memory is used for later.
  CleanAndInvalidateCaches(MEASURED_RAM, EXTRA_RAM_SIZE);
  Unmap(MEASURED_RAM, EXTRA_RAM_SIZE);
  return is_right ? static_cast<u32>(ticks * (1'000'000'000'000 / TICKS_PER_SECOND) / COUNT) : 0;
}

void MeasureMemory()
{
  const u32 main = AllocatePhysical(EXTRA_RAM_SIZE, SECTION_SIZE, true);
  if (main == 0)
    return;
  s_speed.main = MeasurePicoseconds(main);
  FreePhysical(main, EXTRA_RAM_SIZE);
  s_speed.extra = MeasurePicoseconds(EXTRA_RAM_START);
  // If it's only as quick, it's still one that the GPU and the screens don't use.
  s_extra_ram_is_free = s_speed.extra != 0 && s_speed.extra <= s_speed.main + s_speed.main / 16;
}

MemorySpeed GetMemorySpeed()
{
  return s_speed;
}

bool Protect(u32 address, u32 size, u32 permissions)
{
  if (!IsMapped(address, size))
    return false;
  SchedulerLock lock;
  for (u32 done = 0; done < size;)
  {
    const u32 at = address + done;
    const u32 entry = s_first_level[at >> 20];
    if (IsSection(entry) && (at & (SECTION_SIZE - 1)) == 0 && size - done >= SECTION_SIZE)
    {
      s_first_level[at >> 20] = MakeSection(AlignDown(entry, SECTION_SIZE), permissions);
      done += SECTION_SIZE;
    }
    else
    {
      SetPage(at, MakePage(AlignDown(GetPhysicalAddress(at), PAGE_SIZE), permissions));
      done += PAGE_SIZE;
    }
  }
  CallOnAllCores(ForgetMappings, 0, 0);
  return true;
}

static void CleanL1(u32 address, u32 size)
{
  if (size >= WHOLE_L1_SIZE)
  {
    __asm__ volatile("mcr p15, 0, %0, c7, c10, 0" : : "r"(0) : "memory");
  }
  else
  {
    for (u32 line = AlignDown(address, LINE_SIZE); line < address + size; line += LINE_SIZE)
      __asm__ volatile("mcr p15, 0, %0, c7, c10, 1" : : "r"(line) : "memory");
  }
  SyncBarrier();
}

static void CleanAndInvalidateL1(u32 address, u32 size)
{
  if (size >= WHOLE_L1_SIZE)
  {
    __asm__ volatile("mcr p15, 0, %0, c7, c14, 0" : : "r"(0) : "memory");
  }
  else
  {
    for (u32 line = AlignDown(address, LINE_SIZE); line < address + size; line += LINE_SIZE)
      __asm__ volatile("mcr p15, 0, %0, c7, c14, 1" : : "r"(line) : "memory");
  }
  SyncBarrier();
}

static void SyncL2()
{
  Register(L2_SYNC) = 0;
  while ((Register(L2_SYNC) & 1) != 0)
  {
  }
  SyncBarrier();
}

// Goes through the L2 cache's lines by physical address.
static void MaintainL2(u32 address, u32 size, u32 operation)
{
  if (!s_has_l2)
    return;
  const u32 end = address + size;
  for (u32 page = address; page < end; page = AlignDown(page, PAGE_SIZE) + PAGE_SIZE)
  {
    const u32 physical = GetPhysicalAddress(page);
    if (physical == 0)
      continue;
    const u32 page_end = AlignDown(page, PAGE_SIZE) + PAGE_SIZE;
    const u32 length = (end < page_end ? end : page_end) - page;
    for (u32 line = AlignDown(physical, LINE_SIZE); line < physical + length; line += LINE_SIZE)
      Register(operation) = line;
  }
  SyncL2();
}

void CleanCaches(u32 address, u32 size)
{
  if (size == 0)
    return;
  CallOnAllCores(CleanL1, address, size);
  MaintainL2(address, size, L2_CLEAN_LINE);
}

void CleanAndInvalidateCaches(u32 address, u32 size)
{
  if (size == 0)
    return;
  CallOnAllCores(CleanAndInvalidateL1, address, size);
  MaintainL2(address, size, L2_CLEAN_AND_INVALIDATE_LINE);
}

static void InvalidateL1(u32 address, u32 size)
{
  for (u32 line = address; line < address + size; line += LINE_SIZE)
    __asm__ volatile("mcr p15, 0, %0, c7, c6, 1" : : "r"(line) : "memory");
  SyncBarrier();
}

void InvalidateCaches(u32 address, u32 size)
{
  const u32 start = AlignUp(address, LINE_SIZE);
  const u32 end = AlignDown(address + size, LINE_SIZE);
  if (size == 0)
    return;
  if (start != address)
    CleanAndInvalidateCaches(AlignDown(address, LINE_SIZE), LINE_SIZE);
  if (end != address + size)
    CleanAndInvalidateCaches(end, LINE_SIZE);
  if (start >= end)
    return;
  CallOnAllCores(InvalidateL1, start, end - start);
  MaintainL2(start, end - start, L2_INVALIDATE_LINE);
}

void CleanForCode(u32 address, u32 size)
{
  CleanL1(address, size);
  __asm__ volatile("mcr p15, 0, %0, c7, c5, 0" : : "r"(0) : "memory");
  SyncBarrier();
  FlushPrefetchBuffer();
}

void CleanAllCaches()
{
  CallOnAllCores(CleanL1, 0, WHOLE_L1_SIZE);
  if (!s_has_l2)
    return;
  Register(L2_CLEAN_WAYS) = L2_ALL_WAYS;
  while ((Register(L2_CLEAN_WAYS) & L2_ALL_WAYS) != 0)
  {
  }
  SyncL2();
}

bool InitL2Cache()
{
  // The times are those of the 3DS's own system. The rest is what Cemu3DS has found to be the
  // fastest on a New 3DS: the cache also keeps what was only written, and when something is
  // missing, it fetches two lines at once and the next ones ahead.
  Register(L2_CONTROL) = 0;
  SyncBarrier();
  Register(L2_AUXILIARY) = 0x32090000;
  Register(L2_TAG_LATENCY) = 0x111;
  Register(L2_DATA_LATENCY) = 0x221;
  Register(L2_PREFETCH) = 0x74800000;
  Register(L2_INVALIDATE_WAYS) = L2_ALL_WAYS;
  while ((Register(L2_INVALIDATE_WAYS) & L2_ALL_WAYS) != 0)
  {
  }
  Register(L2_SYNC) = 0;
  Register(L2_CLEAR_INTERRUPTS) = 0x1FF;
  Register(L2_CONTROL) = 1;
  SyncBarrier();
  s_has_l2 = (Register(L2_CONTROL) & 1) != 0;
  return s_has_l2;
}
}  // namespace Firm
