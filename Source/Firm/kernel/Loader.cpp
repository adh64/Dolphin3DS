// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Loader.h"

#include <algorithm>
#include <cstring>

#include "Files.h"
#include "Memory.h"

namespace Firm
{
struct ElfHeader
{
  u32 magic;
  u8 kind[12];
  u16 type;
  u16 machine;
  u32 version;
  u32 entry;
  u32 segments_offset;
  u32 sections_offset;
  u32 flags;
  u16 header_size;
  u16 segment_size;
  u16 segment_count;
};

struct ElfSegment
{
  u32 type;
  u32 offset;
  u32 address;
  u32 physical_address;
  u32 file_size;
  u32 memory_size;
  u32 flags;
  u32 alignment;
};

constexpr u32 ELF_MAGIC = 0x464C457F;
constexpr u32 SEGMENT_LOAD = 1;
constexpr u32 SEGMENT_EXECUTE = 1;
constexpr u32 SEGMENT_WRITE = 2;

// make-firm.py puts this in front of the RomFS image.
struct RomFsFile
{
  u32 magic;
  u32 size;
};
constexpr u32 ROMFS_MAGIC = 0x53464D52;

// Words in libctru's start code that tell a program about what started it.
constexpr u32 APP_RUN_FLAGS = APP_START + 0x1C;
constexpr u32 RUN_FLAG_NO_HOME_MENU = 1;

// The largest part of the FCRAM that the files of the .firm can take up.
constexpr u32 FILES_SIZE = 0x4000000;
static_assert(APP_FILE + FILES_SIZE <= APP_IMAGE_OFFSET);

static u32 ToLinear(u32 physical_address)
{
  return physical_address - FCRAM_START + APP_LINEAR_START;
}

u32 LoadApp()
{
  constexpr u32 READ_WRITE = PERMISSION_READ | PERMISSION_WRITE;
  ReservePhysical(APP_FILE, FILES_SIZE);
  Map(ToLinear(APP_FILE), APP_FILE, FILES_SIZE, READ_WRITE);

  const u32 file = ToLinear(APP_FILE);
  const ElfHeader& header = *reinterpret_cast<const ElfHeader*>(file);
  const ElfSegment* const segments =
      reinterpret_cast<const ElfSegment*>(file + header.segments_offset);
  if (header.magic != ELF_MAGIC || header.segment_size != sizeof(ElfSegment))
    return 0;
  u32 end = APP_START;
  for (u32 i = 0; i < header.segment_count; ++i)
  {
    const ElfSegment& segment = segments[i];
    if (segment.type != SEGMENT_LOAD || segment.memory_size == 0)
      continue;
    if (segment.address < APP_START || segment.address % PAGE_SIZE != 0 ||
        segment.address + segment.memory_size > APP_HEAP_START)
    {
      return 0;
    }
    const u32 size = AlignUp(segment.memory_size, PAGE_SIZE);
    const u32 physical = segment.address + APP_IMAGE_OFFSET;
    ReservePhysical(physical, size);
    Map(ToLinear(physical), physical, size, READ_WRITE);
    u8* const to = reinterpret_cast<u8*>(ToLinear(physical));
    std::memcpy(to, reinterpret_cast<const u8*>(file + segment.offset), segment.file_size);
    std::memset(to + segment.file_size, 0, size - segment.file_size);
    if (segment.address == APP_START)
      Register(ToLinear(APP_RUN_FLAGS + APP_IMAGE_OFFSET)) = RUN_FLAG_NO_HOME_MENU;
    Unmap(ToLinear(physical), size);
    Map(segment.address, physical, size,
        PERMISSION_READ | ((segment.flags & SEGMENT_WRITE) != 0 ? PERMISSION_WRITE : 0) |
            ((segment.flags & SEGMENT_EXECUTE) != 0 ? PERMISSION_EXECUTE : 0));
    end = std::max(end, segment.address + size);
  }
  // Where code and data share a section, it's worth more to need only one entry of the TLB for all
  // of it than to keep them apart.
  JoinIntoSections(APP_START, end - APP_START);

  // The RomFS image goes right below the app, so that there's one large piece of free memory.
  const RomFsFile& romfs = *reinterpret_cast<const RomFsFile*>(ToLinear(ROMFS_FILE));
  if (romfs.magic != ROMFS_MAGIC || romfs.size > FILES_SIZE - (ROMFS_FILE - APP_FILE) - 0x200)
    return 0;
  const u32 romfs_size = AlignUp(romfs.size, PAGE_SIZE);
  const u32 romfs_address = APP_START + APP_IMAGE_OFFSET - romfs_size;
  ReservePhysical(romfs_address, romfs_size);
  Map(ToLinear(romfs_address), romfs_address, romfs_size, READ_WRITE);
  std::memcpy(reinterpret_cast<void*>(ToLinear(romfs_address)),
              reinterpret_cast<const u8*>(&romfs) + 0x200, romfs.size);
  SetRomFs(romfs_address, romfs.size);

  const u32 entry = header.entry;
  CleanAllCaches();
  Unmap(ToLinear(APP_FILE), FILES_SIZE);
  FreePhysical(APP_FILE, FILES_SIZE);
  return entry;
}
}  // namespace Firm
