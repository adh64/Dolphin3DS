// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Loops of games that JitArm11 has code of its own for.
//
// Games come with the libraries of Nintendo's SDKs, so many have the same functions. A few of their
// loops take a large part of the 3DS's time, and code that knows what a loop is for can be many
// times as fast as code that goes along with its instructions.

#pragma once

#include <array>
#include <span>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/JitArm11/LoopJobs.h"

struct KnownLoop
{
  enum class Kind : u8
  {
    WiiReverb,
    GameCubeReverb,
    GameCubeCrosstalk,
    TableSearch,
  };

  // An instruction loads this floating point constant. (There's none if the index is 0.)
  struct Constant
  {
    u32 index = 0;
    double value = 0;
  };

  Kind kind;
  // What each round begins with.
  u32 first_instruction;
  // How many instructions there are from the function's start to that one, and to the loop's end.
  // All of them have to be the right ones: what's in the registers at the start of a round depends
  // on them.
  u32 first_index;
  u32 num_instructions;
  // See JitArm11::GetLoopChecksum().
  u32 checksum;
  std::array<Constant, 2> constants;
  LoopJobs::Cycles cycles;
};

// Generated code has the index of a loop.
std::span<const KnownLoop> GetKnownLoops();
