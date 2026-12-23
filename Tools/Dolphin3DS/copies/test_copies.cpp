// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// PC check of the EFB copy combiners: for every copy format, a random EFB pixel goes through
// Dolphin's software encoder and texture decoder (what the game would read from RAM) and through
// a model of the 3DS combiners. Both must give the same texel, within the format's precision.
#include "VideoBackends/Software/TextureEncoder.cpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>

#include "VideoBackends/Software/CTRGPUTev.h"
#include "VideoCommon/VideoCommon.h"
#undef BIT
#define BIT(n) (1U << (n))
#include <3ds/gpu/enums.h>

static u8 s_efb[EFB_WIDTH * EFB_HEIGHT * 6];
namespace EfbInterface
{
u8* GetPixelPointer(u16 x, u16 y, bool depth)
{
  return &s_efb[(x + y * EFB_WIDTH) * 3 + (depth ? EFB_WIDTH * EFB_HEIGHT * 3 : 0)];
}
void EncodeXFB(u8*, u32, const MathUtil::Rectangle<int>&, float, float)
{
}
}  // namespace EfbInterface

using namespace SW::CTRGPU;
static bool EfbHasAlpha()
{
  return bpmem.zcontrol.pixel_format == PixelFormat::RGBA6_Z24;
}
#include "copy_formats.inc"
#include "pica_combiners.inc"

int main(int argc, char** argv)
{
  const int n = argc > 1 ? std::atoi(argv[1]) : 2000;
  std::mt19937 rng(7);
  const PixelFormat pixel_formats[] = {PixelFormat::RGBA6_Z24, PixelFormat::RGB8_Z24,
                                       PixelFormat::Z24};
  const EFBCopyFormat copy_formats[] = {
      EFBCopyFormat::R4,     EFBCopyFormat::R8_0x1, EFBCopyFormat::RA4,   EFBCopyFormat::RA8,
      EFBCopyFormat::RGB565, EFBCopyFormat::RGB5A3, EFBCopyFormat::RGBA8, EFBCopyFormat::A8,
      EFBCopyFormat::R8,     EFBCopyFormat::G8,     EFBCopyFormat::B8,    EFBCopyFormat::RG8,
      EFBCopyFormat::GB8};
  int bad = 0;
  for (const PixelFormat pf : pixel_formats)
  {
    const bool depth = pf == PixelFormat::Z24;
    for (const EFBCopyFormat cf : copy_formats)
    {
      // The software encoder has no other depth formats.
      if (depth &&
          (cf == EFBCopyFormat::RA4 || cf == EFBCopyFormat::RA8 || cf == EFBCopyFormat::RGB565 ||
           cf == EFBCopyFormat::RGB5A3 || cf == EFBCopyFormat::A8))
        continue;
      for (int intensity = 0; intensity < (depth ? 1 : 2); ++intensity)
      {
        float worst[4] = {0, 0, 0, 0};
        int worst_px[4][4] = {};
        for (int it = 0; it < n; ++it)
        {
          bpmem.zcontrol.pixel_format = pf;
          bpmem.copyTexSrcWH.x = 15;
          bpmem.copyTexSrcWH.y = 15;
          bpmem.triggerEFBCopy.half_scale = 0;
          // 16x16 pixels, 2x2 the same, as in the half-resolution EFB
          u32 px[8][8];
          for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x)
            {
              u32& p = px[y / 2][x / 2];
              if (!(y & 1) && !(x & 1))
                p = rng() & 0xFFFFFF;
              std::memcpy(EfbInterface::GetPixelPointer(x, y, depth), &p, 3);
            }
          const TextureFormat tf = TexDecoder_GetEFBCopyBaseFormat(cf);
          const u32 bw = TexDecoder_GetBlockWidthInTexels(tf),
                    bh = TexDecoder_GetBlockHeightInTexels(tf);
          const u32 row = (16 / bw) * (tf == TextureFormat::RGBA8 ? 64 : 32);
          bpmem.copyDestStride = row >> 5;
          static u8 ram[4096];
          std::memset(ram, 0, sizeof(ram));
          EFBCopyParams params(pf, cf, depth, intensity != 0, false, 1, 1);
          MathUtil::Rectangle<int> rc(0, 0, 16, 16);
          TextureEncoder::EncodeEfbCopy(ram, params, 16, row, 16 / bh, row, rc, false);
          static u8 rgba[16 * 16 * 4];
          TexDecoder_Decode(rgba, ram, 16, 16, tf, nullptr, TLUTFormat::IA8);

          const PicaTevConfig config = MakeCopyCombiners(GetCopyTexel(cf, intensity != 0, depth));
          for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x)
            {
              const u32 p = px[y / 2][x / 2];
              Inputs in{};
              if (depth)
              {
                in.tex[0].c[0] = 1;  // stencil: must not matter
                // The 3DS GPU's depth buffer holds 1 - depth.
                const u32 z = 0xFFFFFF - p;
                in.tex[0].c[1] = float((z >> 16) & 0xFF) / 255;
                in.tex[0].c[2] = float((z >> 8) & 0xFF) / 255;
                in.tex[0].c[3] = float(z & 0xFF) / 255;
              }
              else if (pf == PixelFormat::RGBA6_Z24)
              {
                in.tex[0].c[0] = float((p >> 18) & 0x3F) / 63;
                in.tex[0].c[1] = float((p >> 12) & 0x3F) / 63;
                in.tex[0].c[2] = float((p >> 6) & 0x3F) / 63;
                in.tex[0].c[3] = float(p & 0x3F) / 63;
              }
              else
              {
                in.tex[0].c[0] = float((p >> 16) & 0xFF) / 255;
                in.tex[0].c[1] = float((p >> 8) & 0xFF) / 255;
                in.tex[0].c[2] = float(p & 0xFF) / 255;
                in.tex[0].c[3] = float(rng() & 0xFF) / 255;  // must not matter
              }
              float out[4];
              PicaRun(config, in, out);
              for (int c = 0; c < 4; ++c)
              {
                const float want = rgba[(y * 16 + x) * 4 + c] / 255.0f;
                const float e = std::fabs(out[c] - want) * 255;
                if (e > worst[c])
                {
                  worst[c] = e;
                  worst_px[c][0] = int(p);
                  worst_px[c][1] = int(out[c] * 255);
                  worst_px[c][2] = int(want * 255);
                }
              }
            }
        }
        float limit_rgb = 2.0f, limit_a = 2.0f;  // intensity rounds its factors: 1 step
        if (cf == EFBCopyFormat::R4 || cf == EFBCopyFormat::RA4)
          limit_rgb = limit_a = 17.5f;
        if (cf == EFBCopyFormat::RGB565)
          limit_rgb = 9;
        if (cf == EFBCopyFormat::RGB5A3)
          limit_rgb = 17.5f, limit_a = 37;
        const bool wrong =
            std::max({worst[0], worst[1], worst[2]}) > limit_rgb || worst[3] > limit_a;
        bad += wrong;
        std::printf(
            "efb %d copy %2d %s  largest difference r %.1f g %.1f b %.1f a %.1f (of 255)%s\n",
            int(pf), int(cf), intensity ? "I" : "-", worst[0], worst[1], worst[2], worst[3],
            wrong ? "  <<<" : "");
        if (wrong)
          for (int c = 0; c < 4; ++c)
            std::printf("    c%d pixel %06x ours %d, from RAM %d\n", c, worst_px[c][0],
                        worst_px[c][1], worst_px[c][2]);
      }
    }
  }
  std::printf("%d formats differ\n", bad);
}
