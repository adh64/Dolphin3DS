// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Maps the GameCube's TEV (up to 16 colour combiner stages, four registers) onto the 3DS GPU's
// fixed-function combiners (6 stages, a "previous" value and one buffer). Plain C++ with no 3DS
// dependency, so it can be checked on a PC against the GameCube maths.

#pragma once

#include "Common/CommonTypes.h"

namespace SW::CTRGPU
{
// What a stage gets as the rasterised colour.
enum class RasValue : u8
{
  Vertex,  // the colour from the vertices
  Zero,
  One,
};

struct GCTevStage
{
  u8 color_args[4];                                  // TevColorArg for a, b, c, d
  u8 alpha_args[4];                                  // TevAlphaArg for a, b, c, d
  u8 color_bias, color_scale, color_op, color_dest;  // TevBias, TevScale, TevOp, TevOutput
  u8 alpha_bias, alpha_scale, alpha_op, alpha_dest;
  bool color_clamp, alpha_clamp;
  bool color_used, alpha_used;    // see FindUsedResults()
  bool color_wraps, alpha_wraps;  // the same: only the low 8 bits of the result count
  s8 tex_unit;     // 3DS texture unit holding this stage's texture, -1 = none sampled yet
  u8 tex_swap[4];  // source channel (0 r, 1 g, 2 b, 3 a) of the swapped r, g, b, a
  RasValue ras_rgb, ras_alpha;
  u8 ras_swap[4];
  u8 konst_color[3];  // the constants that this stage has selected
  u8 konst_alpha;
};

struct GCTevConfig
{
  int num_stages = 1;
  bool needs_alpha = true;  // whether anything depends on the alpha of the result
  GCTevStage stages[16];
  s16 regs[4][4];  // initial PREV, C0, C1, C2 as r, g, b, a (-1024 to 1023)
};

struct PicaTevStage
{
  u8 src_rgb[3], src_alpha[3];  // GPU_TEVSRC
  u8 op_rgb[3], op_alpha[3];    // GPU_TEVOP_RGB / GPU_TEVOP_A
  u8 func_rgb, func_alpha;      // GPU_COMBINEFUNC
  u8 scale_rgb, scale_alpha;    // GPU_TEVSCALE
  u32 color;                    // stage constant, 0xAABBGGRR
};

struct PicaTevConfig
{
  int num_stages = 0;
  PicaTevStage stages[6];
  u8 buffer_update_rgb = 0;  // bit i: stage i writes its output to the combiner buffer
  u8 buffer_update_alpha = 0;
  bool exact = true;  // false when an approximation was needed
};

// Whether a stage's alpha comes from comparing its colour arguments a and b.
bool ComparesColorsForAlpha(const GCTevStage& stage);

// Finds out which stages make colours and alphas that nothing depends on, and what counts of the
// others. Needs the arguments, destinations, clamps and compare modes.
void FindUsedResults(GCTevConfig* config);

void CompileTev(const GCTevConfig& in, PicaTevConfig* out);
}  // namespace SW::CTRGPU
