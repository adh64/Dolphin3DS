// Copyright 2027 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <thread>

#include "AudioCommon/SoundStream.h"
#include "Common/CommonTypes.h"

// Audio output for the bare metal version on the Nintendo 3DS. There's no system that could run
// the DSP's program, so this uses the 3DS's other sound hardware: two channels that play a ring of
// samples, which a thread keeps full.
class CSNDStream final : public SoundStream
{
#ifdef __3DS__
public:
  CSNDStream();
  ~CSNDStream() override;
  bool Init() override;
  bool SetRunning(bool running) override;
  void SetVolume(int volume) override;
  static bool IsValid();

private:
  // At exactly the rate of the 3DS's speakers, the hardware doesn't have to convert the samples.
  static constexpr u32 SPEAKER_RATE = 47605;
  static constexpr u32 USUAL_RATE = 48000;
  // About 85 ms, of which up to 75 are ready to be played.
  static constexpr u32 NUM_BLOCKS = 8;
  static constexpr u32 FRAMES_PER_BLOCK = 512;
  static constexpr u32 NUM_FRAMES = NUM_BLOCKS * FRAMES_PER_BLOCK;

  void MixBlock(u32 block);
  void Run();

  s16* m_left = nullptr;
  s16* m_right = nullptr;
  u32 m_next_block = 0;
  std::thread m_thread;
  std::atomic<bool> m_running = false;
#endif
};
