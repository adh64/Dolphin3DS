// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/PowerPC/JitArm11/KnownLoops.h"

#include <array>
#include <span>

namespace
{
// 2^52 + 2^31: helps to convert integers.
constexpr double INTEGER_BIAS = 4503601774854144.0;

constexpr std::array KNOWN_LOOPS{
    KnownLoop{
        .kind = KnownLoop::Kind::WiiReverb,
        .first_instruction = 0x7C892378,  // mr r9, r4
        .first_index = 48,
        .num_instructions = 323,
        .checksum = 0x0AAFD226,
        .constants = {{{46, INTEGER_BIAS}, {113, 0.0}}},
        .cycles = {.round = 443, .pre_delay = 20, .inputs = 18, .outputs = 21},
    },
    KnownLoop{
        .kind = KnownLoop::Kind::GameCubeReverb,
        .first_instruction = 0xFDA06090,  // fmr f13, f12
        .first_index = 83,
        .num_instructions = 185,
        .checksum = 0xBF3B9024,
        .constants = {{{21, INTEGER_BIAS}}},
        .cycles = {.round = 80, .pre_delay = 9},
    },
    KnownLoop{
        .kind = KnownLoop::Kind::GameCubeCrosstalk,
        .first_instruction = 0x11253420,  // ps_merge00 f9, f5, f6
        .first_index = 38,
        .num_instructions = 77,
        .checksum = 0xC73CAA92,
        .constants = {{{3, INTEGER_BIAS}}},
        .cycles = {.round = 39},
    },
    // (Nothing before the loop matters for this one.)
    KnownLoop{
        .kind = KnownLoop::Kind::TableSearch,
        .first_instruction = 0x801F0000,  // lwz r0, 0(r31)
        .first_index = 0,
        .num_instructions = 10,
        .checksum = 0xB157C7B2,
        .constants = {},
        .cycles = {.round = 8},
    },
};
}  // namespace

std::span<const KnownLoop> GetKnownLoops()
{
  return KNOWN_LOOPS;
}
