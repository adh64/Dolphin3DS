// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

#include "Layout.h"

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s8 = std::int8_t;
using s16 = std::int16_t;
using s32 = std::int32_t;
using s64 = std::int64_t;

namespace Firm
{
constexpr u32 NUM_CORES = 4;
constexpr u32 PAGE_SIZE = 0x1000;
constexpr u32 SECTION_SIZE = 0x100000;
constexpr u32 LINE_SIZE = 32;
constexpr u32 INTERRUPTS_OFF = 0x80;

constexpr u32 AlignUp(u32 value, u32 alignment)
{
  return (value + alignment - 1) & ~(alignment - 1);
}

constexpr u32 AlignDown(u32 value, u32 alignment)
{
  return value & ~(alignment - 1);
}

template <typename T = u32>
inline volatile T& Register(u32 address)
{
  return *reinterpret_cast<volatile T*>(address);
}

inline u32 GetCore()
{
  u32 id;
  __asm__("mrc p15, 0, %0, c0, c0, 5" : "=r"(id));
  return id & 3;
}

inline u32 DisableInterrupts()
{
  u32 state;
  __asm__ volatile("mrs %0, cpsr\n\tcpsid i" : "=r"(state) : : "memory");
  return state;
}

inline void RestoreInterrupts(u32 state)
{
  __asm__ volatile("msr cpsr_c, %0" : : "r"(state) : "memory");
}

inline void EnableInterrupts()
{
  __asm__ volatile("cpsie i" : : : "memory");
}

// Waits until all earlier accesses are finished.
inline void SyncBarrier()
{
  __asm__ volatile("mcr p15, 0, %0, c7, c10, 4" : : "r"(0) : "memory");
}

// The other cores see earlier accesses before later ones.
inline void MemoryBarrier()
{
  __asm__ volatile("mcr p15, 0, %0, c7, c10, 5" : : "r"(0) : "memory");
}

inline void FlushPrefetchBuffer()
{
  __asm__ volatile("mcr p15, 0, %0, c7, c5, 4" : : "r"(0) : "memory");
}

inline void WaitForInterrupt()
{
  __asm__ volatile("wfi" : : : "memory");
}

inline u32 LoadExclusive(volatile u32* address)
{
  u32 value;
  __asm__ volatile("ldrex %0, %1" : "=r"(value) : "Q"(*address));
  return value;
}

// 0 if it worked.
inline u32 StoreExclusive(volatile u32* address, u32 value)
{
  u32 failed;
  __asm__ volatile("strex %0, %2, %1" : "=&r"(failed), "=Q"(*address) : "r"(value));
  return failed;
}

inline u32 AtomicOr(volatile u32* address, u32 bits)
{
  u32 old;
  do
  {
    old = LoadExclusive(address);
  } while (StoreExclusive(address, old | bits) != 0);
  return old;
}

inline u32 AtomicExchange(volatile u32* address, u32 value)
{
  u32 old;
  do
  {
    old = LoadExclusive(address);
  } while (StoreExclusive(address, value) != 0);
  return old;
}

inline void AtomicAnd(volatile u32* address, u32 bits)
{
  u32 old;
  do
  {
    old = LoadExclusive(address);
  } while (StoreExclusive(address, old & bits) != 0);
}

// Busy waiting, also before there is a timer. At least this many CPU cycles.
inline void WaitCycles(u32 cycles)
{
  __asm__ volatile("1: subs %0, %0, #2\n\tnop\n\tbhi 1b" : "+r"(cycles) : : "cc", "memory");
}
}  // namespace Firm
