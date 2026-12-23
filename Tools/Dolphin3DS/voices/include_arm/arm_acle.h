// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The ARM instructions that Common/HalfWordMath.h uses, written out as the ARM manual describes
// them.
#pragma once
#include <cstdint>
inline int32_t __ssat(int32_t x, int bits)
{
  const int32_t max = (1 << (bits - 1)) - 1;
  return x > max ? max : x < -max - 1 ? -max - 1 : x;
}
inline int32_t __smlawb(int32_t a, int32_t b, int32_t c)
{
  return int32_t(uint32_t(c) + uint32_t((int64_t(a) * int16_t(b)) >> 16));
}
inline int32_t __smlad(uint32_t x, uint32_t y, int32_t z)
{
  return int32_t(uint32_t(z) + uint32_t(int32_t(int16_t(x)) * int16_t(y)) +
                 uint32_t(int32_t(int16_t(x >> 16)) * int16_t(y >> 16)));
}
inline int64_t __smlald(uint32_t x, uint32_t y, int64_t z)
{
  return z + int64_t(int16_t(x)) * int16_t(y) + int64_t(int16_t(x >> 16)) * int16_t(y >> 16);
}
