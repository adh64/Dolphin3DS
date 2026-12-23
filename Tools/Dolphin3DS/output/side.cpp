// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Compiled twice: with today's mixer, and with the one from before the port.
#include "side.h"

#include <bit>
#include <vector>

#include "AudioCommon/Mixer.h"
#include "Common/Swap.h"

namespace
{
class MixerSide final : public Side
{
public:
  MixerSide()
  {
    for (u32 i = 0; i < 4; ++i)
      m_mixer->SetGBAInputSampleRate(i, SAMPLE_RATES[GBAS + i]);
  }

  void Push(u32 source, const s16* samples, std::size_t num_pairs) override
  {
    std::vector<s16> data;
    if (source == GAME || source == STREAM)
    {
      // Big-endian, and the right one comes first.
      for (std::size_t i = 0; i < num_pairs; ++i)
      {
        data.push_back(std::bit_cast<s16>(Common::swap16(samples[i * 2 + 1])));
        data.push_back(std::bit_cast<s16>(Common::swap16(samples[i * 2])));
      }
      if (source == GAME)
        m_mixer->PushSamples(data.data(), num_pairs);
      else
        m_mixer->PushStreamingSamples(data.data(), num_pairs);
    }
    else if (source == ACHIEVEMENT)
    {
      m_mixer->PushAchievementSamples(samples, num_pairs);
    }
    else if (source >= GBAS)
    {
      m_mixer->PushGBASamples(source - GBAS, samples, num_pairs);
    }
    else
    {
      // These have one speaker.
      for (std::size_t i = 0; i < num_pairs; ++i)
        data.push_back(samples[i * 2]);
      if (source == PORTAL)
      {
        m_mixer->PushSkylanderPortalSamples(reinterpret_cast<const u8*>(data.data()), num_pairs);
      }
      else
      {
        m_mixer->PushWiimoteSpeakerSamples(source - WII_REMOTES, data.data(), num_pairs,
                                           Mixer::FIXED_SAMPLE_RATE_DIVIDEND /
                                               SAMPLE_RATES[source]);
      }
    }
  }

  void SetVolume(u32 source, u32 left, u32 right) override
  {
    if (source == STREAM)
      m_mixer->SetStreamingVolume(left, right);
    else if (source >= WII_REMOTES && source < WII_REMOTES + 4)
      m_mixer->SetWiimoteSpeakerVolume(source - WII_REMOTES, left, right);
    else if (source >= GBAS)
      m_mixer->SetGBAVolume(source - GBAS, left, right);
  }

  void Mix(s16* samples, std::size_t num_pairs) override { m_mixer->Mix(samples, num_pairs); }

private:
  std::unique_ptr<Mixer> m_mixer = std::make_unique<Mixer>(OUTPUT_RATE);
};
}  // namespace

std::unique_ptr<Side> FUNCTION()
{
  return std::make_unique<MixerSide>();
}
