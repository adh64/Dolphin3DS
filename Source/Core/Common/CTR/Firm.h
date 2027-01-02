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

// The HOME button, as one of the buttons that hidKeysHeld() tells about. Only on bare metal: the
// 3DS's own system keeps it for itself.
constexpr u32 KEY_HOME = 1u << 13;

// The registers of both display controllers, for the log.
std::string DescribeDisplays();
// How long the 3DS's two kinds of memory take, for the log.
std::string DescribeMemory();

// Gets memory for code at this address, for example right behind the program. Both numbers have to
// be multiples of 4096. If it's large and ends at a multiple of 1 MiB, its last EXTRA_MEMORY_SIZE
// bytes are in memory of the New 3DS that nothing else uses.
constexpr size_t EXTRA_MEMORY_SIZE = 0x400000;
bool AllocateCode(u8* address, size_t size);

// Makes a piece of linear memory readable and writable at a second address, too. Returns it, or
// null if that isn't possible, as on the 3DS's own system. All numbers have to be multiples of
// 4096, and those of 1 MiB are the quickest to access.
u8* MapTwice(const u8* memory, size_t size, u32 address);
// Takes such a second address back. Null is fine.
void UnmapSecond(u8* address, size_t size);

// How bright a screen's light is, 0 for the top one, 1 for the bottom one. 0 is off, 1 to 5 are the
// steps of the HOME Menu, and 6 is the brightest. Does nothing on the 3DS's own system.
constexpr u32 BRIGHTEST = 6;
void SetBrightness(u32 screen, u32 level);

// Tells the small system that the program doesn't hang. If this isn't called again in so many
// seconds, it stops everything and shows what each thread does. 0 ends that.
void SetStillRuns(u32 seconds);

// The sound hardware plays two buffers again and again, one for each side, with 16-bit samples.
// They have to be in linear memory. The size is in bytes, for one of them.
bool StartSound(const s16* left, const s16* right, u32 size, u32 sample_rate);
void StopSound();
// 0-0x8000
void SetSoundVolume(u32 volume);
// How many bytes of each buffer have been played in this round.
u32 GetSoundPosition();
}  // namespace Common::CTR::Firm
