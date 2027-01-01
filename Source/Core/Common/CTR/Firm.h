// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// The bare metal version of Dolphin runs without the 3DS's own system, on a small one of its own
// (Source/Firm). It's the same program: this tells where it runs, and has what only that system
// can do.

#include <string>

#include "Common/CommonTypes.h"

namespace Common::CTR::Firm
{
bool IsBareMetal();

// The registers of both display controllers, for the log.
std::string DescribeDisplays();

// Gets memory for code at this address, for example right behind the program. Both numbers have to
// be multiples of 4096.
bool AllocateCode(u8* address, size_t size);

// The sound hardware plays two buffers again and again, one for each side, with 16-bit samples.
// They have to be in linear memory. The size is in bytes, for one of them.
bool StartSound(const s16* left, const s16* right, u32 size, u32 sample_rate);
void StopSound();
// 0-0x8000
void SetSoundVolume(u32 volume);
// How many bytes of each buffer have been played in this round.
u32 GetSoundPosition();
}  // namespace Common::CTR::Firm
