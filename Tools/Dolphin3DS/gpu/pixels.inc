// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The colours of flat quads: the 3DS GPU renderer on the model of the GPU, against Dolphin's own
// code for texture environment, alpha test and blending (Tev.cpp, SWEfbInterface.cpp). Part of
// test_gpu.cpp.
//
//   gpu pixels CASES [SEED] [SHOW]
#include "VideoBackends/Software/SWEfbInterface.h"
#include "VideoBackends/Software/Tev.h"

// What is special in a case. Mismatches are counted for each of these.
enum Feature : u32
{
  F_BOTH_CHANNELS,
  F_CHANNEL_1,
  F_COMPARE,
  F_NOT_CLAMPED,
  F_WIDE_REGISTERS,
  F_SCALE_OR_BIAS,
  F_SUBTRACT_STAGE,
  F_DST_ALPHA,
  F_BLEND,
  F_BLEND_DST_ALPHA,
  F_BLEND_SUBTRACT,
  F_LOGIC,
  F_ALPHA_TEST,
  F_TWO_ALPHA_TESTS,
  F_ALPHA_FORMAT,
  F_STAGES_3,
  F_STAGES_4,
  F_TEXTURES_4,
  F_SWAP,
  F_NO_CHANNEL,
  F_INEXACT,
  F_PLAIN,
  NUM_FEATURES
};
static const char* const FEATURE_NAMES[] = {"both raster channels",
                                            "raster channel 1",
                                            "compare stage",
                                            "not clamped",
                                            "registers beyond 0-255",
                                            "scale or bias",
                                            "subtracting stage",
                                            "constant destination alpha",
                                            "blending",
                                            "blending with destination alpha",
                                            "subtracting blend",
                                            "logic operation",
                                            "alpha test",
                                            "two alpha tests",
                                            "EFB with alpha",
                                            "3 stages",
                                            "4 or more stages",
                                            "4 or more textures",
                                            "swap tables",
                                            "channel that isn't there",
                                            "the renderer says it's inexact",
                                            "none of these"};

static void PixelStages()
{
  const u32 stages = Chance(35) ? 1 : Chance(55) ? 2 : Chance(60) ? 3 : 4 + R(3);
  bpmem.genMode.numtevstages = stages - 1;
  const bool two_channels = Chance(40);
  const int first_channel = Chance(85) ? 0 : 1;
  for (int i = 0; i < 8; ++i)
  {
    TwoTevStageOrders order{};
    const auto channel = [&](int stage) {
      if (Chance(4))
        return RasColorChan::Zero;
      const int c = two_channels && stage > 0 ? R(2) : first_channel;
      return c ? RasColorChan::Color1 : RasColorChan::Color0;
    };
    order.texmap_even = Chance(90) ? R(std::min<u32>(stages, 3)) : R(8);
    order.texmap_odd = Chance(90) ? R(std::min<u32>(stages, 3)) : R(8);
    // (Without a texture, Dolphin's software renderer keeps the texel of the stage before.)
    order.enable_tex_even = true;
    order.enable_tex_odd = true;
    order.colorchan_even = channel(i * 2);
    order.colorchan_odd = channel(i * 2 + 1);
    bpmem.tevorders[i].hex = order.hex;
  }
  // Swap tables as GXInit sets them: RGBA, RRRA, GGGA, BBBA.
  static const u32 SWAPS[8] = {0x4, 0xE, 0x0, 0xC, 0x5, 0xD, 0xA, 0xE};
  for (int i = 0; i < 8; ++i)
    bpmem.tevksel.ksel[i].hex = (g_rng() & 0xFFFFF0) | (Chance(97) ? SWAPS[i] : R(16));
  const bool wild = Chance(15);
  for (u32 i = 0; i < 16; ++i)
  {
    using C = TevColorArg;
    using A = TevAlphaArg;
    TevStageCombiner::ColorCombiner cc{};
    TevStageCombiner::AlphaCombiner ac{};
    const auto color = [&](C a, C b, C c, C d) { cc.a = a, cc.b = b, cc.c = c, cc.d = d; };
    const auto alpha = [&](A a, A b, A c, A d) { ac.a = a, ac.b = b, ac.c = c, ac.d = d; };
    const C in_c = i == 0 ? C::RasColor : C::PrevColor;
    const A in_a = i == 0 ? A::RasAlpha : A::PrevAlpha;
    switch (R(10))
    {
    case 0:
    case 1:
    case 2:  // GX_MODULATE
      color(C::Zero, C::TexColor, in_c, C::Zero);
      alpha(A::Zero, A::TexAlpha, in_a, A::Zero);
      break;
    case 3:  // GX_DECAL
      color(in_c, C::TexColor, C::TexAlpha, C::Zero);
      alpha(A::Zero, A::Zero, A::Zero, in_a);
      break;
    case 4:  // GX_BLEND
      color(in_c, C::One, C::TexColor, C::Zero);
      alpha(A::Zero, A::TexAlpha, in_a, A::Zero);
      break;
    case 5:  // GX_REPLACE
      color(C::Zero, C::Zero, C::Zero, C::TexColor);
      alpha(A::Zero, A::Zero, A::Zero, A::TexAlpha);
      break;
    case 6:  // GX_PASSCLR
      color(C::Zero, C::Zero, C::Zero, in_c);
      alpha(A::Zero, A::Zero, A::Zero, in_a);
      break;
    case 7:  // adds the raster colour
      color(Chance(50) ? C::RasColor : C::Zero, C::Zero, C::Zero, i == 0 ? C::Zero : C::PrevColor);
      if (cc.a == C::Zero)
        cc.d = C::RasColor, cc.b = i == 0 ? C::Zero : C::PrevColor, cc.c = C::One;
      alpha(A::Zero, A::Zero, A::Zero, in_a);
      break;
    case 8:  // multiplies by it
      color(C::Zero, in_c, C::RasColor, C::Zero);
      alpha(A::Zero, in_a, A::RasAlpha, A::Zero);
      break;
    default:
      cc.hex = g_rng() & 0xFFFF;
      ac.hex = (g_rng() & 0xFFF) << 4;
      break;
    }
    if (wild)
    {
      cc.hex = g_rng() & 0xFFFF;
      ac.hex = (g_rng() & 0xFFF) << 4;
    }
    cc.clamp = Chance(97);
    ac.clamp = Chance(97);
    if (Chance(12))
      cc.bias = static_cast<TevBias>(R(4));
    if (Chance(12))
      cc.scale = static_cast<TevScale>(R(4));
    if (Chance(6))
      cc.op = TevOp::Sub;
    if (Chance(12))
      cc.dest = static_cast<TevOutput>(R(4));
    if (Chance(12))
      ac.bias = static_cast<TevBias>(R(4));
    if (Chance(12))
      ac.scale = static_cast<TevScale>(R(4));
    if (Chance(6))
      ac.op = TevOp::Sub;
    if (Chance(12))
      ac.dest = static_cast<TevOutput>(R(4));
    ac.rswap = Chance(92) ? 0 : R(4);
    ac.tswap = Chance(92) ? 0 : R(4);
    // The last stage normally writes to the register that is shown.
    bpmem.combiners[i].colorC.hex = cc.hex;
    bpmem.combiners[i].alphaC.hex = ac.hex;
  }
  auto& constants = s_pixel_shader_manager->constants;
  const bool wide = Chance(6);
  for (int i = 0; i < 4; ++i)
  {
    for (int c = 0; c < 4; ++c)
    {
      constants.colors[i][c] = wide ? int(R(2048)) - 1024 : R(256);
      constants.kcolors[i][c] = R(256);
    }
  }
}

static void PixelBlending()
{
  BlendMode blend{};
  blend.color_update = Chance(92);
  blend.alpha_update = Chance(75);
  if (Chance(50))
  {
    blend.blend_enable = true;
    if (Chance(50))
    {
      blend.src_factor = SrcBlendFactor::SrcAlpha;
      blend.dst_factor = Chance(60) ? DstBlendFactor::InvSrcAlpha : DstBlendFactor::One;
    }
    else
    {
      blend.src_factor = static_cast<SrcBlendFactor>(R(8));
      blend.dst_factor = static_cast<DstBlendFactor>(R(8));
    }
    blend.subtract = Chance(8);
  }
  else if (Chance(12))
  {
    blend.logic_op_enable = true;
    blend.logic_mode = static_cast<LogicOp>(R(16));
  }
  bpmem.blendmode.hex = blend.hex;
  bpmem.dstalpha.hex = 0;
  if (Chance(35))
  {
    bpmem.dstalpha.enable = true;
    bpmem.dstalpha.alpha = Chance(35) ? 0 : Chance(20) ? 255 : R(256);
  }
  bpmem.zcontrol.pixel_format = Chance(35) ? PixelFormat::RGB8_Z24 : PixelFormat::RGBA6_Z24;
  AlphaTest alpha{};
  alpha.comp0 = alpha.comp1 = CompareMode::Always;
  if (Chance(35))
  {
    alpha.comp0 = Chance(70) ? CompareMode::Greater : static_cast<CompareMode>(R(8));
    alpha.ref0 = Chance(50) ? 0 : R(256);
    alpha.comp1 = Chance(60) ? CompareMode::Always :
                  Chance(50) ? CompareMode::LEqual :
                               static_cast<CompareMode>(R(8));
    alpha.ref1 = Chance(50) ? 255 : R(256);
    alpha.logic = static_cast<AlphaTestOp>(Chance(75) ? 0 : R(4));
  }
  bpmem.alpha_test.hex = alpha.hex;
}

static bool HasSwap(u32 table)
{
  const auto swap = bpmem.tevksel.GetSwapTable(table);
  for (u32 i = 0; i < 4; ++i)
  {
    if (u32(swap[ColorChannel(i)]) != i)
      return true;
  }
  return false;
}

static u32 GetFeatures()
{
  u32 f = 0;
  const auto set = [&f](Feature feature, bool on) { f |= u32(on) << feature; };
  u32 channels = 0, maps = 0;
  const u32 stages = bpmem.genMode.numtevstages + 1;
  for (u32 i = 0; i < stages; ++i)
  {
    const auto& cc = bpmem.combiners[i].colorC;
    const auto& ac = bpmem.combiners[i].alphaC;
    const TwoTevStageOrders& order = bpmem.tevorders[i >> 1];
    const auto color_uses = [&](TevColorArg x) {
      return cc.a == x || cc.b == x || cc.c == x || cc.d == x;
    };
    const auto alpha_uses = [&](TevAlphaArg x) {
      return ac.a == x || ac.b == x || ac.c == x || ac.d == x;
    };
    if (color_uses(TevColorArg::RasColor) || color_uses(TevColorArg::RasAlpha) ||
        alpha_uses(TevAlphaArg::RasAlpha))
    {
      const u32 c = u32(order.getColorChan(i & 1));
      channels |= c < 2 ? 1u << c : 0;
      set(F_SWAP, HasSwap(ac.rswap));
      if (c < 2 && c >= xfmem.numChan.numColorChans)
        set(F_NO_CHANNEL, true);
    }
    if (color_uses(TevColorArg::TexColor) || color_uses(TevColorArg::TexAlpha) ||
        alpha_uses(TevAlphaArg::TexAlpha))
    {
      maps |= u32(order.getEnable(i & 1)) << order.getTexMap(i & 1);
      set(F_SWAP, HasSwap(ac.tswap));
    }
    set(F_COMPARE, cc.bias == TevBias::Compare || ac.bias == TevBias::Compare);
    set(F_NOT_CLAMPED, !cc.clamp || !ac.clamp);
    set(F_SCALE_OR_BIAS, (cc.bias != TevBias::Compare &&
                          (cc.bias != TevBias::Zero || cc.scale != TevScale::Scale1)) ||
                             (ac.bias != TevBias::Compare &&
                              (ac.bias != TevBias::Zero || ac.scale != TevScale::Scale1)));
    set(F_SUBTRACT_STAGE, (cc.bias != TevBias::Compare && cc.op == TevOp::Sub) ||
                              (ac.bias != TevBias::Compare && ac.op == TevOp::Sub));
  }
  set(F_BOTH_CHANNELS, channels == 3);
  set(F_CHANNEL_1, channels == 2);
  for (const auto& c : s_pixel_shader_manager->constants.colors)
  {
    for (int k = 0; k < 4; ++k)
      set(F_WIDE_REGISTERS, c[k] < 0 || c[k] > 255);
  }
  const auto& blend = bpmem.blendmode;
  const bool has_alpha = bpmem.zcontrol.pixel_format == PixelFormat::RGBA6_Z24;
  set(F_ALPHA_FORMAT, has_alpha);
  set(F_DST_ALPHA, bpmem.dstalpha.enable && has_alpha && blend.alpha_update);
  set(F_BLEND, blend.blend_enable);
  set(F_BLEND_SUBTRACT, blend.blend_enable && blend.subtract);
  set(F_BLEND_DST_ALPHA, blend.blend_enable && !blend.subtract &&
                             (blend.src_factor >= SrcBlendFactor::DstAlpha ||
                              blend.dst_factor >= DstBlendFactor::DstAlpha));
  set(F_LOGIC, !blend.blend_enable && blend.logic_op_enable);
  const bool t0 = bpmem.alpha_test.comp0 != CompareMode::Always,
             t1 = bpmem.alpha_test.comp1 != CompareMode::Always;
  set(F_ALPHA_TEST, t0 != t1);
  set(F_TWO_ALPHA_TESTS, t0 && t1);
  set(F_STAGES_3, stages == 3);
  set(F_STAGES_4, stages >= 4);
  set(F_TEXTURES_4, std::popcount(maps) >= 4);
  set(F_INEXACT, !SW::CTRGPU::GetPixelProgram().exact);
  if ((f & ~(1u << F_ALPHA_FORMAT)) == 0)
    f |= 1u << F_PLAIN;
  return f;
}

static u8 Six(u32 v)
{
  v >>= 2;
  return u8((v << 2) | (v >> 4));
}

static void DescribePixels()
{
  static const char* const C_NAMES[] = {"CPREV", "APREV", "C0",    "A0",   "C1",   "A1",
                                        "C2",    "A2",    "TEXC",  "TEXA", "RASC", "RASA",
                                        "ONE",   "HALF",  "KONST", "ZERO"};
  static const char* const A_NAMES[] = {"APREV", "A0", "A1", "A2", "TEXA", "RASA", "KONST", "ZERO"};
  const auto& constants = s_pixel_shader_manager->constants;
  for (u32 i = 0; i <= bpmem.genMode.numtevstages; ++i)
  {
    const auto& cc = bpmem.combiners[i].colorC;
    const auto& ac = bpmem.combiners[i].alphaC;
    const TwoTevStageOrders& order = bpmem.tevorders[i >> 1];
    printf("  stage %u: tex %d (%s) channel %d | rgb %s %s %s %s op %d bias %d scale %d clamp %d "
           "-> %d | "
           "a %s %s %s %s op %d bias %d scale %d clamp %d -> %d | swaps %d %d konst %d %d\n",
           i, int(order.getTexMap(i & 1)), order.getEnable(i & 1) ? "on" : "off",
           int(order.getColorChan(i & 1)), C_NAMES[int(cc.a.Value())], C_NAMES[int(cc.b.Value())],
           C_NAMES[int(cc.c.Value())], C_NAMES[int(cc.d.Value())], int(cc.op.Value()),
           int(cc.bias.Value()), int(cc.scale.Value()), int(cc.clamp), int(cc.dest.Value()),
           A_NAMES[int(ac.a.Value())], A_NAMES[int(ac.b.Value())], A_NAMES[int(ac.c.Value())],
           A_NAMES[int(ac.d.Value())], int(ac.op.Value()), int(ac.bias.Value()),
           int(ac.scale.Value()), int(ac.clamp), int(ac.dest.Value()), int(ac.rswap), int(ac.tswap),
           int(bpmem.tevksel.GetKonstColor(i)), int(bpmem.tevksel.GetKonstAlpha(i)));
  }
  printf("  registers");
  for (int i = 0; i < 4; ++i)
    printf(" (%d %d %d %d)", constants.colors[i][0], constants.colors[i][1], constants.colors[i][2],
           constants.colors[i][3]);
  printf(" konst");
  for (int i = 0; i < 4; ++i)
    printf(" (%d %d %d %d)", constants.kcolors[i][0], constants.kcolors[i][1],
           constants.kcolors[i][2], constants.kcolors[i][3]);
  const auto& b = bpmem.blendmode;
  const auto& a = bpmem.alpha_test;
  printf("\n  blend %d src %d dst %d sub %d logic %d (%d) update %d %d | dst alpha %d (%d) | alpha "
         "test %d %d, %d %d, op %d | "
         "EFB format %d | %d channels\n",
         int(b.blend_enable), int(b.src_factor.Value()), int(b.dst_factor.Value()), int(b.subtract),
         int(b.logic_op_enable), int(b.logic_mode.Value()), int(b.color_update),
         int(b.alpha_update), int(bpmem.dstalpha.enable), int(bpmem.dstalpha.alpha),
         int(a.comp0.Value()), int(a.ref0), int(a.comp1.Value()), int(a.ref1), int(a.logic.Value()),
         int(bpmem.zcontrol.pixel_format.Value()), int(xfmem.numChan.numColorChans));
}

constexpr u32 PX = 324, PY = 268;  // the pixel that counts

// Makes the new case `c` a quad that covers everything, at `depth` (0 is near, 1 is far).
static void MakeFlatQuad(Case& c, float depth)
{
  c.primitive = Primitive::GX_DRAW_QUADS;
  c.count = 4;
  c.desc.low.Position = VertexComponentFormat::Direct;
  c.vat.g0.PosElements = CoordComponentCount::XYZ;
  c.vat.g0.PosFormat = ComponentFormat::Float;
  c.fifo.clear();
  static const float CORNERS[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
  for (const auto& corner : CORNERS)
  {
    for (float v : {corner[0], corner[1], -depth})
    {
      u32 bits;
      std::memcpy(&bits, &v, 4);
      for (int shift = 24; shift >= 0; shift -= 8)
        c.fifo.push_back(u8(bits >> shift));
    }
  }
  c.fifo.resize(c.fifo.size() + 64);
  xfmem.posMatrices[0] = xfmem.posMatrices[5] = xfmem.posMatrices[10] = 1;
  xfmem.projection.type = ProjectionType::Orthographic;
  xfmem.projection.rawProjection = {1, 0, 1, 0, -1, -1};
  xfmem.viewport.wd = 320;
  xfmem.viewport.ht = -264;
  xfmem.viewport.xOrig = 342 + 320;
  xfmem.viewport.yOrig = 342 + 264;
  xfmem.viewport.zRange = 16777215.0f;
  xfmem.viewport.farZ = 16777215.0f;
  xfmem.numTexGen.numTexGens = 3;
  for (u32 i = 0; i < 8; ++i)
  {
    xfmem.texMtxInfo[i].sourcerow = SourceRow::Geom;
    xfmem.texMtxInfo[i].inputform = TexInputForm::ABC1;
    xfmem.postMtxInfo[i].index = 61;
    bpmem.texcoords[i].s.scale_minus_1 = 7;
    bpmem.texcoords[i].t.scale_minus_1 = 7;
  }
  bpmem.genMode.numtexgens = 3;
  bpmem.scissorTL.x = 342 + (PX & ~15);
  bpmem.scissorTL.y = 342 + (PY & ~15);
  bpmem.scissorBR.x = 342 + (PX | 15);
  bpmem.scissorBR.y = 342 + (PY | 15);
  bpmem.scissorOffset.x = 171;
  bpmem.scissorOffset.y = 171;
}

// A small texture of one colour (r, g, b, a).
static void MakeFlatTexture(int i, const u8* rgba)
{
  u8* const ram = Core::System::GetInstance().GetMemory().m_ram;
  const u32 address = 0x100000 + i * 0x200;
  for (u32 t = 0; t < 8 * 8; ++t)
  {
    u8* const block = ram + address + t / 16 * 64;
    block[t % 16 * 2] = rgba[3];
    block[t % 16 * 2 + 1] = rgba[0];
    block[t % 16 * 2 + 32] = rgba[1];
    block[t % 16 * 2 + 33] = rgba[2];
  }
  SetTextureRegisters(i, {address, 8, 8, TextureFormat::RGBA8});
}

// The colour (a, b, g, r) that the 3DS GPU renderer gives to a pixel that was `before`.
static void DrawFlatQuad(const Case& c, const u8* before, int* result)
{
  SW::CTRGPU::ClearEfb(
      MathUtil::Rectangle<int>(PX & ~15, PY & ~15, (PX | 15) + 1, (PY | 15) + 1), true, true, true,
      u32(before[0]) << 24 | u32(before[3]) << 16 | u32(before[2]) << 8 | before[1], 0xFFFFFF);
  DirectDraw::MarkAllDirty();
  SW::CTRGPU::OnTexturesMayHaveChanged();
  DrawWithGpu(c);
  SW::CTRGPU::SyncGpu();
  // As in ReadbackEfb().
  const u32 pixel =
      static_cast<const u32*>(SW::CTRGPU::GetEfbTexture().data)[SW::CTRGPU::TiledIndex(
          PX / 2 * SW::CTRGPU::g_columns_per_position, PY / 2, SW::CTRGPU::GetTargetWidth())];
  for (int k = 0; k < 4; ++k)
    result[k] = pixel >> (8 * k) & 255;
}

// The same with Dolphin's own code.
static void DrawFlatQuadWithDolphin(const u8* before, int* result)
{
  static Tev tev;
  u8 color[4];
  std::copy_n(before, 4, color);
  EfbInterface::SetRawColor(PX, PY, color);
  tev.Position[0] = PX;
  tev.Position[1] = PY;
  tev.Position[2] = 0;
  for (u32 i = 0; i < 2; ++i)
  {
    for (int k = 0; k < 4; ++k)
      tev.Color[i][k] = i < xfmem.numChan.numColorChans ? u8(xfmem.matColor[i] >> (24 - 8 * k)) : 0;
  }
  tev.SetKonstColors();
  tev.Draw();
  const u8* const p = EfbInterface::GetPixelPointer(PX, PY, false);
  const u32 raw = p[0] | p[1] << 8 | p[2] << 16;
  const bool has_alpha = bpmem.zcontrol.pixel_format == PixelFormat::RGBA6_Z24;
  result[0] = has_alpha ? Six((raw & 63) << 2) : 255;
  for (int k = 1; k < 4; ++k)
    result[k] = has_alpha ? Six((raw >> (6 * k) & 63) << 2) : raw >> (8 * (k - 1)) & 255;
}

// One flat quad, drawn with the 3DS GPU renderer and with Dolphin's code.
static int TestPixels(u32 cases, u32 seed, u32 show)
{
  pica::g_record = false;
  pica::g_draw = true;
  if (!Start(true))
    return 1;
  const char* const only = getenv("ONLY");
  const int limit = getenv("LIMIT") ? atoi(getenv("LIMIT")) : 12;
  u32 with[NUM_FEATURES] = {}, wrong_with[NUM_FEATURES] = {}, alone[NUM_FEATURES] = {},
      wrong_alone[NUM_FEATURES] = {};
  u32 failed = 0, shown = 0, rounding = 0, unexpected = 0;
  for (u32 id = only ? atoi(only) : 0; id < cases; ++id)
  {
    if (only && id > u32(atoi(only)))
      break;
    g_rng.seed(seed * 1000003 + id);
    std::memset(static_cast<void*>(&xfmem), 0, sizeof(xfmem));
    std::memset(static_cast<void*>(&bpmem), 0, sizeof(bpmem));

    Case c;
    MakeFlatQuad(c, 0.5f);
    xfmem.numChan.numColorChans = Chance(80) ? 2 : R(3);
    for (int i = 0; i < 2; ++i)
      xfmem.matColor[i] = Chance(10) ? 0xFFFFFFFF : g_rng();
    bpmem.genMode.numcolchans = u32(xfmem.numChan.numColorChans);

    // Textures of one colour.
    u8 texels[8][4];
    for (int i = 0; i < 8; ++i)
    {
      for (u8& v : texels[i])
        v = Chance(20) ? 255 : R(256);
      MakeFlatTexture(i, texels[i]);
    }
    PixelStages();
    PixelBlending();
    const u32 features = GetFeatures();

    // What is there already.
    u8 before[4];  // A B G R
    for (u8& v : before)
      v = R(256);
    const bool has_alpha = bpmem.zcontrol.pixel_format == PixelFormat::RGBA6_Z24;
    for (u8& v : before)
      v = has_alpha ? Six(v) : v;
    if (!has_alpha)
      before[0] = 255;

    int mine[4];
    DrawFlatQuad(c, before, mine);
    const auto compare = [&](const int* theirs) {
      int worst = 0;
      for (int k = has_alpha ? 0 : 1; k < 4; ++k)
        worst = std::max(worst, std::abs(mine[k] - theirs[k]));
      return worst;
    };
    int theirs[4];
    DrawFlatQuadWithDolphin(before, theirs);
    bool ok = compare(theirs) <= limit;
    if (!ok && bpmem.alpha_test.TestResult() == AlphaTestResult::Undetermined)
    {
      // Close to the limit of the alpha test?
      const AlphaTest test = bpmem.alpha_test;
      for (int d0 = -4; d0 <= 4 && !ok; ++d0)
      {
        for (int d1 = -4; d1 <= 4 && !ok; ++d1)
        {
          bpmem.alpha_test.ref0 = std::clamp(int(test.ref0) + d0, 0, 255);
          bpmem.alpha_test.ref1 = std::clamp(int(test.ref1) + d1, 0, 255);
          int other[4];
          DrawFlatQuadWithDolphin(before, other);
          ok = compare(other) <= limit;
        }
      }
      bpmem.alpha_test.hex = test.hex;
      rounding += ok;
    }
    const bool single = std::popcount(features & ~(1u << F_ALPHA_FORMAT)) == 1;
    for (u32 f = 0; f < NUM_FEATURES; ++f)
    {
      if (!(features >> f & 1))
        continue;
      ++with[f];
      wrong_with[f] += !ok;
      alone[f] += single;
      wrong_alone[f] += single && !ok;
    }
    if (ok)
      continue;
    ++failed;
    // WITHOUT: a mask of features that a shown case mustn't have.
    if (getenv("WITHOUT") && (features & strtoul(getenv("WITHOUT"), nullptr, 0)))
      continue;
    ++unexpected;
    const char* const feature = getenv("FEATURE");
    if (feature && !(single && (features >> atoi(feature) & 1)))
      continue;
    if (shown++ >= show)
      continue;
    printf("case %u: mine %d %d %d %d, Dolphin's %d %d %d %d, before %d %d %d %d (R G B A). "
           "Special:\n",
           id, mine[3], mine[2], mine[1], mine[0], theirs[3], theirs[2], theirs[1], theirs[0],
           before[3], before[2], before[1], before[0]);
    for (u32 f = 0; f < NUM_FEATURES; ++f)
    {
      if (features >> f & 1)
        printf("  - %s\n", FEATURE_NAMES[f]);
    }
    DescribePixels();
    printf("  channels %08x %08x textures", xfmem.matColor[0], xfmem.matColor[1]);
    for (const auto& t : texels)
      printf(" %02x%02x%02x%02x", t[0], t[1], t[2], t[3]);
    printf("\n");
  }
  printf("%-34s %8s %8s   only this: %8s %8s\n", "", "cases", "wrong", "cases", "wrong");
  for (u32 f = 0; f < NUM_FEATURES; ++f)
    printf("%2u %-31s %8u %8u              %8u %8u\n", f, FEATURE_NAMES[f], with[f], wrong_with[f],
           alone[f], wrong_alone[f]);
  if (getenv("WITHOUT"))
    printf("%u wrong cases without those features\n", unexpected);
  printf("pixels: %u cases, %u wrong, %u at the edge of an alpha test, %u errors\n", cases, failed,
         rounding, pica::g_errors);
  return failed != 0 || pica::g_errors != 0;
}
