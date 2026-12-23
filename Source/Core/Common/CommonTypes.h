// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// This header contains type definitions that are shared between the Dolphin core and
// other parts of the code. Any definitions that are only used by the core should be
// placed in "Common.h" instead.

#pragma once

#include <chrono>
#include <cstdint>

#ifdef _WIN32
#include <tchar.h>
#else
// For using Windows lock code
#define TCHAR char
#define LONG int
#endif

using u8 = std::uint8_t;
using u16 = std::uint16_t;
#ifdef __3DS__
// newlib on ARM EABI defines uint32_t as 'unsigned long'. Dolphin assumes u32 is 'unsigned int'
// (as on every other supported platform), both for overload resolution and printf-style
// formats, so pin it here. Both are 32 bits wide on the 3DS.
// Code that also needs libctru must include "Common/CTR/CTRInclude.h" instead of <3ds.h>.
using u32 = unsigned int;
static_assert(sizeof(u32) == 4);
#else
using u32 = std::uint32_t;
#endif
using u64 = std::uint64_t;

using s8 = std::int8_t;
using s16 = std::int16_t;
#ifdef __3DS__
using s32 = int;
static_assert(sizeof(s32) == 4);
#else
using s32 = std::int32_t;
#endif
using s64 = std::int64_t;

using Clock = std::chrono::steady_clock;
using TimePoint = Clock::time_point;
using DT = Clock::duration;
using DT_us = std::chrono::duration<double, std::micro>;
using DT_ms = std::chrono::duration<double, std::milli>;
using DT_s = std::chrono::duration<double, std::ratio<1>>;
