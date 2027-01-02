// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoBackends/Software/CTRGPUInternal.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "Common/Logging/Log.h"
#include "Core/System.h"
#include "VideoCommon/BPFunctions.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/PixelShaderManager.h"
#include "VideoCommon/XFMemory.h"

namespace SW::CTRGPU
{
namespace
{
// ---- What citro3d has been told ----

FragmentOps s_ops;
bool s_ops_known = false;

Combiners s_combiners;
bool s_combiners_known = false;

// citro3d keeps pointers to these, and reads them when it draws.
std::array<C3D_Tex, NUM_UNITS> s_textures;
std::array<bool, NUM_UNITS> s_textures_known{};

u32 s_scissor[4];
bool s_scissor_on = false;

// To be called before telling citro3d something new.
void BeforeChange()
{
  FlushPendingDraws();
  g_context_changed = true;
}

// ---- Programs ----

// At most: the number of stages, the swap tables, two words per pair of stages, per stage and per
// register, and four constants.
constexpr u32 MAX_KEY_WORDS = 2 + 8 * 2 + 16 * 2 + 4 * 2 + 4;

struct ProgramKey
{
  std::array<u32, MAX_KEY_WORDS> words;
  u32 size = 0;

  void Add(u32 word) { words[size++] = word; }

  bool operator==(const ProgramKey& other) const
  {
    return size == other.size && std::memcmp(words.data(), other.words.data(), size * 4) == 0;
  }
  u32 GetHash() const
  {
    u32 hash = size;
    for (u32 i = 0; i < size; ++i)
      hash = (words[i] ^ std::rotr(hash, 15)) * 0x9E3779B1u;
    return hash ^ (hash >> 16);
  }
};

struct CachedProgram
{
  ProgramKey key;
  PixelProgram program;
};

constexpr u32 PROGRAM_SETS = 256;
struct ProgramSet
{
  std::array<CachedProgram, 2> ways;
  u32 last_used = 0;
};
std::unique_ptr<std::array<ProgramSet, PROGRAM_SETS>> s_programs;

constexpr u32 COLOR_ARG_KONST = 1u << u32(TevColorArg::Konst);
constexpr u32 COLOR_ARGS_TEXTURE =
    (1u << u32(TevColorArg::TexColor)) | (1u << u32(TevColorArg::TexAlpha));
constexpr u32 ALPHA_ARG_KONST = 1u << u32(TevAlphaArg::Konst);
constexpr u32 ALPHA_ARG_TEXTURE = 1u << u32(TevAlphaArg::TexAlpha);
constexpr u32 ALPHA_ARG_RASTER = 1u << u32(TevAlphaArg::RasAlpha);

// One bit for each argument that a stage reads.
u32 GetColorArgs(const TevStageCombiner::ColorCombiner& cc)
{
  return (1u << u32(cc.a.Value())) | (1u << u32(cc.b.Value())) | (1u << u32(cc.c.Value())) |
         (1u << u32(cc.d.Value()));
}

u32 GetAlphaArgs(const TevStageCombiner::AlphaCombiner& ac)
{
  return (1u << u32(ac.a.Value())) | (1u << u32(ac.b.Value())) | (1u << u32(ac.c.Value())) |
         (1u << u32(ac.d.Value()));
}

// The constant colour that a selection reads, as a bit, or 0 for a fixed value.
u32 GetKonstRead(KonstSel selection, bool alpha)
{
  const u32 s = u32(selection);
  if (s >= 16)
    return 1u << (s & 3);
  if (s >= 12 && !alpha)
    return 1u << (s - 12);
  return 0;
}

u32 PackColor(const int4& color)
{
  u32 result = 0;
  for (int i = 0; i < 4; ++i)
    result |= u32(std::clamp(color[i], 0, 255)) << (i * 8);
  return result;
}

ProgramKey MakeProgramKey()
{
  const auto& constants = Core::System::GetInstance().GetPixelShaderManager().constants;
  const u32 num_stages = bpmem.genMode.numtevstages + 1;

  ProgramKey key;
  key.Add(num_stages | (bpmem.genMode.numtexgens << 8) | (bpmem.genMode.numcolchans << 12) |
          (u32(GetCombinerAlpha() - ANY_ALPHA) << 16));
  u32 swap_tables = 0;
  for (int i = 0; i < 8; ++i)
    swap_tables |= (bpmem.tevksel.ksel[i].hex & 0xF) << (i * 4);
  key.Add(swap_tables);
  for (u32 i = 0; i < num_stages; i += 2)
  {
    key.Add(bpmem.tevorders[i / 2].hex & 0x3FF3FF);
    key.Add((bpmem.tevksel.ksel[i / 2].hex >> 4) & 0xFFFFF);
  }

  // Colours count when a stage reads them before another one writes them. One bit for the colour
  // of a register, and the next one for its alpha.
  u32 registers_read = 0, registers_written = 0, konst_read = 0;
  for (u32 i = 0; i < num_stages; ++i)
  {
    const auto& cc = bpmem.combiners[i].colorC;
    const auto& ac = bpmem.combiners[i].alphaC;
    key.Add(cc.hex & 0xFFFFFF);
    key.Add(ac.hex & 0xFFFFFF);

    const u32 color_args = GetColorArgs(cc), alpha_args = GetAlphaArgs(ac);
    u32 read = color_args & 0xFF;
    for (int r = 0; r < 4; ++r)
      read |= ((alpha_args >> r) & 1) << (r * 2 + 1);
    registers_read |= read & ~registers_written;
    registers_written |= (1u << (u32(cc.dest.Value()) * 2)) | (2u << (u32(ac.dest.Value()) * 2));
    if (color_args & COLOR_ARG_KONST)
      konst_read |= GetKonstRead(bpmem.tevksel.GetKonstColor(i), false);
    if (alpha_args & ALPHA_ARG_KONST)
      konst_read |= GetKonstRead(bpmem.tevksel.GetKonstAlpha(i), true);
  }
  for (int i = 0; i < 4; ++i)
  {
    if ((registers_read >> (i * 2)) & 3)
    {
      // These have 11 bits.
      const int4& color = constants.colors[i];
      key.Add((u32(color[0]) & 0xFFFF) | (u32(color[1]) << 16));
      key.Add((u32(color[2]) & 0xFFFF) | (u32(color[3]) << 16));
    }
    if ((konst_read >> i) & 1)
      key.Add(PackColor(constants.kcolors[i]));
  }
  return key;
}

u8 KonstValue(KonstSel selection, int component, bool alpha)
{
  const auto& constants = Core::System::GetInstance().GetPixelShaderManager().constants;
  const u32 s = u32(selection);
  static constexpr u8 FIXED[8] = {255, 223, 191, 159, 128, 96, 64, 32};
  int value = 0;
  if (s < 8)
    value = FIXED[s];
  else if (s >= 12 && s < 16 && !alpha)
    value = constants.kcolors[s - 12][component];
  else if (s >= 16)
    value = constants.kcolors[(s - 16) & 3][(s - 16) >> 2];
  return u8(value);
}

// Notes in the log which of the game's effects can't look right on the 3DS GPU, with all that they
// are made of.
void LogApproximation(bool combiners, bool textures, bool lights)
{
  const u32 num_stages = bpmem.genMode.numtevstages + 1;
  bool indirect = false;
  for (u32 i = 0; i < num_stages; ++i)
    indirect |= bpmem.genMode.numindstages != 0 && bpmem.tevind[i].IsActive();
  if (!combiners && !textures && !lights && !indirect)
    return;

  std::string text = fmt::format("{}{}{}{} genmode {:06x}", combiners ? " combiners" : "",
                                 textures ? " textures" : "", lights ? " lights" : "",
                                 indirect ? " indirect" : "", bpmem.genMode.hex);
  for (u32 i = 0; i < num_stages; ++i)
  {
    const auto& stage = bpmem.combiners[i];
    text +=
        fmt::format(" {:06x} {:06x} {:03x} {:06x},", u32(stage.colorC.hex), u32(stage.alphaC.hex),
                    bpmem.tevorders[i / 2].hex >> (i % 2 * 12) & 0xFFF, u32(bpmem.tevind[i].hex));
  }

  // Once for each, however often its colours change.
  constexpr size_t MAX_NOTES = 40;
  static std::vector<size_t> s_notes;
  const size_t hash = std::hash<std::string>()(text);
  if (s_notes.size() == MAX_NOTES || std::ranges::find(s_notes, hash) != s_notes.end())
    return;
  s_notes.push_back(hash);

  const auto& constants = Core::System::GetInstance().GetPixelShaderManager().constants;
  for (u32 i = 0; i < 4; ++i)
  {
    const auto& color = constants.colors[i];
    const auto& konst = constants.kcolors[i];
    text += fmt::format(" {:x}.{:x}.{:x}.{:x} {:x}.{:x}.{:x}.{:x}", color[0], color[1], color[2],
                        color[3], konst[0], konst[1], konst[2], konst[3]);
  }
  for (const auto& ksel : bpmem.tevksel.ksel)
    text += fmt::format(" {:06x}", ksel.hex);
  WARN_LOG_FMT(VIDEO, "Approximate colours:{}", text);
}

// One bit for each argument that a stage reads for something that counts.
u32 GetUsedColorArgs(const GCTevStage& stage)
{
  u32 args = 0;
  if (stage.color_used)
  {
    for (const u8 arg : stage.color_args)
      args |= 1u << arg;
  }
  if (stage.alpha_used && ComparesColorsForAlpha(stage))
    args |= (1u << stage.color_args[0]) | (1u << stage.color_args[1]);
  return args;
}

u32 GetUsedAlphaArgs(const GCTevStage& stage)
{
  u32 args = 0;
  if (stage.alpha_used)
  {
    for (const u8 arg : stage.alpha_args)
      args |= 1u << arg;
  }
  return args;
}

// Whether a stage multiplies what the stages before it have made by the raster colour.
template <typename Arg>
bool MultipliesByRaster(const u8 (&args)[4], Arg raster, Arg last_register)
{
  if (args[0] != u8(Arg::Zero) || args[3] != u8(Arg::Zero))
    return false;
  return (args[1] == u8(raster) && args[2] <= u8(last_register)) ||
         (args[2] == u8(raster) && args[1] <= u8(last_register));
}

// Where the raster colour (or alpha) of the vertices comes from.
struct RasterChoice
{
  ColorSource first = ColorSource::None;  // the channel that the first stage to use it needs
  ColorSource source = ColorSource::None;

  // If a stage needs the other channel, the vertices get a mix of both, and that stage nothing
  // more.
  RasValue Use(ColorSource channel, bool multiplies)
  {
    if (first == ColorSource::None)
      first = source = channel;
    if (first == channel)
      return RasValue::Vertex;
    if (source == first)
      source = multiplies ? ColorSource::Product : ColorSource::Sum;
    return source == ColorSource::Product ? RasValue::One : RasValue::Zero;
  }
};

void SetRasterColor(u32 stage_index, GCTevStage* stage, RasterChoice* rgb, RasterChoice* alpha)
{
  stage->ras_rgb = stage->ras_alpha = RasValue::Zero;
  const RasColorChan channel = bpmem.tevorders[stage_index >> 1].getColorChan(stage_index & 1);
  // Channels that the game has switched off read as zero.
  if ((channel != RasColorChan::Color0 && channel != RasColorChan::Color1) ||
      u32(channel) >= bpmem.genMode.numcolchans)
  {
    return;
  }
  const ColorSource source =
      channel == RasColorChan::Color0 ? ColorSource::Channel0 : ColorSource::Channel1;

  const u32 color_args = GetUsedColorArgs(*stage), alpha_args = GetUsedAlphaArgs(*stage);
  const bool reads_color = color_args & (1u << u32(TevColorArg::RasColor));
  const bool reads_color_alpha = color_args & (1u << u32(TevColorArg::RasAlpha));
  const bool reads_alpha = alpha_args & ALPHA_ARG_RASTER;
  const u8* const swap = stage->ras_swap;
  const bool color_is_alpha = swap[0] == 3 && swap[1] == 3 && swap[2] == 3;
  const bool alpha_is_alpha = swap[3] == 3;

  if ((reads_color && !color_is_alpha) || ((reads_color_alpha || reads_alpha) && !alpha_is_alpha))
  {
    stage->ras_rgb = rgb->Use(
        source, MultipliesByRaster(stage->color_args, TevColorArg::RasColor, TevColorArg::Alpha2));
  }
  if ((reads_color && color_is_alpha) || ((reads_color_alpha || reads_alpha) && alpha_is_alpha))
  {
    stage->ras_alpha = alpha->Use(
        source, MultipliesByRaster(stage->alpha_args, TevAlphaArg::RasAlpha, TevAlphaArg::Alpha2));
  }
}

void CompileProgram(PixelProgram* program)
{
  const u32 num_stages = bpmem.genMode.numtevstages + 1;
  const u32 num_texgens = bpmem.genMode.numtexgens;
  const auto& constants = Core::System::GetInstance().GetPixelShaderManager().constants;
  *program = PixelProgram();

  GCTevConfig config;
  config.num_stages = int(num_stages);
  for (int r = 0; r < 4; ++r)
  {
    for (int c = 0; c < 4; ++c)
      config.regs[r][c] = s16(constants.colors[r][c]);
  }
  for (u32 i = 0; i < num_stages; ++i)
  {
    const auto& cc = bpmem.combiners[i].colorC;
    const auto& ac = bpmem.combiners[i].alphaC;
    GCTevStage& stage = config.stages[i];
    stage.color_args[0] = u8(cc.a.Value());
    stage.color_args[1] = u8(cc.b.Value());
    stage.color_args[2] = u8(cc.c.Value());
    stage.color_args[3] = u8(cc.d.Value());
    stage.alpha_args[0] = u8(ac.a.Value());
    stage.alpha_args[1] = u8(ac.b.Value());
    stage.alpha_args[2] = u8(ac.c.Value());
    stage.alpha_args[3] = u8(ac.d.Value());
    stage.color_bias = u8(cc.bias.Value());
    stage.color_scale = u8(cc.scale.Value());
    stage.color_op = u8(cc.op.Value());
    stage.color_dest = u8(cc.dest.Value());
    stage.color_clamp = cc.clamp;
    stage.alpha_bias = u8(ac.bias.Value());
    stage.alpha_scale = u8(ac.scale.Value());
    stage.alpha_op = u8(ac.op.Value());
    stage.alpha_dest = u8(ac.dest.Value());
    stage.alpha_clamp = ac.clamp;
  }

  // The last stage's alpha goes to the EFB and nowhere else.
  const int result_alpha = GetCombinerAlpha();
  config.needs_alpha = result_alpha != ANY_ALPHA;
  if (result_alpha >= 0)
  {
    GCTevStage& last = config.stages[num_stages - 1];
    std::fill_n(last.alpha_args, 3, u8(TevAlphaArg::Zero));
    last.alpha_args[3] = u8(TevAlphaArg::Konst);
    last.alpha_bias = u8(TevBias::Zero);
    last.alpha_scale = u8(TevScale::Scale1);
    last.alpha_op = u8(TevOp::Add);
  }
  FindUsedResults(&config);

  bool too_many_textures = false;
  RasterChoice rgb, alpha;
  for (u32 i = 0; i < num_stages; ++i)
  {
    const TwoTevStageOrders& order = bpmem.tevorders[i >> 1];
    const int odd = int(i & 1);
    const auto& ac = bpmem.combiners[i].alphaC;
    GCTevStage& stage = config.stages[i];
    const u32 color_args = GetUsedColorArgs(stage), alpha_args = GetUsedAlphaArgs(stage);

    stage.tex_unit = -1;
    if (order.getEnable(odd) &&
        ((color_args & COLOR_ARGS_TEXTURE) || (alpha_args & ALPHA_ARG_TEXTURE)))
    {
      const u32 texmap = order.getTexMap(odd);
      u32 coord = order.getTexCoord(odd);
      if (coord >= num_texgens)
        coord = 0;
      int unit = 0;
      while (unit < program->num_units &&
             (program->texmap[unit] != texmap || program->coord[unit] != coord))
      {
        ++unit;
      }
      if (unit == NUM_UNITS)
      {
        // Blurs read one texture at four places or more: another place in it comes close.
        unit = int(std::ranges::find(program->texmap, u8(texmap)) - program->texmap.begin());
        unit %= NUM_UNITS;
        too_many_textures = true;
      }
      else if (unit == program->num_units)
      {
        program->texmap[unit] = u8(texmap);
        program->coord[unit] = u8(coord);
        ++program->num_units;
      }
      stage.tex_unit = s8(unit);
    }

    const auto texture_swap = bpmem.tevksel.GetSwapTable(ac.tswap);
    const auto raster_swap = bpmem.tevksel.GetSwapTable(ac.rswap);
    for (int c = 0; c < 4; ++c)
    {
      stage.tex_swap[c] = u8(texture_swap[ColorChannel(c)]);
      stage.ras_swap[c] = u8(raster_swap[ColorChannel(c)]);
    }

    SetRasterColor(i, &stage, &rgb, &alpha);

    const KonstSel konst_color = bpmem.tevksel.GetKonstColor(i);
    for (int c = 0; c < 3; ++c)
      stage.konst_color[c] = KonstValue(konst_color, c, false);
    stage.konst_alpha = KonstValue(bpmem.tevksel.GetKonstAlpha(i), 3, true);
    if (i == num_stages - 1 && result_alpha >= 0)
      stage.konst_alpha = u8(result_alpha);
  }

  // The same source for both is less work for the vertices.
  program->rgb = rgb.source != ColorSource::None ? rgb.source : alpha.source;
  program->alpha = alpha.source != ColorSource::None ? alpha.source : program->rgb;

  PicaTevConfig pica;
  CompileTev(config, &pica);
  program->combiners = MakeCombiners(pica);
  const bool mixed_colors = program->rgb >= ColorSource::Sum || program->alpha >= ColorSource::Sum;
  program->exact = pica.exact && !too_many_textures && !mixed_colors;
  LogApproximation(!pica.exact, too_many_textures, mixed_colors);
}

// ---- Registers ----

GPU_TEXTURE_WRAP_PARAM Wrap(WrapMode mode)
{
  switch (mode)
  {
  case WrapMode::Repeat:
    return GPU_REPEAT;
  case WrapMode::Mirror:
    return GPU_MIRRORED_REPEAT;
  default:
    return GPU_CLAMP_TO_EDGE;
  }
}

GPU_TESTFUNC TestFunc(CompareMode mode)
{
  switch (mode)
  {
  case CompareMode::Never:
    return GPU_NEVER;
  case CompareMode::Less:
    return GPU_LESS;
  case CompareMode::Equal:
    return GPU_EQUAL;
  case CompareMode::LEqual:
    return GPU_LEQUAL;
  case CompareMode::Greater:
    return GPU_GREATER;
  case CompareMode::NEqual:
    return GPU_NOTEQUAL;
  case CompareMode::GEqual:
    return GPU_GEQUAL;
  default:
    return GPU_ALWAYS;
  }
}

struct AlphaComparison
{
  CompareMode mode;
  u32 ref;

  bool IsConstant() const { return mode == CompareMode::Always || mode == CompareMode::Never; }
};

// Some comparisons come out the same for every alpha.
AlphaComparison SimplifyComparison(CompareMode mode, u32 ref)
{
  if ((mode == CompareMode::GEqual && ref == 0) || (mode == CompareMode::LEqual && ref == 255))
    return {CompareMode::Always, 0};
  if ((mode == CompareMode::Less && ref == 0) || (mode == CompareMode::Greater && ref == 255))
    return {CompareMode::Never, 0};
  return {mode, ref};
}

AlphaComparison InvertComparison(const AlphaComparison& comparison)
{
  // Never and Always, Less and GEqual, Equal and NEqual, LEqual and Greater.
  return {CompareMode(7 - u32(comparison.mode)), comparison.ref};
}

// The 3DS has one alpha comparison, the GameCube two that are joined by a logic operation. In
// nearly all cases one of them is there for nothing. If not, only the first one is done.
AlphaComparison MergeAlphaTests(const AlphaTest& test)
{
  AlphaComparison a = SimplifyComparison(test.comp0, test.ref0);
  AlphaComparison b = SimplifyComparison(test.comp1, test.ref1);
  if (!b.IsConstant())
  {
    if (!a.IsConstant())
      return a;
    std::swap(a, b);
  }
  const bool b_passes = b.mode == CompareMode::Always;
  switch (test.logic)
  {
  case AlphaTestOp::And:
    return b_passes ? a : b;
  case AlphaTestOp::Or:
    return b_passes ? b : a;
  case AlphaTestOp::Xor:
    return b_passes ? InvertComparison(a) : a;
  case AlphaTestOp::Xnor:
  default:
    return b_passes ? a : InvertComparison(a);
  }
}

// The depth buffer holds 1 - depth (see DepthToBuffer()).
GPU_TESTFUNC DepthTestFunc(CompareMode mode)
{
  switch (mode)
  {
  case CompareMode::Less:
    return GPU_GREATER;
  case CompareMode::LEqual:
    return GPU_GEQUAL;
  case CompareMode::Greater:
    return GPU_LESS;
  case CompareMode::GEqual:
    return GPU_LEQUAL;
  default:
    return TestFunc(mode);
  }
}

// Whether the game has a fixed alpha written to the EFB.
bool HasConstantAlpha()
{
  return bpmem.dstalpha.enable && bpmem.blendmode.alpha_update && EfbHasAlpha();
}

GPU_BLENDFACTOR SrcFactor(SrcBlendFactor factor, bool for_alpha)
{
  const bool dst_alpha = EfbHasAlpha();
  switch (factor)
  {
  case SrcBlendFactor::Zero:
    return GPU_ZERO;
  case SrcBlendFactor::One:
    return GPU_ONE;
  case SrcBlendFactor::DstClr:
    return for_alpha ? (dst_alpha ? GPU_DST_ALPHA : GPU_ONE) : GPU_DST_COLOR;
  case SrcBlendFactor::InvDstClr:
    return for_alpha ? (dst_alpha ? GPU_ONE_MINUS_DST_ALPHA : GPU_ZERO) : GPU_ONE_MINUS_DST_COLOR;
  case SrcBlendFactor::SrcAlpha:
    return GPU_SRC_ALPHA;
  case SrcBlendFactor::InvSrcAlpha:
    return GPU_ONE_MINUS_SRC_ALPHA;
  case SrcBlendFactor::DstAlpha:
    return dst_alpha ? GPU_DST_ALPHA : GPU_ONE;
  default:
    return dst_alpha ? GPU_ONE_MINUS_DST_ALPHA : GPU_ZERO;
  }
}

GPU_BLENDFACTOR DstFactor(DstBlendFactor factor, bool for_alpha)
{
  const bool dst_alpha = EfbHasAlpha();
  switch (factor)
  {
  case DstBlendFactor::Zero:
    return GPU_ZERO;
  case DstBlendFactor::One:
    return GPU_ONE;
  case DstBlendFactor::SrcClr:
    return for_alpha ? GPU_SRC_ALPHA : GPU_SRC_COLOR;
  case DstBlendFactor::InvSrcClr:
    return for_alpha ? GPU_ONE_MINUS_SRC_ALPHA : GPU_ONE_MINUS_SRC_COLOR;
  case DstBlendFactor::SrcAlpha:
    return GPU_SRC_ALPHA;
  case DstBlendFactor::InvSrcAlpha:
    return GPU_ONE_MINUS_SRC_ALPHA;
  case DstBlendFactor::DstAlpha:
    return dst_alpha ? GPU_DST_ALPHA : GPU_ONE;
  default:
    return dst_alpha ? GPU_ONE_MINUS_DST_ALPHA : GPU_ZERO;
  }
}

GPU_LOGICOP LogicOpFor(LogicOp op)
{
  switch (op)
  {
  case LogicOp::Clear:
    return GPU_LOGICOP_CLEAR;
  case LogicOp::And:
    return GPU_LOGICOP_AND;
  case LogicOp::AndReverse:
    return GPU_LOGICOP_AND_REVERSE;
  case LogicOp::Copy:
    return GPU_LOGICOP_COPY;
  case LogicOp::AndInverted:
    return GPU_LOGICOP_AND_INVERTED;
  case LogicOp::NoOp:
    return GPU_LOGICOP_NOOP;
  case LogicOp::Xor:
    return GPU_LOGICOP_XOR;
  case LogicOp::Or:
    return GPU_LOGICOP_OR;
  case LogicOp::Nor:
    return GPU_LOGICOP_NOR;
  case LogicOp::Equiv:
    return GPU_LOGICOP_EQUIV;
  case LogicOp::Invert:
    return GPU_LOGICOP_INVERT;
  case LogicOp::OrReverse:
    return GPU_LOGICOP_OR_REVERSE;
  case LogicOp::CopyInverted:
    return GPU_LOGICOP_COPY_INVERTED;
  case LogicOp::OrInverted:
    return GPU_LOGICOP_OR_INVERTED;
  case LogicOp::Nand:
    return GPU_LOGICOP_NAND;
  default:
    return GPU_LOGICOP_SET;
  }
}
}  // namespace

// ---- Setters ----

void SetFragmentOps(const FragmentOps& ops)
{
  if (s_ops_known && ops == s_ops)
    return;
  BeforeChange();
  s_ops = ops;
  s_ops_known = true;
  C3D_DepthTest(ops.depth_test, ops.depth_func, GPU_WRITEMASK(ops.write_mask));
  C3D_AlphaTest(ops.alpha_test, ops.alpha_func, ops.alpha_ref);
  if (ops.logic)
  {
    C3D_ColorLogicOp(ops.logic_op);
  }
  else
  {
    C3D_AlphaBlend(ops.rgb_equation, ops.alpha_equation, ops.src_rgb, ops.dst_rgb, ops.src_alpha,
                   ops.dst_alpha);
    C3D_BlendingColor(ops.constant_alpha << 24);
  }
  C3D_CullFace(ops.cull);
}

void SetCombiners(const Combiners& combiners)
{
  for (int i = 0; i < 6; ++i)
  {
    const C3D_TexEnv& stage = combiners.stages[i];
    if (s_combiners_known && std::memcmp(&stage, &s_combiners.stages[i], sizeof(stage)) == 0)
      continue;
    BeforeChange();
    s_combiners.stages[i] = stage;
    C3D_SetTexEnv(i, &s_combiners.stages[i]);
  }
  if (!s_combiners_known || combiners.buffer_update_rgb != s_combiners.buffer_update_rgb ||
      combiners.buffer_update_alpha != s_combiners.buffer_update_alpha)
  {
    BeforeChange();
    s_combiners.buffer_update_rgb = combiners.buffer_update_rgb;
    s_combiners.buffer_update_alpha = combiners.buffer_update_alpha;
    C3D_TexEnvBufUpdate(C3D_RGB, combiners.buffer_update_rgb);
    C3D_TexEnvBufUpdate(C3D_Alpha, combiners.buffer_update_alpha);
  }
  s_combiners_known = true;
}

void SetTexture(int unit, const C3D_Tex& texture)
{
  if (s_textures_known[unit] && std::memcmp(&texture, &s_textures[unit], sizeof(texture)) == 0)
    return;
  BeforeChange();
  s_textures[unit] = texture;
  s_textures_known[unit] = true;
  C3D_TexBind(unit, &s_textures[unit]);
}

void SetScissor(const u32* rectangle)
{
  if (!rectangle)
  {
    if (!s_scissor_on)
      return;
    BeforeChange();
    s_scissor_on = false;
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    return;
  }
  if (s_scissor_on && std::memcmp(rectangle, s_scissor, sizeof(s_scissor)) == 0)
    return;
  BeforeChange();
  std::memcpy(s_scissor, rectangle, sizeof(s_scissor));
  s_scissor_on = true;
  C3D_SetScissor(GPU_SCISSOR_NORMAL, rectangle[0], rectangle[1], rectangle[2], rectangle[3]);
}

void OnTargetChanged()
{
  s_scissor_on = false;
}

void ForgetTextures()
{
  s_textures_known.fill(false);
}

void ResetState()
{
  s_ops_known = false;
  s_combiners_known = false;
  s_scissor_on = false;
  ForgetTextures();
  s_programs.reset();
}

Combiners MakeCombiners(const PicaTevConfig& config)
{
  Combiners result;
  for (int i = 0; i < 6; ++i)
  {
    C3D_TexEnv* const env = &result.stages[i];
    std::memset(env, 0, sizeof(*env));
    C3D_TexEnvInit(env);
    if (i >= config.num_stages)
      continue;
    const PicaTevStage& s = config.stages[i];
    C3D_TexEnvSrc(env, C3D_RGB, GPU_TEVSRC(s.src_rgb[0]), GPU_TEVSRC(s.src_rgb[1]),
                  GPU_TEVSRC(s.src_rgb[2]));
    C3D_TexEnvSrc(env, C3D_Alpha, GPU_TEVSRC(s.src_alpha[0]), GPU_TEVSRC(s.src_alpha[1]),
                  GPU_TEVSRC(s.src_alpha[2]));
    C3D_TexEnvOpRgb(env, GPU_TEVOP_RGB(s.op_rgb[0]), GPU_TEVOP_RGB(s.op_rgb[1]),
                    GPU_TEVOP_RGB(s.op_rgb[2]));
    C3D_TexEnvOpAlpha(env, GPU_TEVOP_A(s.op_alpha[0]), GPU_TEVOP_A(s.op_alpha[1]),
                      GPU_TEVOP_A(s.op_alpha[2]));
    C3D_TexEnvFunc(env, C3D_RGB, GPU_COMBINEFUNC(s.func_rgb));
    C3D_TexEnvFunc(env, C3D_Alpha, GPU_COMBINEFUNC(s.func_alpha));
    C3D_TexEnvScale(env, C3D_RGB, GPU_TEVSCALE(s.scale_rgb));
    C3D_TexEnvScale(env, C3D_Alpha, GPU_TEVSCALE(s.scale_alpha));
    C3D_TexEnvColor(env, s.color);
  }
  result.buffer_update_rgb = config.buffer_update_rgb;
  result.buffer_update_alpha = config.buffer_update_alpha;
  return result;
}

Combiners MakeSimpleCombiners(GPU_TEVSRC source, u32 color)
{
  PicaTevConfig config;
  config.num_stages = 1;
  PicaTevStage& stage = config.stages[0];
  stage = PicaTevStage();
  stage.src_rgb[0] = u8(source);
  stage.src_rgb[1] = stage.src_rgb[2] = u8(GPU_PREVIOUS);
  stage.src_alpha[0] = u8(GPU_CONSTANT);
  stage.src_alpha[1] = stage.src_alpha[2] = u8(GPU_PREVIOUS);
  stage.func_rgb = u8(GPU_REPLACE);
  stage.func_alpha = u8(GPU_REPLACE);
  stage.color = color;
  return MakeCombiners(config);
}

// ---- The game's state ----

bool EfbHasAlpha()
{
  return bpmem.zcontrol.pixel_format == PixelFormat::RGBA6_Z24;
}

int GetCombinerAlpha()
{
  const BlendMode& blend = bpmem.blendmode;
  const bool colors_need_alpha = blend.color_update && blend.blend_enable && !blend.subtract &&
                                 (blend.src_factor == SrcBlendFactor::SrcAlpha ||
                                  blend.src_factor == SrcBlendFactor::InvSrcAlpha ||
                                  blend.dst_factor == DstBlendFactor::SrcAlpha ||
                                  blend.dst_factor == DstBlendFactor::InvSrcAlpha);
  if (colors_need_alpha || MergeAlphaTests(bpmem.alpha_test).mode != CompareMode::Always)
    return OWN_ALPHA;
  if (!HasConstantAlpha())
    return blend.alpha_update && EfbHasAlpha() ? OWN_ALPHA : ANY_ALPHA;
  // Blending can write a zero.
  if (bpmem.dstalpha.alpha == 0 && !blend.UseLogicOp())
    return ANY_ALPHA;
  return int(bpmem.dstalpha.alpha);
}

DepthEffect GetDepthEffect()
{
  // An early depth test doesn't wait for the texture.
  if (bpmem.ztex2.op == ZTexOp::Disabled || bpmem.GetEmulatedZ() != EmulatedZ::Late)
    return {};

  // The last stage with a texture is what counts.
  std::optional<u32> texel;
  for (int stage = int(bpmem.genMode.numtevstages); stage >= 0; --stage)
  {
    const TwoTevStageOrders& order = bpmem.tevorders[stage >> 1];
    if (!order.getEnable(stage & 1))
      continue;
    texel = GetOnlyTexel(order.getTexMap(stage & 1));
    break;
  }
  if (!texel)
    return {.kind = DepthEffect::Kind::Varies};

  const u32 red = *texel & 0xFF, green = (*texel >> 8) & 0xFF, blue = (*texel >> 16) & 0xFF;
  const u32 alpha = *texel >> 24;
  u32 value = bpmem.ztex1.bias;
  switch (bpmem.ztex2.type)
  {
  case ZTexFormat::U8:
    value += alpha;
    break;
  case ZTexFormat::U16:
    value += alpha << 8 | red;
    break;
  default:
    value += red << 16 | green << 8 | blue;
    break;
  }
  value &= 0xFFFFFF;
  if (bpmem.ztex2.op == ZTexOp::Replace)
    return {.kind = DepthEffect::Kind::Replace, .value = float(value) / 16777216.0f};
  // The sum has 24 bits too, so large values are the same as negative ones.
  const s32 offset = value < 0x800000 ? s32(value) : s32(value) - 0x1000000;
  return {.kind = DepthEffect::Kind::Add, .value = float(offset) / 16777216.0f};
}

FragmentOps GetFragmentOps(bool cull, const DepthEffect& depth)
{
  FragmentOps ops;
  const BlendMode& blend = bpmem.blendmode;
  ops.write_mask = 0;
  // This one leaves everything as it is, apart from a constant alpha.
  const bool no_op =
      blend.logic_op_enable && !blend.blend_enable && blend.logic_mode == LogicOp::NoOp;
  if (blend.color_update && !no_op)
    ops.write_mask |= GPU_WRITE_RED | GPU_WRITE_GREEN | GPU_WRITE_BLUE;
  if (blend.alpha_update && EfbHasAlpha() && (!no_op || bpmem.dstalpha.enable))
    ops.write_mask |= GPU_WRITE_ALPHA;
  // The draw's own depth would be wrong, and could hide what comes after it.
  if (bpmem.zmode.test_enable && depth.kind != DepthEffect::Kind::Varies)
  {
    ops.depth_test = true;
    ops.depth_func = DepthTestFunc(bpmem.zmode.func);
    if (bpmem.zmode.update_enable)
      ops.write_mask |= GPU_WRITE_DEPTH;
  }

  const AlphaComparison alpha = MergeAlphaTests(bpmem.alpha_test);
  if (alpha.mode != CompareMode::Always)
  {
    ops.alpha_test = true;
    ops.alpha_func = TestFunc(alpha.mode);
    ops.alpha_ref = int(alpha.ref);
  }

  if (blend.UseLogicOp())
  {
    ops.logic = true;
    ops.logic_op = LogicOpFor(blend.logic_mode);
  }
  else if (blend.blend_enable)
  {
    if (blend.subtract)
    {
      ops.rgb_equation = ops.alpha_equation = GPU_BLEND_REVERSE_SUBTRACT;
      ops.src_rgb = ops.dst_rgb = ops.src_alpha = ops.dst_alpha = GPU_ONE;
    }
    else
    {
      ops.src_rgb = SrcFactor(blend.src_factor, false);
      ops.dst_rgb = DstFactor(blend.dst_factor, false);
      ops.src_alpha = SrcFactor(blend.src_factor, true);
      ops.dst_alpha = DstFactor(blend.dst_factor, true);
    }
  }
  if (HasConstantAlpha() && !ops.logic)
  {
    const u32 constant = bpmem.dstalpha.alpha;
    ops.alpha_equation = GPU_BLEND_ADD;
    ops.dst_alpha = GPU_ZERO;
    if (GetCombinerAlpha() >= 0)
    {
      ops.src_alpha = GPU_ONE;
    }
    else if (constant == 0)
    {
      ops.src_alpha = GPU_ZERO;
    }
    else
    {
      // The pixel's own alpha is needed for the alpha test or for the colour. Right where it is 1,
      // and close to it elsewhere.
      ops.src_alpha = GPU_CONSTANT_ALPHA;
      ops.dst_alpha = GPU_ONE_MINUS_SRC_ALPHA;
      ops.constant_alpha = constant;
    }
  }

  // The names are about which side the game sees as the front. "Back" leaves out what goes
  // counterclockwise on the screen.
  if (cull)
  {
    if (bpmem.genMode.cull_mode == CullMode::Back)
      ops.cull = GPU_CULL_FRONT_CCW;
    else if (bpmem.genMode.cull_mode == CullMode::Front)
      ops.cull = GPU_CULL_BACK_CCW;
  }
  return ops;
}

const PixelProgram& GetPixelProgram()
{
  if (!s_programs)
    s_programs = std::make_unique<std::array<ProgramSet, PROGRAM_SETS>>();

  const ProgramKey key = MakeProgramKey();
  ProgramSet& set = (*s_programs)[key.GetHash() % PROGRAM_SETS];
  for (u32 way = 0; way < set.ways.size(); ++way)
  {
    if (set.ways[way].key == key)
    {
      set.last_used = way;
      return set.ways[way].program;
    }
  }
  set.last_used ^= 1;
  CachedProgram& entry = set.ways[set.last_used];
  entry.key = key;
  CompileProgram(&entry.program);
  return entry.program;
}

// The columns (or rows) of the target whose centres are inside the viewport. Each of them stands
// for one or two of the EFB's.
static std::pair<int, int> GetVisiblePart(float start, float end, int step)
{
  constexpr float SIZE = TARGET_SIZE * 2;
  const auto round = [step](float position) {
    // (Zero for what isn't a number.)
    return static_cast<int>(
        std::ceil(std::fmin(std::fmax(position, 0.0f), SIZE) / float(step) - 0.5f));
  };
  return {round(start), round(end)};
}

// The scissor rectangle and the viewport in one. Triangles end at the edge of the viewport, which
// some games rely on: Sonic Adventure 2 draws shadows into a corner of the EFB, copies it, and only
// clears that corner.
DrawArea GetDrawArea()
{
  DrawArea area;
  const BPFunctions::ScissorResult scissors = BPFunctions::ComputeScissorRects(
      bpmem.scissorTL, bpmem.scissorBR, bpmem.scissorOffset, xfmem.viewport);
  if (scissors.rectangles.empty())
    return area;
  const BPFunctions::ScissorRect best = scissors.Best();
  const int step = 2 / g_columns_per_position;
  const auto [left, right] = GetVisiblePart(scissors.viewport_left - best.x_off,
                                            scissors.viewport_right - best.x_off, step);
  const auto [top, bottom] =
      GetVisiblePart(scissors.viewport_top - best.y_off, scissors.viewport_bottom - best.y_off, 2);
  const int x0 = std::max(best.rect.left / step, left);
  const int x1 = std::clamp((best.rect.right + step - 1) / step, 0, right);
  const int y0 = std::max(best.rect.top / 2, top);
  const int y1 = std::clamp((best.rect.bottom + 1) / 2, 0, std::min(bottom, TARGET_ROWS));
  if (x1 <= x0 || y1 <= y0)
    return area;
  area.visible = true;
  area.x_offset = float(best.x_off);
  area.y_offset = float(best.y_off);
  // The scissor is compared before the GPU flips rows: EFB row y is GPU row 512 - y.
  area.scissor[0] = u32(x0);
  area.scissor[1] = u32(TARGET_SIZE - y1);
  area.scissor[2] = u32(x1);
  area.scissor[3] = u32(TARGET_SIZE - y0);
  return area;
}

bool SetProgramTextures(const PixelProgram& program, VertexNeeds* needs)
{
  bool has_room = true;
  *needs = VertexNeeds();
  needs->num_units = program.num_units;
  needs->rgb = program.rgb;
  needs->alpha = program.alpha;
  for (int unit = 0; unit < NUM_UNITS; ++unit)
  {
    const C3D_Tex* texture = nullptr;
    if (unit < program.num_units)
    {
      needs->coord[unit] = program.coord[unit];
      texture = LoadTexture(program.texmap[unit], needs->scale[unit]);
      has_room &= texture || !HasRunOutOfTextureMemory();
    }
    if (!texture)
    {
      SetTexture(unit, GetWhiteTexture());
      continue;
    }
    // The same texture may be used with different filters.
    C3D_Tex bound = *texture;
    const TexMode0& mode = bpmem.tex.GetUnit(program.texmap[unit]).texMode0;
    C3D_TexSetFilter(&bound, mode.mag_filter == FilterMode::Linear ? GPU_LINEAR : GPU_NEAREST,
                     mode.min_filter == FilterMode::Linear ? GPU_LINEAR : GPU_NEAREST);
    C3D_TexSetWrap(&bound, Wrap(mode.wrap_s), Wrap(mode.wrap_t));
    needs->repeats[unit][0] = mode.wrap_s != WrapMode::Clamp;
    needs->repeats[unit][1] = mode.wrap_t != WrapMode::Clamp;
    SetTexture(unit, bound);
  }
  return has_room;
}
}  // namespace SW::CTRGPU
