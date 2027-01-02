// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "AudioCommon/CSNDStream.h"

#include <array>
#include <chrono>
#include <cstring>

#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/Cores.h"
#include "Common/CTR/Firm.h"
#include "Common/Logging/Log.h"
#include "Common/Thread.h"
#include "Core/Config/MainSettings.h"

constexpr u32 FULL_VOLUME = 0x8000;

bool CSNDStream::IsValid()
{
  return Common::CTR::Firm::IsBareMetal();
}

CSNDStream::CSNDStream()
    : SoundStream(Config::Get(Config::MAIN_AUDIO_KEEP_PACE) ? SPEAKER_RATE : USUAL_RATE)
{
}

CSNDStream::~CSNDStream()
{
  SetRunning(false);
  linearFree(m_left);
}

bool CSNDStream::Init()
{
  constexpr size_t BUFFER_SIZE = NUM_FRAMES * sizeof(s16);
  m_left = static_cast<s16*>(linearAlloc(2 * BUFFER_SIZE));
  if (!m_left)
    return false;
  m_right = m_left + NUM_FRAMES;
  INFO_LOG_FMT(AUDIO, "CSND audio: {} Hz, {}x{} frames", m_mixer->GetSampleRate(), NUM_BLOCKS,
               FRAMES_PER_BLOCK);
  return true;
}

void CSNDStream::MixBlock(u32 block)
{
  std::array<s16, FRAMES_PER_BLOCK * 2> samples;
  m_mixer->Mix(samples.data(), FRAMES_PER_BLOCK);
  s16* const left = m_left + block * FRAMES_PER_BLOCK;
  s16* const right = m_right + block * FRAMES_PER_BLOCK;
  for (u32 i = 0; i < FRAMES_PER_BLOCK; ++i)
  {
    left[i] = samples[i * 2];
    right[i] = samples[i * 2 + 1];
  }
  constexpr u32 BLOCK_SIZE = FRAMES_PER_BLOCK * sizeof(s16);
  svcFlushProcessDataCache(CUR_PROCESS_HANDLE, reinterpret_cast<ctru_u32>(left), BLOCK_SIZE);
  svcFlushProcessDataCache(CUR_PROCESS_HANDLE, reinterpret_cast<ctru_u32>(right), BLOCK_SIZE);
}

void CSNDStream::Run()
{
  Common::SetCurrentThreadName("Sound output");
  while (m_running.load(std::memory_order_relaxed))
  {
    const u32 playing =
        Common::CTR::Firm::GetSoundPosition() / sizeof(s16) / FRAMES_PER_BLOCK % NUM_BLOCKS;
    while (m_next_block != playing)
    {
      MixBlock(m_next_block);
      m_next_block = (m_next_block + 1) % NUM_BLOCKS;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(4));
  }
}

bool CSNDStream::SetRunning(bool running)
{
  if (!m_left || running == m_running)
    return m_left != nullptr;

  if (!running)
  {
    m_running = false;
    m_thread.join();
    Common::CTR::Firm::StopSound();
    return true;
  }

  // The first round starts with silence in the block that plays while the others get mixed.
  constexpr u32 BUFFER_SIZE = NUM_FRAMES * sizeof(s16);
  std::memset(m_left, 0, 2 * BUFFER_SIZE);
  svcFlushProcessDataCache(CUR_PROCESS_HANDLE, reinterpret_cast<ctru_u32>(m_left), 2 * BUFFER_SIZE);
  if (!Common::CTR::Firm::StartSound(m_left, m_right, BUFFER_SIZE, m_mixer->GetSampleRate()))
  {
    ERROR_LOG_FMT(AUDIO, "The sound output didn't start");
    return false;
  }
  m_next_block = 1;
  m_running = true;
  Common::CTR::ExpectSoundThread();
  m_thread = std::thread(&CSNDStream::Run, this);
  return true;
}

void CSNDStream::SetVolume(int volume)
{
  Common::CTR::Firm::SetSoundVolume(static_cast<u32>(volume) * FULL_VOLUME / 100);
}
