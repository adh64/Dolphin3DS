// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <mutex>

#include "AudioCommon/SoundStream.h"
#include "Common/CommonTypes.h"

// Audio output for the Nintendo 3DS through the DSP (libctru NDSP).
// Requires sdmc:/3ds/dspfirm.cdc, which Luma3DS users create with the "DSP1" homebrew.
class NDSPStream final : public SoundStream
{
#ifdef __3DS__
public:
  ~NDSPStream() override;
  bool Init() override;
  bool SetRunning(bool running) override;
  void SetVolume(int volume) override;
  static bool IsValid() { return true; }

  // Mixes into every wave buffer the DSP has finished with. Runs on the mixing thread.
  void RefillBuffers();
  // Called from libctru's NDSP thread whenever the DSP has consumed a wave buffer.
  void OnFrame();

private:
  static constexpr int NUM_BUFFERS = 4;
  static constexpr u32 FRAMES_PER_BUFFER = 1024;
  static constexpr int CHANNEL = 0;

  struct WaveBuffer;
  struct MixThread;
  std::array<WaveBuffer*, NUM_BUFFERS> m_buffers{};
  MixThread* m_mix_thread = nullptr;
  std::mutex m_refill_lock;
  s16* m_sample_memory = nullptr;
  bool m_initialized = false;
  bool m_running = false;
#endif
};
