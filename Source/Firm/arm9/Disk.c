// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// What FatFs reads and writes. It asks for the tables of the file system sector by sector, and the
// card needs about half a millisecond for each request, however short it is. So if it goes through
// one of them in order, it gets the next ones from memory.

#include <string.h>

#include "ff.h"

#include "diskio.h"

#include "Card.h"

#define LINE_SECTORS 64
#define NUM_LINES 4
#define NO_SECTOR 0xFFFFFFFF

typedef struct
{
  uint32_t start;  // NO_SECTOR: nothing in it.
  uint32_t last_use;
} Line;

static Line s_lines[NUM_LINES];
static uint8_t s_data[NUM_LINES][LINE_SECTORS * SECTOR_SIZE] __attribute__((aligned(32)));
static uint8_t s_bounce_buffer[16 * SECTOR_SIZE] __attribute__((aligned(32)));
static uint32_t s_uses;
static uint32_t s_last_sector = NO_SECTOR;
static bool s_is_ready;

DSTATUS disk_status(BYTE drive)
{
  (void)drive;
  return !s_is_ready ? STA_NOINIT : IsCardWriteProtected() ? STA_PROTECT : 0;
}

DSTATUS disk_initialize(BYTE drive)
{
  for (uint32_t i = 0; i < NUM_LINES; ++i)
    s_lines[i].start = NO_SECTOR;
  s_last_sector = NO_SECTOR;
  s_is_ready = InitializeCard();
  return disk_status(drive);
}

static uint8_t* FindSector(uint32_t sector)
{
  for (uint32_t i = 0; i < NUM_LINES; ++i)
  {
    if (s_lines[i].start == NO_SECTOR || sector - s_lines[i].start >= LINE_SECTORS)
      continue;
    s_lines[i].last_use = ++s_uses;
    return &s_data[i][(sector - s_lines[i].start) * SECTOR_SIZE];
  }
  return NULL;
}

static bool LoadLine(uint32_t sector)
{
  const uint32_t start = sector - sector % LINE_SECTORS;
  if (start + LINE_SECTORS > GetCardSectors())
    return false;
  uint32_t oldest = 0;
  for (uint32_t i = 1; i < NUM_LINES; ++i)
  {
    if (s_lines[i].last_use < s_lines[oldest].last_use)
      oldest = i;
  }
  s_lines[oldest].start = NO_SECTOR;
  if (!ReadCard(s_data[oldest], start, LINE_SECTORS))
    return false;
  s_lines[oldest].start = start;
  return true;
}

static bool ReadDirectly(BYTE* buffer, uint32_t sector, uint32_t count)
{
  if ((uintptr_t)buffer % 4 == 0)
    return ReadCard(buffer, sector, count);
  while (count != 0)
  {
    const uint32_t part = count < 16 ? count : 16;
    if (!ReadCard(s_bounce_buffer, sector, part))
      return false;
    memcpy(buffer, s_bounce_buffer, part * SECTOR_SIZE);
    buffer += part * SECTOR_SIZE;
    sector += part;
    count -= part;
  }
  return true;
}

DRESULT disk_read(BYTE drive, BYTE* buffer, LBA_t sector, UINT count)
{
  (void)drive;
  if (count != 1)
    return ReadDirectly(buffer, sector, count) ? RES_OK : RES_ERROR;

  const bool is_next = sector == s_last_sector + 1;
  s_last_sector = sector;
  const uint8_t* data = FindSector(sector);
  if (!data && is_next && LoadLine(sector))
    data = FindSector(sector);
  if (!data)
    return ReadDirectly(buffer, sector, 1) ? RES_OK : RES_ERROR;
  memcpy(buffer, data, SECTOR_SIZE);
  return RES_OK;
}

static bool WriteDirectly(const BYTE* buffer, uint32_t sector, uint32_t count)
{
  if ((uintptr_t)buffer % 4 == 0)
    return WriteCard(buffer, sector, count);
  while (count != 0)
  {
    const uint32_t part = count < 16 ? count : 16;
    memcpy(s_bounce_buffer, buffer, part * SECTOR_SIZE);
    if (!WriteCard(s_bounce_buffer, sector, part))
      return false;
    buffer += part * SECTOR_SIZE;
    sector += part;
    count -= part;
  }
  return true;
}

DRESULT disk_write(BYTE drive, const BYTE* buffer, LBA_t sector, UINT count)
{
  (void)drive;
  const bool is_ok = WriteDirectly(buffer, sector, count);
  for (uint32_t i = 0; i < NUM_LINES; ++i)
  {
    Line* const line = &s_lines[i];
    if (line->start == NO_SECTOR || line->start >= sector + count ||
        line->start + LINE_SECTORS <= sector)
    {
      continue;
    }
    // (After a failure, nobody knows what the card has there.)
    if (is_ok && count == 1)
      memcpy(&s_data[i][(sector - line->start) * SECTOR_SIZE], buffer, SECTOR_SIZE);
    else
      line->start = NO_SECTOR;
  }
  return is_ok ? RES_OK : RES_ERROR;
}

DRESULT disk_ioctl(BYTE drive, BYTE command, void* buffer)
{
  (void)drive;
  switch (command)
  {
  case GET_SECTOR_COUNT:
    *(LBA_t*)buffer = GetCardSectors();
    return RES_OK;
  case GET_SECTOR_SIZE:
    *(WORD*)buffer = SECTOR_SIZE;
    return RES_OK;
  case GET_BLOCK_SIZE:
    *(DWORD*)buffer = 0x100;
    return RES_OK;
  case CTRL_SYNC:
  case CTRL_TRIM:
    return RES_OK;
  default:
    return RES_PARERR;
  }
}

// FatFs takes one of these for long names and another one to clear new folders, never more at the
// same time. Without the second one it would clear them sector by sector, which takes a second.
#define NUM_BLOCKS 3
#define BLOCK_SIZE 0x8000

static uint8_t s_blocks[NUM_BLOCKS][BLOCK_SIZE] __attribute__((aligned(32)));
static bool s_block_in_use[NUM_BLOCKS];

void* ff_memalloc(UINT size)
{
  for (uint32_t i = 0; size <= BLOCK_SIZE && i < NUM_BLOCKS; ++i)
  {
    if (s_block_in_use[i])
      continue;
    s_block_in_use[i] = true;
    return s_blocks[i];
  }
  return NULL;
}

void ff_memfree(void* block)
{
  for (uint32_t i = 0; i < NUM_BLOCKS; ++i)
  {
    if (block == s_blocks[i])
      s_block_in_use[i] = false;
  }
}
