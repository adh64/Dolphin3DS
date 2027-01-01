// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Clock.h"

#include "Time.h"

#include "arm11/drivers/mcu.h"

namespace Firm
{
constexpr u32 DAYS_FROM_1900_TO_2000 = 36524;
constexpr u32 SECONDS_PER_DAY = 86400;

static u32 s_start_seconds;  // Since 2000, when the kernel's own counter was 0.

// Since 1 January 2000. The months are 1 to 12 and the days 1 to 31.
static u32 GetDays(u32 year, u32 month, u32 day)
{
  static constexpr u16 DAYS_BEFORE[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
  const u32 years = year - 2000;
  u32 days = years * 365 + (years + 3) / 4 + DAYS_BEFORE[month - 1] + day - 1;
  // (2100 is beyond what the clock can show.)
  if (month > 2 && years % 4 == 0)
    ++days;
  return days;
}

static u32 FromDigits(u8 value)
{
  return (value >> 4) * 10 + (value & 15);
}

// One of the two slots for the time: milliseconds since 1900, the tick they belong to, the ticks
// per second, and a correction.
static void WriteTime(u32 slot)
{
  const u64 milliseconds =
      (static_cast<u64>(DAYS_FROM_1900_TO_2000) * SECONDS_PER_DAY + s_start_seconds) * 1000;
  Register<u64>(slot) = milliseconds;
  Register<u64>(slot + 8) = 0;
  Register<u64>(slot + 16) = TICKS_PER_SECOND;
  Register<u64>(slot + 24) = 0;
}

void InitSharedPages()
{
  for (u32 i = 0; i < 2 * PAGE_SIZE; i += sizeof(u32))
    Register(CONFIG_PAGE + i) = 0;

  constexpr u32 VERSION = 2u << 24 | 58u << 16;  // The newest one that programs know.
  Register(CONFIG_PAGE + 0x00) = VERSION;
  Register(CONFIG_PAGE + 0x10) = 2;
  Register(CONFIG_PAGE + 0x14) = 1;  // A retail console.
  Register(CONFIG_PAGE + 0x30) = 6;  // A New 3DS mode, as for programs with more memory.
  // How much memory there is for programs, and for the rest of a system that we don't have.
  Register(CONFIG_PAGE + 0x40) = FCRAM_SIZE;
  Register(CONFIG_PAGE + 0x44) = 0;
  Register(CONFIG_PAGE + 0x48) = 0;
  Register(CONFIG_PAGE + 0x60) = VERSION;

  Register<u8>(SHARED_PAGE + 4) = 1;  // A retail console.
  WriteTime(SHARED_PAGE + 0x20);
  WriteTime(SHARED_PAGE + 0x40);
}

void ReadClock()
{
  u8 digits[7];
  if (!MCU_readRegArray(MCU_REG_RTC_SEC, digits, sizeof(digits)))
    return;
  const u32 second = FromDigits(digits[0]);
  const u32 minute = FromDigits(digits[1]);
  const u32 hour = FromDigits(digits[2]);
  const u32 day = FromDigits(digits[4]);
  const u32 month = FromDigits(digits[5]);
  const u32 year = 2000 + FromDigits(digits[6]);
  if (second > 59 || minute > 59 || hour > 23 || day < 1 || day > 31 || month < 1 || month > 12)
    return;
  const u32 now = GetDays(year, month, day) * SECONDS_PER_DAY + hour * 3600 + minute * 60 + second;
  s_start_seconds = now - static_cast<u32>(GetTicks() / TICKS_PER_SECOND);
  // Programs read the slot that the count's lowest bit names. The other one comes first.
  WriteTime(SHARED_PAGE + 0x20);
  MemoryBarrier();
  WriteTime(SHARED_PAGE + 0x40);
}

u32 GetFatTime()
{
  const u32 seconds = s_start_seconds + static_cast<u32>(GetTicks() / TICKS_PER_SECOND);
  const u32 days = seconds / SECONDS_PER_DAY;
  const u32 in_day = seconds % SECONDS_PER_DAY;
  u32 year = 2000;
  while (GetDays(year + 1, 1, 1) <= days)
    ++year;
  u32 month = 1;
  while (month < 12 && GetDays(year, month + 1, 1) <= days)
    ++month;
  const u32 day = days - GetDays(year, month, 1) + 1;
  const u32 date = (year - 1980) << 9 | month << 5 | day;
  return date << 16 | (in_day / 3600) << 11 | (in_day / 60 % 60) << 5 | in_day % 60 / 2;
}

u64 GetMillisecondsFromFatTime(u32 time)
{
  const u32 date = time >> 16;
  const u32 year = 1980 + (date >> 9);
  const u32 month = date >> 5 & 15;
  const u32 day = date & 31;
  if (year < 2000 || month < 1 || month > 12 || day < 1)
    return 0;
  const u32 seconds = GetDays(year, month, day) * SECONDS_PER_DAY + (time >> 11 & 31) * 3600 +
                      (time >> 5 & 63) * 60 + (time & 31) * 2;
  return static_cast<u64>(seconds) * 1000;
}
}  // namespace Firm
