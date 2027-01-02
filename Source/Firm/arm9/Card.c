// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Card.h"

#include "arm9/drivers/ndma.h"
#include "arm9/drivers/timer.h"
#include "drivers/cache.h"
#include "drivers/mmc/sdmmc.h"
#include "drivers/tmio.h"

#define DMA_CHANNEL 5
// What one command of the card can move.
#define MAX_COUNT 0xFFFF

bool InitializeCard(void)
{
  // The controller needs a moment to see the card.
  for (int tries = 0; !TMIO_cardDetected(); ++tries)
  {
    if (tries == 5)
      return false;
    TIMER_sleepMs(2);
  }
  return SDMMC_init(SDMMC_DEV_CARD) == SDMMC_ERR_NONE;
}

bool IsCardWriteProtected(void)
{
  return (SDMMC_getDiskStatus(SDMMC_DEV_CARD) & 4) != 0;
}

uint32_t GetCardSectors(void)
{
  return SDMMC_getSectors(SDMMC_DEV_CARD);
}

static NdmaCh* StartDma(u32 from, u32 to, u32 steps)
{
  NdmaCh* const channel = getNdmaChRegs(DMA_CHANNEL);
  channel->sad = from;
  channel->dad = to;
  channel->wcnt = SECTOR_SIZE / 4;
  channel->bcnt = NDMA_FASTEST;
  channel->cnt = NDMA_EN | NDMA_START_TMIO3 | NDMA_REPEAT_MODE | NDMA_BURST(64 / 4) | steps;
  return channel;
}

bool ReadCard(void* buffer, uint32_t sector, uint32_t count)
{
  // (This processor never reads ahead, so doing it before the transfer is enough.)
  flushDCacheRange(buffer, SECTOR_SIZE * count);
  NdmaCh* const channel =
      StartDma((u32)getTmioFifo(getTmioRegs(1)), (u32)buffer, NDMA_SAD_FIX | NDMA_DAD_INC);
  bool is_ok = true;
  while (is_ok && count != 0)
  {
    const u32 part = count < MAX_COUNT ? count : MAX_COUNT;
    is_ok = SDMMC_readSectors(SDMMC_DEV_CARD, sector, NULL, (u16)part) == SDMMC_ERR_NONE;
    sector += part;
    count -= part;
  }
  channel->cnt = 0;
  return is_ok;
}

bool WriteCard(const void* buffer, uint32_t sector, uint32_t count)
{
  flushDCacheRange(buffer, SECTOR_SIZE * count);
  NdmaCh* const channel =
      StartDma((u32)buffer, (u32)getTmioFifo(getTmioRegs(1)), NDMA_SAD_INC | NDMA_DAD_FIX);
  bool is_ok = true;
  while (is_ok && count != 0)
  {
    const u32 part = count < MAX_COUNT ? count : MAX_COUNT;
    is_ok = SDMMC_writeSectors(SDMMC_DEV_CARD, sector, NULL, (u16)part) == SDMMC_ERR_NONE;
    sector += part;
    count -= part;
  }
  channel->cnt = 0;
  // libn3ds does this, too: the DMA controller may still be busy with the last words.
  (void)*(const vu8*)buffer;
  return is_ok;
}
