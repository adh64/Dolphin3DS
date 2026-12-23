// Copyright 2008 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>

#include "Common/CommonTypes.h"
#include "VideoCommon/BPFunctions.h"

struct OutputVertexData;

namespace Rasterizer
{
void Init();
void ScissorChanged();

void UpdateZSlope(const OutputVertexData* v0, const OutputVertexData* v1,
                  const OutputVertexData* v2, s32 x_off, s32 y_off);
void DrawTriangleFrontFace(const OutputVertexData* v0, const OutputVertexData* v1,
                           const OutputVertexData* v2);

void SetTevKonstColors();

// The current scissor rectangles (EFB coordinates plus the screen offset to subtract).
std::span<const BPFunctions::ScissorRect> GetScissors();

// Quad shading: texture sampling and the TEV run once per 2x2 pixel quad instead of once per
// pixel, and the result goes to every covered pixel of the quad. Coverage, depth and blending stay
// per pixel, so edges and depth are exact; textures and lighting get the detail of a 320x240
// picture, which is still more than the 3DS' 400x240 screen shows of a 640x480 frame. About
// three to four times less work per pixel.
void SetQuadShading(bool enable);

struct RasterBlockPixel
{
  float InvW;
  float Uv[8][2];
};

struct RasterBlock
{
  RasterBlockPixel Pixel[2][2];
  s32 IndirectLod[4];
  bool IndirectLinear[4];
  s32 TextureLod[16];
  bool TextureLinear[16];
};
}  // namespace Rasterizer
