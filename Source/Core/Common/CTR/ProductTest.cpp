// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Common/CTR/ProductTest.h"

#include <fmt/format.h>

#include "Common/CommonTypes.h"

// Where the program's code starts (3dsx.ld).
extern "C" const u8 __start__[];

namespace Common::CTR
{
namespace
{
// Returns how many of the products were wrong. Each round reads from another page and another line,
// which most likely are in none of the caches. DISTANCE is the number of instructions in between.
template <int DISTANCE>
u32 CountLostProducts(u32 rounds)
{
  constexpr u32 STEP = 4096 + 32;
  constexpr u32 SIZE = 0x400000;  // less than there is
  u32 position = 0, lost = 0;
  for (u32 i = 0; i < rounds; ++i)
  {
    position = (position + STEP) % SIZE;
    const u32 a = i * 0x9E3779B1u >> 15, b = 56;
    // Shifts and sums don't get lost.
    const u32 expected = (a << 6) - (a << 3);
    u32 result = ~expected;
    u32 loaded;
    asm volatile(
        "ldr %[loaded], [%[place]]\n"
        ".rept %c[distance]\n"
        "nop\n"
        ".endr\n"
        "mul %[result], %[a], %[b]\n"
        : [loaded] "=&r"(loaded), [result] "+&r"(result)
        : [place] "r"(__start__ + position), [a] "r"(a), [b] "r"(b), [distance] "i"(DISTANCE)
        : "memory");
    lost += result != expected;
  }
  return lost;
}
}  // namespace

std::string DescribeLostProducts()
{
  constexpr u32 ROUNDS = 2000;
  return fmt::format("{}, {} and {} of {} got lost with 0, 1 and 2 instructions in between",
                     CountLostProducts<0>(ROUNDS), CountLostProducts<1>(ROUNDS),
                     CountLostProducts<2>(ROUNDS), ROUNDS);
}
}  // namespace Common::CTR
