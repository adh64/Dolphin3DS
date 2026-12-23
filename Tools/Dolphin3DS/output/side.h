// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <memory>

#include "Common/CommonTypes.h"

// The sources of sound, in the order in which they're mixed.
enum Source : u32
{
  GAME,
  STREAM,  // music that's played straight from the disc
  WII_REMOTES,
  PORTAL = WII_REMOTES + 4,
  ACHIEVEMENT,
  GBAS,
  NUM_SOURCES = GBAS + 4,
};

// A mixer: today's, or the one from before the port.
class Side
{
public:
  virtual ~Side() = default;
  // Pairs of samples, for the left and the right.
  virtual void Push(u32 source, const s16* samples, std::size_t num_pairs) = 0;
  virtual void SetVolume(u32 source, u32 left, u32 right) = 0;
  virtual void Mix(s16* samples, std::size_t num_pairs) = 0;
};

constexpr u32 OUTPUT_RATE = 48000;
// The usual sample rates of the sources.
constexpr u32 SAMPLE_RATES[NUM_SOURCES] = {32000, 48000, 3000,  3000,  3000,  3000,
                                           8000,  44100, 65536, 65536, 65536, 65536};

std::unique_ptr<Side> MakeNewSide();
std::unique_ptr<Side> MakeOriginalSide();
