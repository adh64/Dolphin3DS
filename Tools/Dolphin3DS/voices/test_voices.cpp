// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Runs random voices through Dolphin's voice code and the new one, and compares everything they
// write.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include "Common/CommonTypes.h"
#include "Core/HW/DSPHLE/UCodes/AXStructs.h"
#include "voice.h"
u8 g_aram[0x1000000];
bool g_no_ranges = false;
u32 g_whole_frames = 0;
using namespace DSP::HLE;
static std::mt19937 rng;
static u32 R(u32 n)
{
  return n ? rng() % n : 0;
}
static bool P(int percent)
{
  return (int)R(100) < percent;
}
static s16 coeffs[0x800];
static void Volume(VolumeData& v)
{
  switch (R(6))
  {
  case 0:
    v = {0, 0};
    break;
  case 1:
    v = {u16(R(0x8001)), 0};
    break;
  case 2:
  {
    const int a = R(0x8001), b = R(0x8001);
    v = {u16(a), u16((b - a) / 160)};
    break;
  }
  case 3:
    v = {0x8000, 0};
    break;
  case 4:
    v = {u16(rng()), u16(int(R(200)) - 100)};
    break;
  default:
    v = {u16(rng()), u16(rng())};
    break;
  }
}
template <typename PB>
static void Common(PB& pb)
{
  for (size_t i = 0; i < sizeof(pb) / 2; ++i)
    reinterpret_cast<u16*>(&pb)[i] = rng();
  pb.src_type = P(60) ? 0 : R(4);
  pb.coef_select = R(4);
  pb.running = P(97) ? 1 : R(3);
  pb.is_stream = R(2);
  for (auto* v = reinterpret_cast<VolumeData*>(&pb.mixer);
       v != reinterpret_cast<VolumeData*>(&pb.mixer + 1); ++v)
    Volume(*v);
  if (P(40))
  {
    pb.vol_env.cur_volume = 0x7fff;
    pb.vol_env.cur_volume_delta = 0;
  }
  else if (P(70))
  {
    pb.vol_env.cur_volume = R(0x8000);
    pb.vol_env.cur_volume_delta = int(R(100)) - 50;
  }
  const int kind = R(10);
  auto& a = pb.audio_addr;
  a.looping = R(2);
  a.sample_format = kind < 5  ? 0 :
                    kind < 7  ? 0xA :
                    kind < 9  ? 0x19 :
                    P(50)     ? (R(16) | R(4) << 4) :
                    R(4) == 0 ? rng() :
                                0;
  const u32 size = a.sample_format & 3;
  const u32 limit = size == 0 ? 0x2000000 : size == 1 ? 0x1000000 : 0x800000;
  u32 cur = P(97) ? R(limit) : P(50) ? limit - R(400) : rng();
  if (size == 0 && P(90) && (cur & 15) < 2)
    cur += 2;
  const u32 distance = P(30) ? R(40) : P(50) ? R(1000) : R(200000);
  u32 end = P(92) ? cur + distance : cur - std::min(cur, distance);
  if (P(30))
    end = (end & ~15u) | R(3);
  u32 loop = P(80) ? end - std::min(end, R(2000)) : R(limit);
  if (size == 0 && P(90) && (loop & 15) < 2)
    loop += 2;
  a.cur_addr_hi = cur >> 16;
  a.cur_addr_lo = cur;
  a.end_addr_hi = end >> 16;
  a.end_addr_lo = end;
  a.loop_addr_hi = loop >> 16;
  a.loop_addr_lo = loop;
  if ((a.sample_format >> 2 & 3) != 0 && P(80))
    std::fill(std::begin(pb.adpcm.coefs), std::end(pb.adpcm.coefs), 0);
  else if (P(80))
    for (auto& c : pb.adpcm.coefs)
      c = int(R(8192)) - 4096;
  if (P(85))
    pb.adpcm.gain = a.sample_format == 0xA ? 0x800 : a.sample_format == 0x19 ? 0x100 : 0;
  pb.adpcm.pred_scale &= 0x7f;
  pb.adpcm_loop_info.pred_scale &= 0x7f;
  u32 ratio = P(25) ? 0x10000 :
              P(70) ? 0x2000 + R(0x20000) :
              P(90) ? R(0x40001) :
              P(80) ? R(0x200000) :
                      rng() >> R(12);
  if (ratio > 0xff000000)
    ratio = 0xff000000;
  pb.src.ratio_hi = ratio >> 16;
  pb.src.ratio_lo = ratio;
  pb.lpf.on = P(30);
  if (P(80))
  {
    pb.lpf.a0 = R(0x8000);
    pb.lpf.b0 = R(0x7fff - pb.lpf.a0);
  }
}
template <typename PB>
static int Compare(const char* what, u32 number,
                   void (*old_code)(void*, s32 (*)[160], u32, const s16*, bool),
                   void (*new_code)(void*, s32 (*)[160], u32, const s16*, bool), PB pb, bool flag)
{
  constexpr int BUFFERS = 20;
  static s32 old_mix[BUFFERS][160], new_mix[BUFFERS][160];
  PB old_pb = pb, new_pb = pb;
  const bool with_coeffs = P(90);
  g_no_ranges = P(5);
  for (int frame = 0; frame < 6; ++frame)
  {
    for (auto& b : old_mix)
      for (auto& s : b)
        s = P(50) ? 0 : int(rng()) >> 12;
    std::memcpy(new_mix, old_mix, sizeof(old_mix));
    const u32 control = P(30) ? rng() : P(50) ? 0x5 | (rng() & 0x0aaaaa) : 0x55555 & rng();
    old_code(&old_pb, old_mix, control, with_coeffs ? coeffs : nullptr, flag);
    new_code(&new_pb, new_mix, control, with_coeffs ? coeffs : nullptr, flag);
    // The highest bit of this has no meaning.
    old_pb.adpcm.pred_scale &= 0x7f;
    new_pb.adpcm.pred_scale &= 0x7f;
    const bool mix_differs = std::memcmp(old_mix, new_mix, sizeof(old_mix)) != 0;
    const bool pb_differs = std::memcmp(&old_pb, &new_pb, sizeof(PB)) != 0;
    if (mix_differs || pb_differs)
    {
      printf("%s voice %u frame %d: %s%s format %x src %d ratio %x cur %04x%04x end %04x%04x "
             "looping %d stream %d\n",
             what, number, frame, mix_differs ? "sound " : "", pb_differs ? "parameters" : "",
             pb.audio_addr.sample_format, pb.src_type, pb.src.ratio_hi << 16 | pb.src.ratio_lo,
             pb.audio_addr.cur_addr_hi, pb.audio_addr.cur_addr_lo, pb.audio_addr.end_addr_hi,
             pb.audio_addr.end_addr_lo, pb.audio_addr.looping, pb.is_stream);
      if (pb_differs)
      {
        const u16* a = (const u16*)&old_pb;
        const u16* b = (const u16*)&new_pb;
        for (size_t i = 0; i < sizeof(PB) / 2; ++i)
          if (a[i] != b[i])
            printf("  +%zu: %04x, new %04x\n", i, a[i], b[i]);
      }
      if (mix_differs)
        for (int b = 0, n = 0; b < BUFFERS && n < 3; ++b)
          for (int i = 0; i < 160 && n < 3; ++i)
            if (old_mix[b][i] != new_mix[b][i])
            {
              printf("  buffer %d sample %d: %d, new %d\n", b, i, old_mix[b][i], new_mix[b][i]);
              ++n;
            }
      return 1;
    }
  }
  return 0;
}
int main(int argc, char** argv)
{
  const u32 count = argc > 1 ? atoi(argv[1]) : 100000;
  rng.seed(argc > 2 ? atoi(argv[2]) : 1);
  for (size_t i = 0; i < sizeof(g_aram); ++i)
    g_aram[i] = rng();
  for (size_t i = 0; i < sizeof(g_aram) / 2; i += 8)
    g_aram[i] = R(8) << 4 | R(12);
  FILE* f = fopen(SYS_DIRECTORY "/GC/dsp_coef.bin", "rb");
  if (!f || fread(coeffs, 1, sizeof(coeffs), f) != sizeof(coeffs))
    return 2;
  fclose(f);
  for (auto& c : coeffs)
    c = s16(u16(c) << 8 | u16(c) >> 8);
  int failed = 0;
  for (u32 i = 0; i < count && failed < 8; ++i)
  {
    if (R(2))
    {
      AXPB pb;
      Common(pb);
      failed += Compare("GC", i, OriginalGC, NewGC, pb, P(80));
    }
    else
    {
      AXPBWii pb;
      Common(pb);
      pb.remote = P(30);
      pb.remote_mixer_control = rng();
      pb.biquad.on = P(20);
      pb.remote_iir.on = P(20) ? R(3) : 0;
      for (auto* v = reinterpret_cast<VolumeData*>(&pb.remote_mixer);
           v != reinterpret_cast<VolumeData*>(&pb.remote_mixer + 1); ++v)
        Volume(*v);
      failed += Compare("Wii", i, OriginalWii, NewWii, pb, P(50));
    }
  }
  printf("%u voices, 6 frames each: %d different; %u GameCube frames went through in one piece\n",
         count, failed, g_whole_frames);
  return failed != 0;
}
