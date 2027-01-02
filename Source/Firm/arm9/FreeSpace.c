// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// For each new file, FatFs has to find free space on the card. It starts where it found some the
// last time, or for the first one at the beginning, unless the card knows better. On a large card
// that's well filled, getting past everything that's there takes seconds. So the search goes on
// while there's nothing else to do, before somebody needs the result.
//
// The result is only a hint for FatFs, which still looks at the place itself.

#include <stddef.h>

#include "ff.h"

#include "Card.h"

#define PART_SECTORS 64
#define ENTRIES_PER_SECTOR (SECTOR_SIZE / 4)
#define ENTRY_MASK 0x0FFFFFFF

static FATFS* s_file_system;
static DWORD s_next;
static DWORD s_expected_hint;
static bool s_is_done;
static uint32_t s_part[PART_SECTORS * ENTRIES_PER_SECTOR] __attribute__((aligned(32)));

void StartLookingForSpace(void* file_system)
{
  s_file_system = (FATFS*)file_system;
  s_expected_hint = s_file_system->last_clst;
  s_next = s_expected_hint + 1;
  if (s_expected_hint < 2 || s_next >= s_file_system->n_fatent)
    s_next = 2;
  // (The entries of the others have another size. Such cards are small.)
  s_is_done = s_file_system->fs_type != FS_FAT32;
}

bool LookForSpace(void)
{
  FATFS* const fs = s_file_system;
  if (!fs || fs->fs_type != FS_FAT32)
    return false;
  // FatFs has used some meanwhile.
  if (fs->last_clst != s_expected_hint)
    StartLookingForSpace(fs);
  if (s_is_done)
    return false;
  s_is_done = s_next >= fs->n_fatent;
  if (s_is_done)
    return false;

  const DWORD first_sector = s_next / ENTRIES_PER_SECTOR;
  DWORD count = fs->fsize - first_sector;
  if (count > PART_SECTORS)
    count = PART_SECTORS;
  if (!ReadCard(s_part, fs->fatbase + first_sector, count))
  {
    s_is_done = true;
    return false;
  }
  const DWORD first = first_sector * ENTRIES_PER_SECTOR;
  DWORD end = first + count * ENTRIES_PER_SECTOR;
  if (end > fs->n_fatent)
    end = fs->n_fatent;
  const uint32_t* entry = &s_part[s_next - first];
  const uint32_t* const last = &s_part[end - first];
  while (entry != last && (*entry & ENTRY_MASK) != 0)
    ++entry;
  s_next = first + (DWORD)(entry - s_part);
  // FatFs starts behind this one.
  fs->last_clst = s_expected_hint = s_next - 1;
  s_is_done = entry != last;
  return !s_is_done;
}
