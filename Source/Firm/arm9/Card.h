// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <stdbool.h>
#include <stdint.h>

#define SECTOR_SIZE 512

// The SD card itself (Card.c). The buffers are in whole words, and `count` isn't 0.
bool InitializeCard(void);
bool IsCardWriteProtected(void);
uint32_t GetCardSectors(void);
bool ReadCard(void* buffer, uint32_t sector, uint32_t count);
bool WriteCard(const void* buffer, uint32_t sector, uint32_t count);

// Looks for free space while there's nothing else to do (FreeSpace.c).
void StartLookingForSpace(void* file_system);
// Takes a few milliseconds at most. Returns false if there's nothing left to do.
bool LookForSpace(void);
