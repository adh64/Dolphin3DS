// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "AudioCommon/NDSPStream.h"

#include <cstring>

#include "Common/CTR/CTRInclude.h"

#include "Common/CTR/Cores.h"
#include "Common/Logging/Log.h"

struct NDSPStream::WaveBuffer
{
  ndspWaveBuf wave;
};

// Mixing (Dolphin's resampler and mixer) used to run inside libctru's NDSP thread, a
// high-priority thread on core 0, where it took time from the emulated CPU. It now has its own
// thread on another core, above the renderer's priority so that sound doesn't wait for video.
struct NDSPStream::MixThread
{
  Thread thread = nullptr;
  LightEvent wake;
  std::atomic<bool> quit{false};
};

static void NDSPFrameCallback(void* data)
{
  static_cast<NDSPStream*>(data)->OnFrame();
}

void NDSPStream::OnFrame()
{
  if (m_mix_thread)
    LightEvent_Signal(&m_mix_thread->wake);
  else
    RefillBuffers();
}

NDSPStream::~NDSPStream()
{
  if (!m_initialized)
    return;

  ndspSetCallback(nullptr, nullptr);
  if (m_mix_thread)
  {
    m_mix_thread->quit = true;
    LightEvent_Signal(&m_mix_thread->wake);
    threadJoin(m_mix_thread->thread, U64_MAX);
    threadFree(m_mix_thread->thread);
    delete m_mix_thread;
    m_mix_thread = nullptr;
  }
  ndspChnWaveBufClear(CHANNEL);
  ndspExit();
  for (WaveBuffer* buffer : m_buffers)
    delete buffer;
  linearFree(m_sample_memory);
}

bool NDSPStream::Init()
{
  if (R_FAILED(ndspInit()))
  {
    ERROR_LOG_FMT(AUDIO, "ndspInit failed. Dump the DSP firmware to sdmc:/3ds/dspfirm.cdc with the "
                         "DSP1 homebrew to get sound.");
    return false;
  }

  // The DSP reads samples by DMA, so they must live in linear memory.
  const size_t samples = size_t(NUM_BUFFERS) * FRAMES_PER_BUFFER * 2;
  m_sample_memory = static_cast<s16*>(linearAlloc(samples * sizeof(s16)));
  if (!m_sample_memory)
  {
    ndspExit();
    return false;
  }
  std::memset(m_sample_memory, 0, samples * sizeof(s16));

  ndspSetOutputMode(NDSP_OUTPUT_STEREO);
  ndspChnReset(CHANNEL);
  ndspChnSetInterp(CHANNEL, NDSP_INTERP_LINEAR);
  // Dolphin's mixer always outputs 48 kHz; the DSP resamples to its native ~32.7 kHz.
  ndspChnSetRate(CHANNEL, static_cast<float>(m_mixer->GetSampleRate()));
  ndspChnSetFormat(CHANNEL, NDSP_FORMAT_STEREO_PCM16);

  float mix[12] = {};
  mix[0] = mix[1] = 1.0f;
  ndspChnSetMix(CHANNEL, mix);

  for (int i = 0; i < NUM_BUFFERS; ++i)
  {
    m_buffers[i] = new WaveBuffer{};
    ndspWaveBuf& wave = m_buffers[i]->wave;
    wave.data_vaddr = m_sample_memory + size_t(i) * FRAMES_PER_BUFFER * 2;
    wave.nsamples = FRAMES_PER_BUFFER;
    wave.status = NDSP_WBUF_DONE;
  }

  // The mixing thread's priority is above that of Dolphin's helper threads and the renderer, and
  // below libctru's system threads.
  constexpr int MIX_PRIORITY = 0x2F;
  m_mix_thread = new MixThread{};
  LightEvent_Init(&m_mix_thread->wake, RESET_ONESHOT);
  const auto mix_loop = [](void* data) {
    auto* stream = static_cast<NDSPStream*>(data);
    MixThread* mix_thread = stream->m_mix_thread;
    while (true)
    {
      LightEvent_Wait(&mix_thread->wake);
      if (mix_thread->quit)
        break;
      stream->RefillBuffers();
    }
  };
  m_mix_thread->thread =
      threadCreate(mix_loop, this, 64 * 1024, MIX_PRIORITY, Common::CTR::GetHelperCore(), false);
  if (!m_mix_thread->thread)
  {
    WARN_LOG_FMT(AUDIO, "NDSP audio: no mixing thread, mixing on the NDSP thread");
    delete m_mix_thread;
    m_mix_thread = nullptr;
  }

  ndspSetCallback(NDSPFrameCallback, this);
  m_initialized = true;
  INFO_LOG_FMT(AUDIO, "NDSP audio: {} Hz, {}x{} frames", m_mixer->GetSampleRate(), NUM_BUFFERS,
               FRAMES_PER_BUFFER);
  return true;
}

void NDSPStream::RefillBuffers()
{
  std::lock_guard lk(m_refill_lock);
  if (!m_running)
    return;

  for (WaveBuffer* buffer : m_buffers)
  {
    ndspWaveBuf& wave = buffer->wave;
    if (wave.status != NDSP_WBUF_DONE && wave.status != NDSP_WBUF_FREE)
      continue;

    s16* samples = wave.data_pcm16;
    m_mixer->Mix(samples, FRAMES_PER_BUFFER);
    DSP_FlushDataCache(samples, FRAMES_PER_BUFFER * 2 * sizeof(s16));
    ndspChnWaveBufAdd(CHANNEL, &wave);
  }
}

bool NDSPStream::SetRunning(bool running)
{
  if (!m_initialized)
    return false;

  m_running = running;
  ndspChnSetPaused(CHANNEL, !running);
  if (running)
    RefillBuffers();
  return true;
}

void NDSPStream::SetVolume(int volume)
{
  if (m_initialized)
    ndspSetMasterVol(volume / 100.0f);
}
