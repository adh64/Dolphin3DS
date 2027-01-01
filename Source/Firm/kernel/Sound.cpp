// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "Sound.h"

#include "Memory.h"

#include "arm11/drivers/csnd.h"

namespace Firm
{
constexpr u32 FULL_VOLUME = 0x8000;
constexpr u32 LEFT = 0;  // Channels.
constexpr u32 RIGHT = 1;

static u32 s_volume = FULL_VOLUME;
static u32 s_start;
static u32 s_size;

static u32 GetChannelVolume(u32 channel)
{
  return channel == LEFT ? s_volume << 16 : s_volume;
}

bool StartSound(u32 left, u32 right, u32 size, u32 rate)
{
  const u32 physical_left = GetPhysicalAddress(left);
  const u32 physical_right = GetPhysicalAddress(right);
  if (physical_left == 0 || physical_right == 0 || size == 0 || rate < 1024)
    return false;
  CSND_init();
  StopSound();
  s_start = physical_left;
  s_size = size;
  constexpr u16 FLAGS = CSND_CH_FMT_PCM16 | CSND_CH_RPT_LOOP | CSND_CH_LERP;
  const u16 speed = static_cast<u16>(CSND_SAMPLE_RATE(rate));
  const u32* const left_data = reinterpret_cast<const u32*>(physical_left);
  const u32* const right_data = reinterpret_cast<const u32*>(physical_right);
  CSND_setupCh(LEFT, speed, GetChannelVolume(LEFT), left_data, left_data, size, FLAGS);
  CSND_setupCh(RIGHT, speed, GetChannelVolume(RIGHT), right_data, right_data, size, FLAGS);
  const u32 state = DisableInterrupts();
  CSND_setChState(LEFT, true);
  CSND_setChState(RIGHT, true);
  RestoreInterrupts(state);
  return true;
}

void StopSound()
{
  CSND_stopCh(LEFT);
  CSND_stopCh(RIGHT);
  s_size = 0;
}

void SetVolume(u32 volume)
{
  s_volume = volume < FULL_VOLUME ? volume : FULL_VOLUME;
  if (s_size == 0)
    return;
  getCsndChRegs(LEFT)->vol = GetChannelVolume(LEFT);
  getCsndChRegs(RIGHT)->vol = GetChannelVolume(RIGHT);
}

u32 GetSoundPosition()
{
  if (s_size == 0)
    return 0;
  const u32 position = CSND_getChPos(LEFT) - s_start;
  return position < s_size ? position : 0;
}
}  // namespace Firm
