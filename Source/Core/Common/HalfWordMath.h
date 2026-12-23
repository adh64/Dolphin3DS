// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The few operations on 16-bit samples that nearly all of the sound mixing consists of. ARM CPUs
// have instructions for them, which compilers don't find by themselves.

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>

#if defined(__ARM_FEATURE_SIMD32) && defined(__ARM_FEATURE_DSP) && defined(__ARM_FEATURE_SAT)
#include <arm_acle.h>
#define HAVE_ARM_HALF_WORD_MATH
#endif

#include "Common/CommonTypes.h"

namespace Common
{
inline s16 ClampS16(s32 value)
{
#ifdef HAVE_ARM_HALF_WORD_MATH
  return static_cast<s16>(__ssat(value, 16));
#else
  return static_cast<s16>(std::clamp(value, -0x8000, 0x7fff));
#endif
}

// (a * b) >> 16, with all bits of the product.
inline s32 MultiplyHigh(s32 a, s16 b)
{
#ifdef HAVE_ARM_HALF_WORD_MATH
  return __smlawb(a, b, 0);
#else
  return static_cast<s32>((static_cast<s64>(a) * b) >> 16);
#endif
}

// sum + ((a * b) >> 16), with all bits of the product.
inline s32 AddMultiplyHigh(s32 sum, s32 a, s16 b)
{
#ifdef HAVE_ARM_HALF_WORD_MATH
  return __smlawb(a, b, sum);
#else
  return sum + MultiplyHigh(a, b);
#endif
}

// Two s16 values in one register.
class HalfWordPair
{
public:
  HalfWordPair(s16 first, s16 second)
      : m_value{static_cast<u16>(first) | (static_cast<u32>(second) << 16)}
  {
  }

  static HalfWordPair Load(const s16* values)
  {
#ifdef HAVE_ARM_HALF_WORD_MATH
    u32 value;
    std::memcpy(&value, values, sizeof(value));
    return HalfWordPair(value);
#else
    return HalfWordPair(values[0], values[1]);
#endif
  }

  s16 First() const { return static_cast<s16>(m_value); }
  s16 Second() const { return static_cast<s16>(m_value >> 16); }

  // sum + First() * other.First() + Second() * other.Second(), with 32 bits, wrapping around.
  s32 AddProducts(s32 sum, HalfWordPair other) const
  {
#ifdef HAVE_ARM_HALF_WORD_MATH
    return __smlad(m_value, other.m_value, sum);
#else
    return static_cast<s32>(static_cast<u32>(sum) + static_cast<u32>(First() * other.First()) +
                            static_cast<u32>(Second() * other.Second()));
#endif
  }

  // The same with all bits.
  s64 AddProducts(s64 sum, HalfWordPair other) const
  {
#ifdef HAVE_ARM_HALF_WORD_MATH
    return __smlald(m_value, other.m_value, sum);
#else
    return sum + static_cast<s64>(First() * other.First()) + Second() * other.Second();
#endif
  }

private:
  explicit HalfWordPair(u32 value) : m_value{value} {}

  u32 m_value;
};
}  // namespace Common
