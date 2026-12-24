// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Checks CTRVertex.cpp (GameCube vertices -> 3DS GPU vertices) against Dolphin's own vertex loader,
// transform unit and clipper, with random vertex formats and random transform state.
//
//   vertices CASES [SEED] [SHOW]     each case from scratch
//   vertices dirty CASES SEED        telling the converter only what changed = everything
//   vertices copies CASES SEED       the generated code for copying vertices = the usual code
//
// Settings (environment variables): SHADE=0 without lighting on the 3DS GPU, EXACT=0 with the 3DS
// GPU's precision, BLACK_LIGHT=1 with the lights of a scene that once went wrong.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

#include "Common/Logging/Log.h"
#include "Common/MsgHandler.h"
#include "Common/Swap.h"
#include "VideoBackends/Software/CTRVertex.h"
#include "VideoBackends/Software/Clipper.h"
#include "VideoBackends/Software/NativeVertexFormat.h"
#include "VideoBackends/Software/SetupUnit.h"
#include "VideoBackends/Software/TransformUnit.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/CPMemory.h"
#include "VideoCommon/GraphicsModSystem/Config/GraphicsMod.h"
#include "VideoCommon/GraphicsModSystem/Config/GraphicsModGroup.h"
#include "VideoCommon/IndexGenerator.h"
#include "VideoCommon/NativeVertexFormat.h"
#include "VideoCommon/Statistics.h"
#include "VideoCommon/VertexLoader.h"
#include "VideoCommon/VertexLoaderManager.h"
#include "VideoCommon/VertexLoader_Position.h"
#include "VideoCommon/VideoConfig.h"
#include "VideoCommon/XFMemory.h"
#include "arm/armcode.h"
#include "gpu/shader.h"

using namespace SW::CTRGPU;
using OpcodeDecoder::Primitive;

Statistics g_stats;
BackendInfo g_backend_info;
VideoConfig g_Config;
VideoConfig g_ActiveConfig;
static u32 g_logged_errors = 0;
namespace Common
{
namespace Log
{
void GenericLogFmtImpl(LogLevel level, LogType, const char*, int, fmt::string_view format,
                       const fmt::format_args& args)
{
  g_logged_errors += level == LogLevel::LERROR;
  static const bool print = getenv("LOG") != nullptr;
  if (print)
    printf("%s\n", fmt::vformat(format, args).c_str());
}
}  // namespace Log
bool MsgAlertFmtImpl(bool, MsgType, Log::LogType, const char*, int, fmt::string_view format,
                     const fmt::format_args&)
{
  printf("alert: %s\n", format.data());
  return true;
}
}  // namespace Common
GraphicsModGroupConfig::~GraphicsModGroupConfig() = default;
namespace VertexLoaderManager
{
Common::EnumMap<u8*, CPArray::TexCoord7> cached_arraybases;
std::array<std::array<float, 4>, 3> position_cache;
std::array<u32, 3> position_matrix_index_cache;
std::array<float, 4> normal_cache;
std::array<float, 4> tangent_cache;
std::array<float, 4> binormal_cache;
}  // namespace VertexLoaderManager

struct RefVertex
{
  double x, y, z, w;  // 3DS clip space
  u8 color[2][4];
  float tex[8][3];
};
struct RefTriangle
{
  float x[3], y[3], z[3];  // screen
  OutputVertexData v[3];
};
static std::vector<RefTriangle> g_triangles;

namespace Rasterizer
{
void DrawTriangleFrontFace(const OutputVertexData* v0, const OutputVertexData* v1,
                           const OutputVertexData* v2)
{
  RefTriangle t;
  const OutputVertexData* v[3] = {v0, v1, v2};
  for (int i = 0; i < 3; ++i)
    t.v[i] = *v[i];
  g_triangles.push_back(t);
}
void UpdateZSlope(const OutputVertexData*, const OutputVertexData*, const OutputVertexData*, s32,
                  s32)
{
}
}  // namespace Rasterizer

static std::mt19937 g_rng;
static u32 R(u32 n)
{
  return n ? g_rng() % n : 0;
}
static bool Chance(u32 percent)
{
  return R(100) < percent;
}
static float F(float lo, float hi)
{
  return lo + (hi - lo) * float(g_rng() & 0xFFFFFF) / float(0xFFFFFF);
}

static void Put16(u8* p, u16 v)
{
  v = Common::swap16(v);
  std::memcpy(p, &v, 2);
}
static void Put32(u8* p, u32 v)
{
  v = Common::swap32(v);
  std::memcpy(p, &v, 4);
}
static void PutF(u8* p, float f)
{
  u32 v;
  std::memcpy(&v, &f, 4);
  Put32(p, v);
}

static void PutComponent(u8* p, ComponentFormat format, float range, bool nan)
{
  switch (format)
  {
  case ComponentFormat::UByte:
  case ComponentFormat::Byte:
    *p = g_rng();
    break;
  case ComponentFormat::UShort:
  case ComponentFormat::Short:
    Put16(p, g_rng());
    break;
  default:
    if (nan && Chance(3))
      Put32(p, 0x7FC00000);
    else
      PutF(p, F(-range, range));
    break;
  }
}

struct Case
{
  TVtxDesc desc{};
  VAT vat{};
  Primitive primitive;
  u32 count;
  std::vector<u8> fifo;
  VertexNeeds needs;
  VertexTarget target;
};

// Everything is in arrays, as for most models in games.
static bool g_indexed = false;

static VertexComponentFormat RandomMode(u32 absent)
{
  if (Chance(absent))
    return VertexComponentFormat::NotPresent;
  return static_cast<VertexComponentFormat>(g_indexed ? 2 + R(2) : 1 + R(3));
}

static ComponentFormat RandomComponent()
{
  return static_cast<ComponentFormat>(R(5));
}

static const u32 COLOR_SIZES[6] = {2, 3, 4, 2, 3, 4};

// Vertices that mostly only need copying.
static bool g_plain = false;
constexpr u32 ARRAY_SIZE = 0x10000 * 48;
// All of emulated RAM is in one block, as on the 3DS: MEM1, and then MEM2 with the arrays.
constexpr u32 MEM1_SIZE = 24 << 20;
static u8* const g_ram = [] {
  constexpr u32 ALIGNMENT = 4096;
  u8* const memory = static_cast<u8*>(std::calloc(1, MEM1_SIZE + 12 * ARRAY_SIZE + ALIGNMENT));
  return memory + (0 - uintptr_t(memory)) % ALIGNMENT;
}();
static u8* const g_arrays = g_ram + MEM1_SIZE;
// Where MakeCase() puts them in their parts of that, how many elements there are, and where a
// vertex has the index of its element.
static u32 g_array_offset = 0;
static u32 g_array_entries[12];
static u32 g_index_offsets[12];

static ComponentFormat RandomComponentToCopy()
{
  static constexpr ComponentFormat FORMATS[] = {ComponentFormat::Byte, ComponentFormat::UByte,
                                                ComponentFormat::Short, ComponentFormat::Float};
  return g_plain ? FORMATS[R(4)] : RandomComponent();
}
// Texture coordinates can also be u16.
static ComponentFormat RandomCoordToCopy()
{
  return g_plain && Chance(25) ? ComponentFormat::UShort : RandomComponentToCopy();
}

static void MakeCase(Case& c)
{
  c.primitive = static_cast<Primitive>(0x80 >> 3);
  static const Primitive PRIMS[8] = {
      Primitive::GX_DRAW_QUADS,        Primitive::GX_DRAW_QUADS_2,
      Primitive::GX_DRAW_TRIANGLES,    Primitive::GX_DRAW_TRIANGLE_STRIP,
      Primitive::GX_DRAW_TRIANGLE_FAN, Primitive::GX_DRAW_LINES,
      Primitive::GX_DRAW_LINE_STRIP,   Primitive::GX_DRAW_POINTS};
  c.primitive = PRIMS[R(g_plain ? 5 : 8)];
  c.count = 1 + (Chance(20) ? R(300) : R(20));

  auto& d = c.desc;
  auto& g0 = c.vat.g0;
  auto& g1 = c.vat.g1;
  auto& g2 = c.vat.g2;
  g0.Hex = g_rng();
  g1.Hex = g_rng();
  g2.Hex = g_rng();
  g0.ByteDequant = true;
  g1.VCacheEnhance = true;
  d.low.PosMatIdx = Chance(25);
  const bool tex_matrices = d.low.PosMatIdx ? Chance(60) : !g_plain && Chance(20);
  for (int i = 0; i < 8; ++i)
    d.low.TexMatIdx[i] = tex_matrices && Chance(40);
  VertexComponentFormat pos = RandomMode(0);
  d.low.Position = pos;
  g0.PosFormat = RandomComponentToCopy();
  d.low.Normal = RandomMode(40);
  g0.NormalFormat = g_plain ? (Chance(40) ? ComponentFormat::Byte :
                               Chance(50) ? ComponentFormat::Short :
                                            ComponentFormat::Float) :
                              RandomComponent();
  for (int i = 0; i < 2; ++i)
    d.low.Color[i] = RandomMode(50);
  static constexpr ColorFormat WORDS[] = {ColorFormat::RGBA8888, ColorFormat::RGBA8888,
                                          ColorFormat::RGB888, ColorFormat::RGB888x};
  g0.Color0Comp = g_plain ? WORDS[R(4)] : static_cast<ColorFormat>(R(6));
  g0.Color1Comp = g_plain ? WORDS[R(4)] : static_cast<ColorFormat>(R(6));
  for (int i = 0; i < 8; ++i)
    d.high.TexCoord[i] = RandomMode(i < 3 ? 30 : 70);
  g0.Tex0CoordFormat = RandomCoordToCopy();
  g1.Tex1CoordFormat = RandomCoordToCopy();
  g1.Tex2CoordFormat = RandomCoordToCopy();
  g1.Tex3CoordFormat = RandomCoordToCopy();
  g1.Tex4CoordFormat = RandomComponent();
  g2.Tex5CoordFormat = RandomComponent();
  g2.Tex6CoordFormat = RandomComponent();
  g2.Tex7CoordFormat = RandomComponent();

  // Arrays.
  auto& entries = g_array_entries;
  const auto make_array = [&](int index, u32 element_size, auto&& fill) {
    // (Now and then the same element for all.)
    const u32 stride = Chance(3) ? 0 : element_size + (Chance(50) ? R(8) : 0);
    g_main_cp_state.array_strides[static_cast<CPArray>(index)] = stride;
    entries[index] = Chance(70) ? 40 : 700;
    // Room for any index: the loader also reads the element of a vertex that is left out.
    u8* const base = g_arrays + index * ARRAY_SIZE + g_array_offset;
    for (u32 i = 0; i < entries[index]; ++i)
      fill(base + i * stride);
    VertexLoaderManager::cached_arraybases[static_cast<CPArray>(index)] = base;
  };
  const auto fill_position = [&](u8* p) {
    const u32 n = g0.PosElements == CoordComponentCount::XYZ ? 3 : 2;
    for (u32 i = 0; i < n; ++i)
      PutComponent(p + i * GetElementSize(g0.PosFormat), g0.PosFormat, 200, false);
    return n * GetElementSize(g0.PosFormat);
  };
  const u32 normal_vectors = g0.NormalElements == NormalComponentCount::NTB ? 3 : 1;
  const auto fill_normal_vectors = [&](u8* p, u32 vectors) {
    const u32 size = GetElementSize(g0.NormalFormat);
    for (u32 v = 0; v < vectors; ++v)
    {
      // Mostly unit vectors, as in games.
      float n[3] = {F(-1, 1), F(-1, 1), F(-1, 1)};
      const float length = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
      const float scale = Chance(80) ? 1.0f / length : F(0.2, 1.8);
      for (int i = 0; i < 3; ++i)
      {
        const float value = n[i] * scale;
        u8* const q = p + (v * 3 + i) * size;
        switch (g0.NormalFormat)
        {
        case ComponentFormat::UByte:
          *q = u8(std::clamp(std::fabs(value) * 128, 0.f, 255.f));
          break;
        case ComponentFormat::Byte:
          *q = u8(s8(std::clamp(value * 64, -128.f, 127.f)));
          break;
        case ComponentFormat::UShort:
          Put16(q, u16(std::clamp(std::fabs(value) * 32768, 0.f, 65535.f)));
          break;
        case ComponentFormat::Short:
          Put16(q, u16(s16(std::clamp(value * 16384, -32768.f, 32767.f))));
          break;
        default:
          PutF(q, value);
        }
      }
    }
    return vectors * 3 * size;
  };
  const auto tex_format = [&](int i) { return c.vat.GetTexFormat(i); };
  const auto fill_tex = [&](u8* p, int i) {
    const u32 n = c.vat.GetTexElements(i) == TexComponentCount::ST ? 2 : 1;
    for (u32 k = 0; k < n; ++k)
      PutComponent(p + k * GetElementSize(tex_format(i)), tex_format(i), 3,
                   Chance(g_plain ? 1 : 10));
    return n * GetElementSize(tex_format(i));
  };
  make_array(0, 12, fill_position);
  make_array(1, 36, [&](u8* p) { fill_normal_vectors(p, 3); });
  for (int i = 0; i < 2; ++i)
  {
    make_array(2 + i, 4, [&](u8* p) {
      for (int k = 0; k < 4; ++k)
        p[k] = g_rng();
    });
  }
  for (int i = 0; i < 8; ++i)
    make_array(4 + i, 8, [&](u8* p) { fill_tex(p, i); });

  // The vertices.
  std::vector<u8>& f = c.fifo;
  f.assign(c.count * 200 + 64, 0xEE);
  u8* p = f.data();
  const u8* vertex = p;
  const auto put_index = [&](VertexComponentFormat mode, int array) {
    u32 index = R(entries[array]);
    g_index_offsets[array] = u32(p - vertex);
    if (mode == VertexComponentFormat::Index8)
      *p++ = u8(std::min(index, 254u));
    else
      Put16(p, index), p += 2;
  };
  const bool skips = Chance(10);
  for (u32 v = 0; v < c.count; ++v)
  {
    vertex = p;
    const bool reuse = v > 0 && Chance(60);
    static u8 last[9];
    if (d.low.PosMatIdx)
      *p++ = last[8] = reuse ? last[8] : u8(R(10) * 3);
    for (int i = 0; i < 8; ++i)
    {
      if (d.low.TexMatIdx[i])
        *p++ = last[i] = reuse ? last[i] : u8(R(20) * 3);
    }
    if (pos == VertexComponentFormat::Direct)
      p += fill_position(p);
    else if (skips && Chance(20))
    {
      *p++ = 0xFF;
      if (pos == VertexComponentFormat::Index16)
        *p++ = 0xFF;
    }
    else
      put_index(pos, 0);
    if (d.low.Normal == VertexComponentFormat::Direct)
      p += fill_normal_vectors(p, normal_vectors);
    else if (d.low.Normal != VertexComponentFormat::NotPresent)
    {
      const u32 n = normal_vectors == 3 && g0.NormalIndex3 ? 3 : 1;
      for (u32 k = 0; k < n; ++k)
        put_index(d.low.Normal, 1);
    }
    for (int i = 0; i < 2; ++i)
    {
      if (d.low.Color[i] == VertexComponentFormat::Direct)
      {
        const u32 n = COLOR_SIZES[u32(c.vat.GetColorFormat(i))];
        for (u32 k = 0; k < n; ++k)
          *p++ = g_rng();
      }
      else if (d.low.Color[i] != VertexComponentFormat::NotPresent)
        put_index(d.low.Color[i], 2 + i);
    }
    for (int i = 0; i < 8; ++i)
    {
      if (d.high.TexCoord[i] == VertexComponentFormat::Direct)
        p += fill_tex(p, i);
      else if (d.high.TexCoord[i] != VertexComponentFormat::NotPresent)
        put_index(d.high.TexCoord[i], 4 + i);
    }
  }
}

static void RandomMatrix34(float* m, float scale, float translation)
{
  for (int r = 0; r < 3; ++r)
  {
    for (int k = 0; k < 3; ++k)
      m[r * 4 + k] = F(-scale, scale);
    m[r * 4 + 3] = F(-translation, translation);
  }
}

// Games leave anything in what a light doesn't use. A quarter of the lights in Super Mario Galaxy 2
// shine in all directions, and theirs isn't a number. (TransformUnit doesn't take that.)
static void BreakUnusedDirections()
{
  for (int n = 0; n < 8; ++n)
  {
    Light& light = xfmem.lights[n];
    bool is_used = false;
    for (const auto* const channels : {&xfmem.color, &xfmem.alpha})
    {
      for (const LitChannel& channel : *channels)
      {
        if ((channel.GetFullLightMask() >> n & 1) == 0)
          continue;
        is_used |= channel.attnfunc == AttenuationFunc::Spec ||
                   (channel.attnfunc == AttenuationFunc::Spot &&
                    (light.cosatt[1] != 0 || light.cosatt[2] != 0 || light.distatt[1] != 0 ||
                     light.distatt[2] != 0));
      }
    }
    if (!is_used && Chance(50))
      light.ddir[R(3)] = NAN;
  }
}

// Texture coordinates that the shader can do.
static void MakePlainCoords(const TVtxDesc& desc)
{
  for (int i = 0; i < 8; ++i)
  {
    auto& info = xfmem.texMtxInfo[i];
    info.texgentype = TexGenType::Regular;
    u32 source = R(8);
    for (int k = 0; k < 8 && desc.high.TexCoord[source] == VertexComponentFormat::NotPresent; ++k)
      source = (source + 1) % 8;
    info.sourcerow = static_cast<SourceRow>(u32(SourceRow::Tex0) + source);
    info.projection = TexSize::ST;
    xfmem.postMtxInfo[i].normalize = false;
  }
  xfmem.dualTexTrans.enabled = false;
}

static void MakeState(Case& c)
{
  std::memset(static_cast<void*>(&xfmem), 0, sizeof(xfmem));
  std::memset(static_cast<void*>(&bpmem), 0, sizeof(bpmem));
  for (int i = 0; i < 64; i += 3)
  {
    if (i + 3 <= 64)
      RandomMatrix34(&xfmem.posMatrices[i * 4], 1, 100);
  }
  // The matrices texture coordinates use.
  for (int i = 30; i < 60; i += 3)
  {
    float* m = &xfmem.posMatrices[i * 4];
    RandomMatrix34(m, 2, 2);
    if (Chance(50))
    {
      std::memset(m, 0, 48);
      m[0] = F(0.1, 3);
      m[5] = F(0.1, 3);
      m[10] = 1;
      m[3] = F(-10, 10);
      m[7] = F(-10, 10);
    }
    if (Chance(5))
      std::memset(m + 8, 0, 16);
  }
  for (float& v : xfmem.normalMatrices)
    v = F(-1, 1);
  if (Chance(50))
  {
    for (int i = 0; i < 32; i += 3)
    {
      if (i + 3 > 32)
        break;
      const float a = F(0, 6.28f);
      const float m[9] = {std::cos(a), std::sin(a), 0, -std::sin(a), std::cos(a), 0, 0, 0, 1};
      std::memcpy(&xfmem.normalMatrices[i * 3], m, 36);
    }
  }
  for (int i = 0; i + 3 <= 64; i += 3)
    RandomMatrix34(&xfmem.postMatrices[i * 4], 2, 2);
  xfmem.postMatrices[61 * 4 + 0] = 1;
  xfmem.postMatrices[62 * 4 + 1] = 1;
  xfmem.postMatrices[63 * 4 + 2] = 1;

  for (Light& l : xfmem.lights)
  {
    for (u8& v : l.color)
      v = g_rng();
    const int kind = R(4);
    for (int i = 0; i < 3; ++i)
    {
      l.cosatt[i] = i == 0 ? F(0, 1) : F(-1, 1);
      l.distatt[i] = i == 0 ? F(0.5, 1) : F(0, 0.01);
      l.dpos[i] = F(-300, 300);
      l.ddir[i] = F(-1, 1);
    }
    const float n =
        1 / std::sqrt(l.ddir[0] * l.ddir[0] + l.ddir[1] * l.ddir[1] + l.ddir[2] * l.ddir[2]);
    for (float& v : l.ddir)
      v *= n;
    if (kind == 1)
    {
      // Directional, as libogc and the SDK do it.
      for (int i = 0; i < 3; ++i)
        l.dpos[i] = l.ddir[i] * 1048576.0f * 16;
    }
    if (kind == 2)
    {
      l.cosatt[0] = 1;
      l.cosatt[1] = l.cosatt[2] = 0;
      l.distatt[0] = 1;
      l.distatt[1] = l.distatt[2] = 0;
    }
    if (Chance(25))
    {
      // Switched off, sometimes with a direction that couldn't be normalized.
      l.color[0] = Chance(50) ? 255 : 0;
      l.color[1] = l.color[2] = l.color[3] = 0;
      if (Chance(50))
      {
        for (int i = 0; i < 3; ++i)
          l.dpos[i] = l.ddir[i] = NAN;
      }
    }
  }
  xfmem.numChan.numColorChans = R(3);
  for (int i = 0; i < 2; ++i)
  {
    xfmem.ambColor[i] = Chance(50) ? 0x101010FF * (1 + R(4)) : g_rng();
    xfmem.matColor[i] = Chance(50) ? 0xFFFFFFFF : g_rng();
    for (LitChannel* ch : {&xfmem.color[i], &xfmem.alpha[i]})
    {
      ch->hex = g_rng();
      ch->enablelighting = Chance(60);
      if (Chance(60))
      {
        // Few lights.
        ch->lightMask0_3 = 1 << R(4);
        ch->lightMask4_7 = 0;
      }
      if (ch->diffusefunc == static_cast<DiffuseFunc>(3))
        ch->diffusefunc = DiffuseFunc::Clamp;
    }
    if (Chance(50))
      xfmem.alpha[i].hex = xfmem.color[i].hex;
  }
  // TransformUnit multiplies the colour by a NaN with the other functions.
  for (int n = 0; n < 8; ++n)
  {
    bool comparable = true;
    for (int i = 0; i < 2; ++i)
    {
      for (const LitChannel* ch : {&xfmem.color[i], &xfmem.alpha[i]})
      {
        comparable &=
            !(ch->GetFullLightMask() >> n & 1) ||
            ((ch->attnfunc == AttenuationFunc::None || ch->attnfunc == AttenuationFunc::Dir) &&
             ch->diffusefunc != DiffuseFunc::Sign);
      }
    }
    if (!comparable && std::isnan(xfmem.lights[n].dpos[0]))
    {
      for (int i = 0; i < 3; ++i)
        xfmem.lights[n].dpos[i] = xfmem.lights[n].ddir[i] = 1;
    }
  }

  if (getenv("BLACK_LIGHT"))
  {
    // The characters in the intro of Sonic Adventure 2, which were black with a light like this.
    xfmem.numChan.numColorChans = 1;
    xfmem.color[0].hex = xfmem.color[1].hex = 0x51e;
    xfmem.alpha[0].hex = xfmem.alpha[1].hex = 0x51c;
    xfmem.ambColor[0] = 0x3d3d3dff;
    xfmem.matColor[0] = 0xe5e5ffff;
    const auto set_light = [](int i, u32 rgba, std::array<float, 3> distatt, float x, float y,
                              float z) {
      Light& l = xfmem.lights[i];
      std::memset(&l, 0, sizeof(l));
      l.color[3] = rgba >> 24;
      l.color[2] = rgba >> 16;
      l.color[1] = rgba >> 8;
      l.color[0] = rgba;
      std::memcpy(l.distatt, distatt.data(), 12);
      l.dpos[0] = x;
      l.dpos[1] = y;
      l.dpos[2] = z;
    };
    set_light(0, 0x000000ff, {4, 0, -3}, -907, 1020, 3160);
    xfmem.lights[0].cosatt[2] = 1;
    set_light(1, 0xffffffff, {0, 0, 0}, 3e4f, -6.71e3f, 9.51e4f);
    set_light(2, 0x000000ff, {0, 0, 0}, NAN, NAN, NAN);
  }

  xfmem.MatrixIndexA.PosNormalMtxIdx = R(10) * 3;
  xfmem.MatrixIndexA.Tex0MtxIdx = 30 + R(10) * 3;
  xfmem.MatrixIndexA.Tex1MtxIdx = 30 + R(10) * 3;
  xfmem.MatrixIndexA.Tex2MtxIdx = 30 + R(10) * 3;
  xfmem.MatrixIndexA.Tex3MtxIdx = 30 + R(10) * 3;
  xfmem.MatrixIndexB.Tex4MtxIdx = 30 + R(10) * 3;
  xfmem.MatrixIndexB.Tex5MtxIdx = 30 + R(10) * 3;
  xfmem.MatrixIndexB.Tex6MtxIdx = 30 + R(10) * 3;
  xfmem.MatrixIndexB.Tex7MtxIdx = 30 + R(10) * 3;

  xfmem.viewport.wd = F(50, 330);
  xfmem.viewport.ht = Chance(90) ? -F(50, 270) : F(50, 270);
  xfmem.viewport.xOrig = 342 + F(50, 330);
  xfmem.viewport.yOrig = 342 + F(50, 270);
  xfmem.viewport.zRange = Chance(70) ? 16777215.0f : F(1000, 16777215);
  xfmem.viewport.farZ = 16777215.0f;
  float* p = xfmem.projection.rawProjection.data();
  if (Chance(60))
  {
    xfmem.projection.type = ProjectionType::Perspective;
    const float n = F(0.1, 10), far = F(100, 10000);
    p[0] = F(0.5, 3);
    p[1] = Chance(80) ? 0 : F(-0.5, 0.5);
    p[2] = F(0.5, 3);
    p[3] = Chance(80) ? 0 : F(-0.5, 0.5);
    p[4] = -n / (far - n);
    p[5] = -far * n / (far - n);
  }
  else
  {
    xfmem.projection.type = ProjectionType::Orthographic;
    p[0] = 1 / F(100, 400);
    p[1] = F(-1, 1);
    p[2] = 1 / F(100, 400);
    p[3] = F(-1, 1);
    p[4] = -1 / F(100, 1000);
    p[5] = F(-1, 0);
  }
  xfmem.numTexGen.numTexGens = R(9);
  xfmem.dualTexTrans.enabled = Chance(50);
  for (u32 i = 0; i < 8; ++i)
  {
    TexMtxInfo& t = xfmem.texMtxInfo[i];
    t.hex = 0;
    t.projection = Chance(70) ? TexSize::ST : TexSize::STQ;
    t.inputform = Chance(60) ? TexInputForm::AB11 : TexInputForm::ABC1;
    t.texgentype = TexGenType::Regular;
    if (Chance(8) && i > 0)
    {
      t.texgentype = TexGenType::EmbossMap;
      t.embosssourceshift = R(i);
      t.embosslightshift = R(8);
    }
    else if (Chance(8))
    {
      t.texgentype = Chance(50) ? TexGenType::Color0 : TexGenType::Color1;
      t.inputform = TexInputForm::AB11;
    }
    t.sourcerow = Chance(75) ?
                      static_cast<SourceRow>(u32(SourceRow::Tex0) + R(Chance(60) ? 3 : 8)) :
                      static_cast<SourceRow>(R(2) ? R(2) : 3 + R(2));
    xfmem.postMtxInfo[i].hex = 0;
    xfmem.postMtxInfo[i].index = Chance(60) ? 61 : R(20) * 3;
    xfmem.postMtxInfo[i].normalize = Chance(20);
    bpmem.texcoords[i].s.scale_minus_1 = Chance(50) ? (8u << R(7)) - 1 : R(1024);
    bpmem.texcoords[i].t.scale_minus_1 = Chance(50) ? (8u << R(7)) - 1 : R(1024);
    bpmem.texcoords[i].s.line_offset = R(2);
    bpmem.texcoords[i].s.point_offset = R(2);
  }
  if (c.desc.low.PosMatIdx && Chance(70))
  {
    // Like bending models without lights in games: the normal, with the matrix of the vertex or
    // with one for all, gives the place in a picture of what is around it.
    for (LitChannel* ch : {&xfmem.color[0], &xfmem.color[1], &xfmem.alpha[0], &xfmem.alpha[1]})
      ch->enablelighting = false;
    for (u32 i = 0; i < 8; ++i)
    {
      TexMtxInfo& t = xfmem.texMtxInfo[i];
      if (!c.desc.low.TexMatIdx[i] && Chance(70))
        continue;
      t.texgentype = TexGenType::Regular;
      t.inputform = TexInputForm::ABC1;
      t.projection = Chance(80) ? TexSize::STQ : TexSize::ST;
      t.sourcerow = SourceRow::Normal;
      xfmem.postMtxInfo[i].normalize = Chance(70);
    }
    xfmem.dualTexTrans.enabled = Chance(80);
    xfmem.numTexGen.numTexGens = 1 + R(8);
  }
  bpmem.lineptwidth.hex = 0;
  bpmem.lineptwidth.linesize = 1 + R(100);
  bpmem.lineptwidth.pointsize = 1 + R(100);
  bpmem.lineptwidth.lineoff = R(8);
  bpmem.lineptwidth.pointoff = R(8);
  // Points and lines aren't culled; triangles are compared before culling.
  bpmem.genMode.cull_mode = CullMode::None;

  c.needs.num_units = R(NUM_UNITS + 1);
  for (int i = 0; i < NUM_UNITS; ++i)
  {
    c.needs.coord[i] = R(8);
    for (int k = 0; k < 2; ++k)
    {
      c.needs.scale[i][k] = 1.0f / float(8 << R(7));
      c.needs.repeats[i][k] = Chance(50);
    }
  }
  // Mostly one channel for everything.
  c.needs.rgb = static_cast<ColorSource>(R(3));
  c.needs.alpha = c.needs.rgb;
  if (Chance(30))
  {
    c.needs.rgb = static_cast<ColorSource>(R(5));
    c.needs.alpha = static_cast<ColorSource>(R(5));
  }
  c.target = {342, 342, 1.0f / 512};
}

// As in SWVertexLoader.cpp.
template <typename T, typename I>
static T ReadNormalized(I value)
{
  return (T)value;
}

static void ReadFloats(float* dst, const u8* vertex, const AttributeFormat& f, int n)
{
  if (!f.enable)
    return;
  int i = 0;
  for (; i < std::min(f.components, n); ++i)
    std::memcpy(&dst[i], vertex + f.offset + 4 * i, 4);
  for (; i < n; ++i)
    dst[i] = 0;
}

static void ParseVertex(InputVertexData* v, const u8* vertex, const PortableVertexDeclaration& d)
{
  std::memset(static_cast<void*>(v), 0, sizeof(*v));
  v->posMtx = xfmem.MatrixIndexA.PosNormalMtxIdx;
  v->texMtx = {u8(xfmem.MatrixIndexA.Tex0MtxIdx), u8(xfmem.MatrixIndexA.Tex1MtxIdx),
               u8(xfmem.MatrixIndexA.Tex2MtxIdx), u8(xfmem.MatrixIndexA.Tex3MtxIdx),
               u8(xfmem.MatrixIndexB.Tex4MtxIdx), u8(xfmem.MatrixIndexB.Tex5MtxIdx),
               u8(xfmem.MatrixIndexB.Tex6MtxIdx), u8(xfmem.MatrixIndexB.Tex7MtxIdx)};
  ReadFloats(&v->position.x, vertex, d.position, 3);
  const std::array<float, 4>* caches[3] = {&VertexLoaderManager::normal_cache,
                                           &VertexLoaderManager::tangent_cache,
                                           &VertexLoaderManager::binormal_cache};
  for (int i = 0; i < 3; ++i)
  {
    if (d.normals[i].enable)
      ReadFloats(&v->normal[i].x, vertex, d.normals[i], 3);
    else
      std::memcpy(&v->normal[i].x, caches[i]->data(), 12);
  }
  const auto color = [&](std::array<u8, 4>& out, const AttributeFormat& f) {
    if (f.enable)
    {
      for (int i = 0; i < 4; ++i)
        out[3 - i] = vertex[f.offset + i];
    }
    else
    {
      out.fill(0xFF);
    }
  };
  if (d.colors[0].enable)
  {
    color(v->color[0], d.colors[0]);
    color(v->color[1], d.colors[1]);
  }
  else
  {
    color(v->color[0], d.colors[1]);
    v->color[1].fill(0xFF);
  }
  for (int i = 0; i < 8; ++i)
  {
    ReadFloats(&v->texCoords[i].x, vertex, d.texcoords[i], 2);
    if (d.texcoords[i].enable && d.texcoords[i].components >= 3)
    {
      float m;
      std::memcpy(&m, vertex + d.texcoords[i].offset + 8, 4);
      v->texMtx[i] = u8(m);
    }
  }
  if (d.posmtx.enable)
    v->posMtx = vertex[d.posmtx.offset];
}

static int g_shown = 0, g_show = 10;
static u64 g_errors[8];
static double g_worst[8];

static void Describe(const Case& c, u64 id)
{
  printf(
      "case %llu: prim %d count %u pos mode %d fmt %d elem %d frac %d matidx %d | normal mode %d "
      "fmt %d ntb %d i3 %d | colors %d %d (fmt %d %d) | needs units %d coord %d %d %d channel %d\n",
      (unsigned long long)id, int(c.primitive), c.count, int(c.desc.low.Position.Value()),
      int(c.vat.g0.PosFormat.Value()), int(c.vat.g0.PosElements.Value()), int(c.vat.g0.PosFrac),
      int(c.desc.low.PosMatIdx), int(c.desc.low.Normal.Value()), int(c.vat.g0.NormalFormat.Value()),
      int(c.vat.g0.NormalElements.Value()), int(c.vat.g0.NormalIndex3),
      int(c.desc.low.Color[0].Value()), int(c.desc.low.Color[1].Value()),
      int(c.vat.GetColorFormat(0)), int(c.vat.GetColorFormat(1)), c.needs.num_units,
      c.needs.coord[0], c.needs.coord[1], c.needs.coord[2],
      int(c.needs.rgb) * 10 + int(c.needs.alpha));
}

struct OutVertex
{
  double clip[4];
  double color[4];  // 0 to 255
  double tex[3][2];
};

static const u8 SHADER_FILE[] = {
#include "VideoBackends/Software/CTRGPUShader.inc"
};
static pica::Program g_programs[3];  // CTRGPUDraw, CTRGPUShade, CTRGPUSkin
static float g_shader_uniforms[96][4];
static pica::Shader g_shader;
static u64 g_shader_vertices = 0;

static void LoadShaders()
{
  for (int i = 0; i < 3; ++i)
  {
    if (!g_programs[i].Load(SHADER_FILE, sizeof(SHADER_FILE), 1 + i))
      printf("no shader %d\n", i), exit(1);
  }
}

// Gives the shader the uniforms of a draw.
static void SetShader(const VertexConverter& conv, bool shade, bool exact)
{
  const bool skin = conv.GetLayout().matrix_indices;
  const pica::Program& program = g_programs[skin ? 2 : shade];
  for (auto& u : g_shader_uniforms)
    for (float& v : u)
      v = NAN;
  for (int i = 0; i < 96; ++i)
  {
    if (program.constant_set[i])
      std::memcpy(g_shader_uniforms[i], program.constants[i], 16);
  }
  g_shader = {};
  g_shader.code = program.code;
  g_shader.opdescs = program.opdescs;
  g_shader.uniforms = g_shader_uniforms;
  g_shader.entry = program.entry;
  g_shader.exact = exact;
  const VertexUniforms& u = conv.GetUniforms();
  const VertexShading& s = conv.GetShading();
  const auto set = [](int first, const void* from, u32 rows) {
    for (u32 i = 0; i < rows * 4; ++i)
    {
      float v;
      std::memcpy(&v, static_cast<const u8*>(from) + i * 4, 4);
      g_shader_uniforms[first + i / 4][i % 4] = g_shader.Round(v);
    }
  };
  const u32 rows = skin  ? offsetof(VertexUniforms, ambient) / 16 :
                   shade ? offsetof(VertexUniforms, lights) / 16 +
                               (s.num_spot_lights + s.num_specular_lights) * 5 :
                           offsetof(VertexUniforms, divisors) / 16;
  set(program.Find("transform"), &u, rows);
  if (skin)
  {
    // As in the shader's source.
    set(24, xfmem.posMatrices, 64);
    set(88, u.selectors, NUM_UNITS);
    set(91, u.scales, 1);
  }
  else if (s.switches & (7 * NORMALIZES))
  {
    set(program.Find("vectors"), u.vectors, NUM_UNITS * 3);
  }
  g_shader.bools = s.switches;
  g_shader.ints[0] = (s.num_spot_lights - 1) & 0xFF | 0 << 8 | 5 << 16;
  g_shader.ints[1] = (s.num_specular_lights - 1) & 0xFF | (s.num_spot_lights * 5) << 8 | 5 << 16;
}

// One vertex as the 3DS' shader gets it.
static OutVertex RunShader(const VertexConverter& conv, const u8* p)
{
  const VertexLayout& layout = conv.GetLayout();
  float in[16][4];
  for (auto& a : in)
    a[0] = a[1] = a[2] = 0, a[3] = 1;
  const u8* const start = p;
  if (layout.position == PositionType::Short)
  {
    s16 v[4];
    std::memcpy(v, p, 8);
    for (int i = 0; i < 4; ++i)
      in[0][i] = v[i];
    p += 8;
  }
  else
  {
    std::memcpy(in[0], p, 12);
    p += 12;
  }
  if (layout.matrix_indices)
  {
    if (p - start != layout.MatrixIndicesOffset())
      printf("MatrixIndicesOffset is wrong\n");
    for (int i = 0; i < 4; ++i)
      in[6][i] = p[i];
    p += 4;
  }
  if (layout.color)
  {
    if (p - start != layout.ColorOffset())
      printf("ColorOffset is wrong\n");
    for (int i = 0; i < 4; ++i)
      in[1][i] = p[i];
    p += 4;
  }
  if (layout.normal != NormalType::None && p - start != layout.NormalOffset())
    printf("NormalOffset is wrong\n");
  if (layout.normal == NormalType::Byte)
  {
    for (int i = 0; i < 4; ++i)
      in[5][i] = s8(p[i]);
    p += 4;
  }
  else if (layout.normal == NormalType::Short)
  {
    s16 v[4];
    std::memcpy(v, p, 8);
    for (int i = 0; i < 4; ++i)
      in[5][i] = v[i];
    p += 8;
  }
  else if (layout.normal == NormalType::Float)
  {
    std::memcpy(in[5], p, 12);
    p += 12;
  }
  for (int unit = 0; unit < NUM_UNITS; ++unit)
  {
    if (p - start != layout.CoordOffset(unit))
      printf("CoordOffset is wrong\n");
    if (layout.coords[unit] == CoordType::Short)
    {
      s16 v[2];
      std::memcpy(v, p, 4);
      in[2 + unit][0] = v[0];
      in[2 + unit][1] = v[1];
      p += 4;
    }
    else if (layout.coords[unit] == CoordType::Bytes)
    {
      for (int i = 0; i < 4; ++i)
        in[2 + unit][i] = p[i];
      p += 4;
    }
    else if (layout.coords[unit] == CoordType::Float)
    {
      std::memcpy(in[2 + unit], p, 8);
      p += 8;
    }
  }
  if (p - start != layout.Stride())
    printf("Stride is wrong\n");
  for (auto& a : in)
    for (float& v : a)
      v = g_shader.Round(v);
  float result[16][4];
  for (auto& r : result)
    for (float& v : r)
      v = NAN;
  g_shader.Run(in, result);
  ++g_shader_vertices;
  OutVertex out{};
  for (int i = 0; i < 4; ++i)
  {
    out.clip[i] = result[0][i];
    out.color[i] = std::min(std::fabs(result[1][i]), 1.0f) * 255.0;
  }
  for (int unit = 0; unit < NUM_UNITS; ++unit)
  {
    for (int i = 0; i < 2; ++i)
      out.tex[unit][i] = result[2 + unit][i];
  }
  return out;
}

static double MatrixMagnitude(const float* m, const float* v)
{
  double worst = 0;
  for (int r = 0; r < 3; ++r)
  {
    double s = std::fabs(m[r * 4 + 3]);
    for (int k = 0; k < 3; ++k)
      s += std::fabs(double(m[r * 4 + k]) * v[k]);
    worst = std::max(worst, s);
  }
  return worst;
}

static bool Bad(int kind, double error, double tolerance)
{
  if (std::isnan(error))
    return true;
  g_worst[kind] = std::max(g_worst[kind], error / tolerance);
  return error > tolerance;
}

// How long a regular texture coordinate is before it is normalized.
static double VectorLength(const TexMtxInfo& info, const float* m, const InputVertexData& in)
{
  const auto source = info.sourcerow.Value();
  const u32 number = u32(source) - u32(SourceRow::Tex0);
  double v[3] = {0, 0, 1};
  if (source < SourceRow::Tex0)
  {
    const auto& from = source == SourceRow::Geom      ? in.position :
                       source == SourceRow::Normal    ? in.normal[0] :
                       source == SourceRow::BinormalT ? in.normal[1] :
                                                        in.normal[2];
    v[0] = from.x, v[1] = from.y, v[2] = from.z;
  }
  else if (number < 8)
  {
    v[0] = in.texCoords[number].x, v[1] = in.texCoords[number].y;
    for (double& value : v)
      value = std::isnan(value) ? 1 : value;
  }
  if (info.inputform == TexInputForm::AB11)
    v[2] = 1;
  double square = 0;
  for (int r = 0; r < 3; ++r)
  {
    double sum = m[r * 4 + 3];
    for (int k = 0; k < 3; ++k)
      sum += m[r * 4 + k] * v[k];
    if (r == 2 && info.projection == TexSize::ST)
      sum = 1;
    square += sum * sum;
  }
  return std::sqrt(square);
}

// Reference texture coordinate as the 3DS texture unit should get it. Returns its tolerance.
static double ReferenceCoord(const Case& c, int unit, const OutputVertexData& v,
                             const InputVertexData& in, double (&uv)[2])
{
  const int coord = c.needs.coord[unit];
  const auto& t = v.texCoords[coord];
  const double q = std::fabs(t.z) > 1e-6f ? 1.0 / t.z : 1.0;
  uv[0] = double(t.x) * q * c.needs.scale[unit][0];
  uv[1] = double(t.y) * q * c.needs.scale[unit][1];
  const float* const matrix = &xfmem.posMatrices[in.texMtx[coord] * 4];
  double magnitude = 1 + MatrixMagnitude(matrix, &in.position.x);
  for (int i = 0; i < 8; ++i)
  {
    const float uv1[3] = {in.texCoords[i].x, in.texCoords[i].y, 1};
    if (uv1[0] == uv1[0] && uv1[1] == uv1[1])
      magnitude = std::max(magnitude, MatrixMagnitude(matrix, uv1));
  }
  if (xfmem.dualTexTrans.enabled)
  {
    if (xfmem.postMtxInfo[coord].normalize)
    {
      // The shorter the vector, the more a mistake in it counts.
      const double length = VectorLength(xfmem.texMtxInfo[coord], matrix, in);
      magnitude = 1 + magnitude / std::max(length, 1e-9);
    }
    const float all[3] = {float(magnitude), float(magnitude), float(magnitude)};
    magnitude += MatrixMagnitude(&xfmem.postMatrices[xfmem.postMtxInfo[coord].index * 4], all);
  }
  const double size =
      std::max((bpmem.texcoords[coord].s.scale_minus_1 + 1) * c.needs.scale[unit][0],
               (bpmem.texcoords[coord].t.scale_minus_1 + 1) * c.needs.scale[unit][1]);
  return (magnitude * std::max(1.0, std::fabs(q)) * (1 + std::fabs(q) * magnitude) * size + 1) *
         4e-6;
}

static double CoordError(const Case& c, int unit, int axis, double got, double want)
{
  double e = got - want;
  if (c.needs.repeats[unit][axis])
    e -= 2 * std::round(e / 2);
  return std::fabs(e);
}

// Changes parts of the state the way the FIFO does, and checks that a converter that is only told
// what changed does the same as one that starts from nothing.
// Copies the parts of the shaders' numbers that `groups` (UniformGroups) says.
static void CopyUniforms(VertexUniforms* to, const VertexUniforms& from, u32 groups)
{
  const auto copy = [&](u32 group, size_t begin, size_t end) {
    if (groups & group)
      std::memcpy(reinterpret_cast<u8*>(to) + begin, reinterpret_cast<const u8*>(&from) + begin,
                  end - begin);
  };
  copy(UNIFORMS_TRANSFORM, offsetof(VertexUniforms, transform), offsetof(VertexUniforms, coords));
  copy(UNIFORMS_COORDS, offsetof(VertexUniforms, coords), offsetof(VertexUniforms, material));
  copy(UNIFORMS_MATERIAL, offsetof(VertexUniforms, material), offsetof(VertexUniforms, view));
  copy(UNIFORMS_VIEW, offsetof(VertexUniforms, view), offsetof(VertexUniforms, lights));
  copy(UNIFORMS_VECTORS, offsetof(VertexUniforms, vectors), offsetof(VertexUniforms, selectors));
  copy(UNIFORMS_SELECTORS, offsetof(VertexUniforms, selectors), sizeof(VertexUniforms));
  for (u32 i = 0; i < MAX_SHADER_LIGHTS; ++i)
  {
    const size_t begin = offsetof(VertexUniforms, lights) + i * sizeof(VertexUniforms::Light);
    copy(UNIFORMS_FIRST_LIGHT << i, begin, begin + sizeof(VertexUniforms::Light));
  }
}

// Sets everything to zero that a shader doesn't look at with these settings.
static void ClearUnusedUniforms(VertexUniforms* uniforms, const VertexShading& shading,
                                const VertexLayout& layout)
{
  const u32 lights = shading.num_spot_lights + shading.num_specular_lights;
  std::memset(static_cast<void*>(&uniforms->lights[lights]), 0,
              (MAX_SHADER_LIGHTS - lights) * sizeof(uniforms->lights[0]));
  if (!(shading.switches & IS_LIT))
  {
    std::memset(uniforms->ambient, 0, sizeof(uniforms->ambient));
    std::memset(uniforms->view, 0, sizeof(uniforms->view));
    std::memset(uniforms->normals, 0, sizeof(uniforms->normals));
  }
  if (!layout.matrix_indices)
    std::memset(uniforms->scales, 0, sizeof(uniforms->scales));
}

static int TestDirtyBits(u64 cases, u32 seed)
{
  struct Range
  {
    u32 start, words, step;
  };
  static constexpr Range XF_MEMORY[] = {
      {0x000, 0x100, 4}, {0x000, 0x100, 12}, {0x400, 0x60, 3},
      {0x400, 0x60, 9},  {0x500, 0x100, 12}, {0x600, 0x80, 16},
  };
  static constexpr Range XF_REGISTERS[] = {
      {0x1009, 9, 1}, {0x100a, 8, 1}, {0x1012, 1, 1}, {0x1018, 2, 1}, {0x1018, 2, 2},
      {0x101a, 6, 6}, {0x1020, 7, 7}, {0x103f, 1, 1}, {0x1040, 8, 1}, {0x1050, 8, 1},
  };
  static constexpr Range BP_REGISTERS[] = {{0x22, 1, 1}, {0x30, 16, 1}, {0x20, 2, 2}};
  static VertexConverter incremental;
  // Only gets the numbers that TakeChangedUniforms() names.
  static VertexUniforms followed_uniforms;
  // Only gets the rows of matrices that are marked as changed.
  static std::array<float, 256> followed_matrices;
  static XFMemory other_xf;
  static BPMemory other_bp;
  u64 failed = 0, compared = 0, found = 0;
  for (u64 id = 0; id < cases; ++id)
  {
    g_rng.seed(seed * 1000003u + u32(id));
    incremental.StoreLastNormal();
    Case c;
    MakeCase(c);
    Case other;
    MakeState(other);
    std::memcpy(static_cast<void*>(&other_xf), &xfmem, sizeof(xfmem));
    std::memcpy(static_cast<void*>(&other_bp), &bpmem, sizeof(bpmem));
    MakeState(c);
    DirectDraw::MarkAllDirty();
    const bool can_shade = id % 4 != 0, can_skin = id % 4 > 1;
    incremental.SetShaderCanShade(can_shade);
    incremental.SetShaderCanSkin(can_skin);
    incremental.SetFormat(c.desc, c.vat);
    // Copy code gets another number when it's made again, after there was no more room for it. So
    // there has to be enough for the whole case, and none may be left from before: that for lines
    // isn't copied.
    ForgetCopyCode();
    incremental.Update(DirectDraw::DIRTY_ALL, ~u64(0), c.needs, c.target, Primitive::GX_DRAW_LINES);
    const u8* const memory_end = g_arrays + 12 * ARRAY_SIZE;
    incremental.SetMemoryEnd(memory_end);
    for (int step = 0; step < 6; ++step)
    {
      if (step > 0)
      {
        if (Chance(20))
        {
          // (The arrays change here. Games don't do that before drawing without normals.)
          incremental.StoreLastNormal();
          MakeCase(c);
          incremental.SetFormat(c.desc, c.vat);
          DirectDraw::s_dirty |= DirectDraw::DIRTY_FORMAT;
        }
        if (Chance(20))
        {
          if (Chance(50))
            c.needs = other.needs;
          DirectDraw::s_dirty |= Chance(50) ? DirectDraw::DIRTY_TEV : DirectDraw::DIRTY_TEXTURES;
        }
        for (int changes = R(4); changes > 0; --changes)
        {
          const int kind = R(3);
          u32* const mem =
              kind < 2 ? reinterpret_cast<u32*>(&xfmem) : reinterpret_cast<u32*>(&bpmem);
          const u32* const from =
              kind < 2 ? reinterpret_cast<u32*>(&other_xf) : reinterpret_cast<u32*>(&other_bp);
          const Range r = kind == 0 ? XF_MEMORY[R(std::size(XF_MEMORY))] :
                          kind == 1 ? XF_REGISTERS[R(std::size(XF_REGISTERS))] :
                                      BP_REGISTERS[R(std::size(BP_REGISTERS))];
          const u32 start = r.start + R(r.words / r.step) * r.step;
          if (!std::memcmp(mem + start, from + start, r.step * 4))
            continue;
          std::memcpy(mem + start, from + start, r.step * 4);
          if (kind == 0)
          {
            DirectDraw::OnXFMemoryWrite(start, r.step);
          }
          else
          {
            for (u32 i = 0; i < r.step; ++i)
              kind == 1 ? DirectDraw::OnXFRegisterWrite(start + i) :
                          DirectDraw::OnBPWrite(start + i);
          }
        }
      }
      const auto normal = VertexLoaderManager::normal_cache;
      const auto tangent = VertexLoaderManager::tangent_cache;
      const auto binormal = VertexLoaderManager::binormal_cache;
      struct Result
      {
        VertexLayout layout;
        VertexUniforms uniforms;
        VertexShading shading;
        std::array<float, 12> normals;
        bool is_copied;
        VertexConverter::CopySource copy_source;
        VertexConverter::Counts counts;
        std::vector<u8> vertices;
        std::vector<u16> indices;
      } results[2];
      VertexConverter fresh;
      fresh.SetShaderCanShade(can_shade);
      fresh.SetShaderCanSkin(can_skin);
      fresh.SetFormat(c.desc, c.vat);
      fresh.SetMemoryEnd(memory_end);
      for (int k = 0; k < 2; ++k)
      {
        VertexConverter& v = k ? incremental : fresh;
        Result& r = results[k];
        VertexLoaderManager::normal_cache = normal;
        VertexLoaderManager::tangent_cache = tangent;
        VertexLoaderManager::binormal_cache = binormal;
        if (k)
        {
          v.Update(DirectDraw::s_dirty, DirectDraw::s_changed_matrix_rows, c.needs, c.target,
                   c.primitive);
        }
        else
        {
          v.Update(DirectDraw::DIRTY_ALL, ~u64(0), c.needs, c.target, c.primitive);
        }
        r.layout = v.GetLayout();
        r.shading = v.GetShading();
        r.uniforms = v.GetUniforms();
        ClearUnusedUniforms(&r.uniforms, r.shading, r.layout);
        r.is_copied = v.GetCopySource(&r.copy_source);
        r.vertices.resize(VertexConverter::MaxVertices(c.primitive, c.count) * r.layout.Stride());
        r.indices.resize(VertexConverter::MaxIndices(c.primitive, c.count));
        r.counts =
            v.Convert(c.primitive, c.count, c.fifo.data(), r.vertices.data(), r.indices.data(), 5);
        // (The last normals as they are after this draw.)
        VertexConverter copy = v;
        copy.StoreLastNormal();
        for (int i = 0; i < 4; ++i)
        {
          r.normals[i] = VertexLoaderManager::normal_cache[i];
          r.normals[4 + i] = VertexLoaderManager::tangent_cache[i];
          r.normals[8 + i] = VertexLoaderManager::binormal_cache[i];
        }
      }
      CopyUniforms(&followed_uniforms, incremental.GetUniforms(),
                   incremental.TakeChangedUniforms());
      VertexUniforms followed = followed_uniforms;
      ClearUnusedUniforms(&followed, results[1].shading, results[1].layout);
      const u32 dirty = DirectDraw::s_dirty;
      DirectDraw::s_dirty = 0;
      for (u64 rows = std::exchange(DirectDraw::s_changed_matrix_rows, 0); rows; rows &= rows - 1)
      {
        const u32 first = std::countr_zero(rows) * 4;
        std::copy_n(&xfmem.posMatrices[first], 4, &followed_matrices[first]);
      }
      ++compared;
      const char* what = nullptr;
      if (c.count != 0)
      {
        // Where Dolphin's vertex loaders would read the first vertex's position (or normal).
        const u8* first = c.fifo.data() + std::popcount(c.desc.low.Hex & 0x1FF);
        const auto array_data = [&](VertexComponentFormat type, CPArray array) -> const u8* {
          const u32 none = type == VertexComponentFormat::Index8 ? 0xFF : 0xFFFF;
          const u32 index =
              type == VertexComponentFormat::Index8 ? first[0] : first[0] << 8 | first[1];
          return index == none ? nullptr :
                                 VertexLoaderManager::cached_arraybases[array] +
                                     index * g_main_cp_state.array_strides[array];
        };
        const u8* expected = nullptr;
        if (IsIndexed(c.desc.low.Position))
        {
          expected = array_data(c.desc.low.Position, CPArray::Position);
        }
        else if (IsIndexed(c.desc.low.Normal))
        {
          first += VertexLoader_Position::GetSize(c.desc.low.Position, c.vat.g0.PosFormat,
                                                  c.vat.g0.PosElements);
          expected = array_data(c.desc.low.Normal, CPArray::Normal);
        }
        found += expected != nullptr;
        if (incremental.FindArrayData(c.fifo.data()) != expected)
          what = "array data";
      }
      if (what)
        ;
      else if (std::memcmp(followed_matrices.data(), xfmem.posMatrices, sizeof(followed_matrices)))
        what = "matrix rows";
      else if (!(results[0].layout == results[1].layout))
        what = "layout";
      else if (!(results[0].shading == results[1].shading))
        what = "shading";
      else if (std::memcmp(&results[0].uniforms, &results[1].uniforms, sizeof(results[0].uniforms)))
        what = "uniforms";
      else if (std::memcmp(&results[1].uniforms, &followed, sizeof(followed)))
        what = "changed uniforms";
      else if (results[0].is_copied != results[1].is_copied ||
               (results[0].is_copied && !(results[0].copy_source == results[1].copy_source)))
        what = "copy code";
      else if (std::memcmp(&results[0].normals, &results[1].normals, sizeof(results[0].normals)))
        what = "last normal";
      else if (results[0].counts.vertices != results[1].counts.vertices ||
               results[0].indices != results[1].indices)
        what = "indices";
      else if (results[0].vertices != results[1].vertices)
        what = "vertices";
      if (what)
      {
        if (failed++ < 5)
        {
          Describe(c, id);
          printf("  step %d, dirty %x: other %s\n", step, dirty, what);
        }
        break;
      }
    }
  }
  printf("dirty bits: %llu cases, %llu draws compared (%llu with arrays), %llu failed\n",
         (unsigned long long)cases, (unsigned long long)compared, (unsigned long long)found,
         (unsigned long long)failed);
  return failed != 0;
}

// Copies runs of draws with generated code, and compares with what Convert() makes of them.
static int TestCopies(u64 cases, u32 seed)
{
  static VertexConverter conv, reference;
  LoadShaders();
  u64 failed = 0, draws = 0, copied = 0, copied_vertices = 0, with_code = 0, stopped = 0,
      compared = 0, with_matrices = 0, with_bytes = 0;
  const int show = getenv("SHOW") ? atoi(getenv("SHOW")) : 5;
  g_arm.model = false;
  for (u64 id = 0; id < cases; ++id)
  {
    g_rng.seed(seed * 1000003u + u32(id));
    conv.StoreLastNormal();
    reference.StoreLastNormal();
    g_plain = Chance(90);
    Case c;
    MakeCase(c);
    MakeState(c);
    if (g_plain && Chance(80))
    {
      MakePlainCoords(c.desc);
      if (Chance(80))
        c.needs.alpha = c.needs.rgb = static_cast<ColorSource>(R(3));
    }
    const bool shade = R(8) != 0, skin = shade && R(8) != 0;
    const u8* const memory_end = g_arrays + 12 * ARRAY_SIZE;
    const u32 memory = R(40);
    for (VertexConverter* v : {&conv, &reference})
    {
      v->SetShaderCanShade(shade);
      v->SetShaderCanSkin(skin);
      v->SetFormat(c.desc, c.vat);
      v->Update(DirectDraw::DIRTY_ALL, ~u64(0), c.needs, c.target, c.primitive);
    }
    // Without enough memory after the arrays, nothing may be copied from them.
    const u8* const allowed_end = memory == 0 ? g_arrays + R(ARRAY_SIZE / 2) : memory_end;
    conv.SetMemoryEnd(allowed_end);

    // Some draws of these vertices, as the game sends them.
    VertexLoader loader(c.desc, c.vat);
    const u32 src_stride = loader.m_vertex_size;
    std::vector<u8> fifo(R(4), 0xEE);
    const u32 fifo_start = u32(fifo.size());
    const u32 num_draws = 1 + R(12);
    u32 total = 0;
    for (u32 i = 0; i < num_draws; ++i)
    {
      const bool lines = c.primitive >= Primitive::GX_DRAW_LINES;
      const u32 primitive = lines ? u32(c.primitive) : R(5);
      const u32 count = Chance(3) ? R(c.count + 1) : R(12);
      fifo.push_back(u8(0x80 | primitive << 3 | R(8)));
      fifo.push_back(u8(count >> 8));
      fifo.push_back(u8(count));
      for (u32 k = 0; k < count; ++k)
      {
        const u8* const vertex = c.fifo.data() + R(c.count) * src_stride;
        fifo.insert(fifo.end(), vertex, vertex + src_stride);
      }
      total += count;
    }
    const u32 fifo_end = u32(fifo.size());
    fifo.resize(fifo_end + 32, 0xEE);
    const u8* const begin = fifo.data() + fifo_start;
    const u8* const end = fifo.data() + fifo_end;

    const VertexLayout layout = conv.GetLayout();
    const u32 stride = layout.Stride();
    const u32 max_vertices = total * 4;
    const u32 first = Chance(90) ? R(1000) : 0x10000 - max_vertices;
    struct Output
    {
      std::vector<u8> vertices;
      std::vector<u16> indices;
      u32 num_vertices = 0, num_indices = 0;
    } outputs[2];
    for (Output& o : outputs)
    {
      o.vertices.assign(max_vertices * stride + 64, 0xAB);
      o.indices.assign(max_vertices * 6 + 64, 0xABAB);
    }
    const auto convert = [&](VertexConverter& v, Output& o, const u8* command) {
      const u32 count = DirectDraw::GetVertexCount(command);
      if (count != 0)
      {
        const auto counts = v.Convert(DirectDraw::GetPrimitive(command), count, command + 3,
                                      o.vertices.data() + o.num_vertices * stride,
                                      o.indices.data() + o.num_indices, first + o.num_vertices);
        o.num_vertices += counts.vertices;
        o.num_indices += counts.indices;
      }
      return command + 3 + count * src_stride;
    };
    for (const u8* command = begin; command != end;)
      command = convert(reference, outputs[0], command);

    const char* what = nullptr;
    Output& o = outputs[1];
    // The code may read this much after the vertices.
    g_arm.readable = {{u32(uintptr_t(fifo.data())), u32(uintptr_t(end + 4)), "vertices"},
                      {u32(uintptr_t(g_arrays)), u32(uintptr_t(memory_end)), "arrays"},
                      {u32(uintptr_t(&conv)) - 0x10000, 0xFFFFF000, "stack"}};
    bool any = false;
    for (const u8* command = begin; command != end;)
    {
      u32 room = Chance(80) ? max_vertices : o.num_vertices + R(20);
      u32 index_room = Chance(80) ? u32(o.indices.size() - 64) : o.num_indices + R(60);
      VertexOutput out{
          .vertices = o.vertices.data() + o.num_vertices * stride,
          .indices = o.indices.data() + o.num_indices,
          .num_vertices = first + o.num_vertices,
          .max_vertices = first + room,
          .indices_end = o.indices.data() + index_room,
      };
      const u32 before = out.num_vertices;
      extern uint32_t g_stack_begin, g_stack_end;
      g_arm.writable = {{u32(uintptr_t(out.vertices)),
                         u32(uintptr_t(out.vertices + (room - o.num_vertices) * stride)), "output"},
                        {g_stack_begin, g_stack_end, "stack"}};
      const u8* const next = conv.CopyDraws(command, end, &out);
      any |= next != command;
      copied_vertices += out.num_vertices - before;
      if (out.num_vertices > first + room || out.indices > o.indices.data() + index_room)
        what = "too much";
      o.num_vertices = u32(out.vertices - o.vertices.data()) / std::max(stride, 1u);
      if (o.num_vertices != out.num_vertices - first)
        what = "number of vertices";
      o.num_indices = u32(out.indices - o.indices.data());
      for (const u8* p = command; p != next; p += 3 + DirectDraw::GetVertexCount(p) * src_stride)
        ++copied;
      command = next;
      if (command == end)
        break;
      ++stopped;
      command = convert(conv, o, command);
    }
    if (any && IsIndexed(c.desc.low.Position) &&
        g_arrays + 0xFFFF * g_main_cp_state.array_strides[CPArray::Position] + 16 > allowed_end)
      what = "arrays too close to the end of the memory";
    with_code += any;
    with_matrices += any && layout.matrix_indices;
    with_bytes += any && std::ranges::count(layout.coords, CoordType::Bytes) != 0;
    draws += num_draws;

    // What isn't used can be anything: also what is left of draws that the code couldn't do.
    for (Output& output : outputs)
    {
      output.vertices.resize(output.num_vertices * stride);
      output.indices.resize(output.num_indices);
      for (u32 i = 0; i < output.num_vertices; ++i)
      {
        u8* const v = output.vertices.data() + i * stride;
        if (layout.position == PositionType::Short)
          v[6] = v[7] = 0;
        if (layout.normal == NormalType::Byte)
          v[layout.NormalOffset() + 3] = 0;
        if (layout.normal == NormalType::Short)
          v[layout.NormalOffset() + 6] = v[layout.NormalOffset() + 7] = 0;
      }
    }
    compared += outputs[0].num_vertices;
    if (what)
      ;
    else if (outputs[0].num_vertices != outputs[1].num_vertices)
      what = "other number of vertices";
    else if (outputs[0].num_indices != outputs[1].num_indices ||
             outputs[0].indices != outputs[1].indices)
      what = "other indices";
    else if (outputs[0].vertices != outputs[1].vertices)
      what = "other vertices";
    else
    {
      std::array<float, 4> normals[2][3];
      for (int k = 0; k < 2; ++k)
      {
        VertexConverter copy = k ? conv : reference;
        VertexLoaderManager::normal_cache = VertexLoaderManager::tangent_cache =
            VertexLoaderManager::binormal_cache = {};
        copy.StoreLastNormal();
        normals[k][0] = VertexLoaderManager::normal_cache;
        normals[k][1] = VertexLoaderManager::tangent_cache;
        normals[k][2] = VertexLoaderManager::binormal_cache;
      }
      if (std::memcmp(normals[0], normals[1], sizeof(normals[0])))
        what = "other last normal";
    }
    if (what && failed++ < u64(show))
    {
      Describe(c, id);
      printf("  %s: %u and %u vertices, stride %u -> %u, %u draws\n", what, outputs[0].num_vertices,
             outputs[1].num_vertices, src_stride, stride, num_draws);
      for (u32 i = 0; i < outputs[0].num_vertices * stride; ++i)
      {
        if (outputs[0].vertices[i] != outputs[1].vertices[i])
        {
          printf("  vertex %u, byte %u: %02x, expected %02x\n", i / stride, i % stride,
                 outputs[1].vertices[i], outputs[0].vertices[i]);
          break;
        }
      }
    }
  }
  printf("copies: %llu cases (%llu copied something, %llu with own matrices, %llu with u16 "
         "coordinates), %llu of %llu draws and %llu of %llu vertices copied, %llu failed\n",
         (unsigned long long)cases, (unsigned long long)with_code,
         (unsigned long long)with_matrices, (unsigned long long)with_bytes,
         (unsigned long long)copied, (unsigned long long)draws, (unsigned long long)copied_vertices,
         (unsigned long long)compared, (unsigned long long)failed);
  return failed != 0;
}

int main(int argc, char** argv)
{
  if (argc > 3 && !strcmp(argv[1], "copies"))
    return TestCopies(strtoull(argv[2], nullptr, 0), strtoul(argv[3], nullptr, 0));
  if (argc > 3 && !strcmp(argv[1], "dirty"))
    return TestDirtyBits(strtoull(argv[2], nullptr, 0), strtoul(argv[3], nullptr, 0));
  const u64 cases = argc > 1 ? strtoull(argv[1], nullptr, 0) : 1000;
  const u32 seed = argc > 2 ? strtoul(argv[2], nullptr, 0) : 1;
  g_show = argc > 3 ? atoi(argv[3]) : 10;
  u64 failed = 0, vertices_checked = 0, triangles_checked = 0, color_off_by_one = 0;
  u64 drawn = 0, color_histogram[6] = {}, in_shader[7] = {};
  static VertexConverter conv;
  LoadShaders();
  // SHADE=0: only the simple shader; EXACT=0: with the 3DS' precision.
  const char* const shade_setting = getenv("SHADE");
  const bool exact = !getenv("EXACT") || atoi(getenv("EXACT"));
  for (auto* cache : {&VertexLoaderManager::normal_cache, &VertexLoaderManager::tangent_cache,
                      &VertexLoaderManager::binormal_cache})
    cache->fill(0);
  VertexLoaderManager::normal_cache[0] = 1;

  for (u64 id = 0; id < cases; ++id)
  {
    g_rng.seed(seed * 1000003u + u32(id));
    Case c;
    MakeCase(c);
    MakeState(c);
    bool ok = true;
    const auto fail = [&](const char* what, auto... args) {
      if (ok)
      {
        ++failed;
        if (g_shown < g_show)
          Describe(c, id);
      }
      ok = false;
      if (g_shown < g_show)
      {
        printf("  ");
        printf(what, args...);
        printf("\n");
        ++g_shown;
      }
    };

    // Reference.
    const auto normal_before = VertexLoaderManager::normal_cache;
    const auto tangent_before = VertexLoaderManager::tangent_cache;
    const auto binormal_before = VertexLoaderManager::binormal_cache;
    VertexLoader loader(c.desc, c.vat);
    const auto& decl = loader.m_native_vtx_decl;
    std::vector<u8> native(c.count * decl.stride + 256);
    const u32 loaded = loader.RunVertices(c.fifo.data(), native.data(), c.count);
    std::vector<InputVertexData> in(loaded);
    std::vector<OutputVertexData> ref(loaded);
    const auto normal_after = VertexLoaderManager::normal_cache;
    const auto tangent_after = VertexLoaderManager::tangent_cache;
    const auto binormal_after = VertexLoaderManager::binormal_cache;
    for (u32 i = 0; i < loaded; ++i)
    {
      ParseVertex(&in[i], native.data() + i * decl.stride, decl);
      std::memset(static_cast<void*>(&ref[i]), 0, sizeof(ref[i]));
      TransformUnit::TransformPosition(&in[i], &ref[i]);
      TransformUnit::TransformNormal(&in[i], &ref[i]);
      TransformUnit::TransformColor(&in[i], &ref[i]);
      TransformUnit::TransformTexCoord(&in[i], &ref[i]);
    }

    // The converter.
    VertexLoaderManager::normal_cache = normal_before;
    VertexLoaderManager::tangent_cache = tangent_before;
    VertexLoaderManager::binormal_cache = binormal_before;
    const bool shade = shade_setting ? atoi(shade_setting) != 0 : R(4) != 0;
    conv.SetShaderCanShade(shade);
    conv.SetShaderCanSkin(shade && R(8) != 0);
    conv.SetFormat(c.desc, c.vat);
    BreakUnusedDirections();
    conv.Update(DirectDraw::DIRTY_ALL, ~u64(0), c.needs, c.target, c.primitive);
    SetShader(conv, shade, exact);
    const u32 stride = conv.GetLayout().Stride();
    const u32 max_vertices = VertexConverter::MaxVertices(c.primitive, c.count);
    const u32 max_indices = VertexConverter::MaxIndices(c.primitive, c.count);
    std::vector<u8> out(max_vertices * stride + 64, 0xAB);
    std::vector<u16> indices(max_indices + 8, 0xABAB);
    const u32 first = R(100);
    const auto counts =
        conv.Convert(c.primitive, c.count, c.fifo.data(), out.data(), indices.data(), first);
    if (counts.vertices > max_vertices || counts.indices > max_indices)
      fail("too many: %u/%u vertices, %u/%u indices", counts.vertices, max_vertices, counts.indices,
           max_indices);
    for (int i = 0; i < 64; ++i)
    {
      if (out[max_vertices * stride + i] != 0xAB)
        fail("wrote past the vertices");
    }
    for (int i = 0; i < 8; ++i)
    {
      if (indices[max_indices + i] != 0xABAB)
        fail("wrote past the indices");
    }
    // (The loader numbers its last vertex before it leaves out skipped ones.)
    conv.StoreLastNormal();
    if (loaded == c.count && c.desc.low.Normal != VertexComponentFormat::NotPresent)
    {
      if (std::memcmp(&normal_after, &VertexLoaderManager::normal_cache, 12) ||
          std::memcmp(&tangent_after, &VertexLoaderManager::tangent_cache, 12) ||
          std::memcmp(&binormal_after, &VertexLoaderManager::binormal_cache, 12))
        fail("normal cache differs");
    }

    const bool expand = c.primitive >= Primitive::GX_DRAW_LINES;
    const auto color_wanted = [&](const OutputVertexData& v) {
      std::array<u8, 4> color{};
      for (int k = 0; k < 4; ++k)
      {
        const int a = v.color[0][k], b = v.color[1][k];
        switch (k == 3 ? c.needs.alpha : c.needs.rgb)
        {
        case ColorSource::None:
          color[k] = 0;
          break;
        case ColorSource::Channel0:
          color[k] = a;
          break;
        case ColorSource::Channel1:
          color[k] = b;
          break;
        case ColorSource::Sum:
          color[k] = std::min(a + b, 255);
          break;
        case ColorSource::Product:
          color[k] = std::lround(a * b / 255.0);
          break;
        }
      }
      return color;
    };
    ++drawn;
    in_shader[0] += (conv.GetShading().switches & IS_LIT) != 0;
    in_shader[1] += (conv.GetShading().switches & (7 * USES_POSITION)) != 0;
    in_shader[2] += (conv.GetShading().switches & (7 * USES_NORMAL)) != 0;
    in_shader[3] += (conv.GetShading().switches & (7 * DIVIDES)) != 0;
    in_shader[4] += (conv.GetShading().switches & (7 * NORMALIZES)) != 0;
    in_shader[5] += conv.GetLayout().matrix_indices;
    in_shader[6] += std::ranges::count(conv.GetLayout().coords, CoordType::Bytes) != 0;
    if (!expand)
    {
      if (counts.vertices != loaded)
      {
        fail("%u vertices, expected %u", counts.vertices, loaded);
        continue;
      }
      for (u32 i = 0; i < loaded && ok; ++i)
      {
        const OutVertex v = RunShader(conv, out.data() + i * stride);
        const OutputVertexData& r = ref[i];
        ++vertices_checked;
        // Position in 3DS clip space.
        const double s = c.target.scale;
        const auto& vp = xfmem.viewport;
        const auto& pp = r.projectedPosition;
        const double w = pp.w;
        const double x = pp.x * double(vp.wd) * s + w * ((vp.xOrig - c.target.x_offset) * s - 1);
        const double y = -pp.y * double(vp.ht) * s + w * (1 - (vp.yOrig - c.target.y_offset) * s);
        const double depth = (pp.z * double(vp.zRange) + w * vp.farZ) / 16777216.0;
        const double z = -((w - depth) * (1 - 2 * DEPTH_MARGIN) + DEPTH_MARGIN * w);
        const double size =
            MatrixMagnitude(&xfmem.posMatrices[in[i].posMtx * 4], &in[i].position.x);
        const auto& p = xfmem.projection.rawProjection;
        const double tol_x =
            1e-6 * (size * (std::fabs(p[0]) + std::fabs(p[1]) + 1) + std::fabs(p[1]) + 1);
        const double tol_y =
            1e-6 * (size * (std::fabs(p[2]) + std::fabs(p[3]) + 1) + std::fabs(p[3]) + 1);
        const double tol_z = 1e-6 * (size * (std::fabs(p[4]) + 1) + std::fabs(p[5]) + 1);
        const double precision = exact ? 1 : 64;
        if (Bad(0, std::fabs(v.clip[0] - x), tol_x * precision * std::max(1.0, exact ? 0.0 : s)) ||
            Bad(0, std::fabs(v.clip[1] - y), tol_y * precision * std::max(1.0, exact ? 0.0 : s)))
          fail("vertex %u: position %g %g, expected %g %g (w %g)", i, v.clip[0], v.clip[1], x, y,
               w);
        if (Bad(1, std::fabs(v.clip[2] - z), tol_z * precision))
          fail("vertex %u: depth %g, expected %g (w %g)", i, v.clip[2], z, w);
        if (Bad(2, std::fabs(v.clip[3] - w), 1e-6 * (size + 1) * precision))
          fail("vertex %u: w %g, expected %g", i, v.clip[3], w);

        const auto color = color_wanted(r);
        for (int k = 0; k < 4; ++k)
        {
          // The shader's colours aren't rounded in between.
          const bool lit = (conv.GetShading().switches & IS_LIT) != 0;
          const double off = std::fabs(v.color[k] - color[k]);
          ++color_histogram[std::min(int(off + 0.5), 5)];
          if (std::lround(off) == 1)
            ++color_off_by_one;
          if (!(off <= (lit ? 2.05 : 1.01)))
            fail("vertex %u: colour %g %g %g %g, expected %d %d %d %d (color %08x %08x alpha %08x "
                 "%08x, switches %x)",
                 i, v.color[0], v.color[1], v.color[2], v.color[3], color[0], color[1], color[2],
                 color[3], xfmem.color[0].hex, xfmem.color[1].hex, xfmem.alpha[0].hex,
                 xfmem.alpha[1].hex, conv.GetShading().switches);
        }
        for (int unit = 0; unit < c.needs.num_units; ++unit)
        {
          if (c.needs.coord[unit] >= xfmem.numTexGen.numTexGens)
            continue;
          double uv[2];
          const double tolerance = ReferenceCoord(c, unit, r, in[i], uv) * precision;
          // (The shader doesn't have the special case for q = 0 if that depends on the vertex.)
          if ((conv.GetShading().switches & (DIVIDES << unit)) &&
              std::fabs(r.texCoords[c.needs.coord[unit]].z) < 1e-6f)
          {
            continue;
          }
          for (int k = 0; k < 2; ++k)
          {
            if (std::isnan(uv[k]) || std::fabs(uv[k]) > 1e7)
              continue;
            const double e = CoordError(c, unit, k, v.tex[unit][k], uv[k]);
            if (Bad(3, e, tolerance))
              fail(
                  "vertex %u: unit %d (coord %d, source %d type %d proj %d dual %d norm %d, layout "
                  "%d) %c = %g, expected %g, tolerance %g",
                  i, unit, c.needs.coord[unit],
                  int(xfmem.texMtxInfo[c.needs.coord[unit]].sourcerow.Value()),
                  int(xfmem.texMtxInfo[c.needs.coord[unit]].texgentype.Value()),
                  int(xfmem.texMtxInfo[c.needs.coord[unit]].projection.Value()),
                  int(xfmem.dualTexTrans.enabled),
                  int(xfmem.postMtxInfo[c.needs.coord[unit]].normalize),
                  int(conv.GetLayout().coords[unit]), "uv"[k], v.tex[unit][k], uv[k], tolerance);
          }
        }
      }
      // Indices.
      static u16 reference_indices[8192];
      static IndexGenerator generator;
      static bool initialised = false;
      if (!initialised)
      {
        generator.Init();
        initialised = true;
      }
      generator.Start(reference_indices);
      generator.AddIndices(c.primitive, loaded);
      const u32 n = generator.GetIndexLen();
      if (n != counts.indices)
      {
        fail("%u indices, expected %u", counts.indices, n);
      }
      else
      {
        for (u32 i = 0; i + 3 <= n; i += 3)
        {
          const u32 a[3] = {u32(indices[i] - first), u32(indices[i + 1] - first),
                            u32(indices[i + 2] - first)};
          bool same = false;
          for (int k = 0; k < 3; ++k)
          {
            same |= a[k] == reference_indices[i] && a[(k + 1) % 3] == reference_indices[i + 1] &&
                    a[(k + 2) % 3] == reference_indices[i + 2];
          }
          if (!same)
          {
            fail("triangle %u is %u %u %u, expected %u %u %u", i / 3, a[0], a[1], a[2],
                 reference_indices[i], reference_indices[i + 1], reference_indices[i + 2]);
            break;
          }
        }
      }
      continue;
    }

    // Lines and points: compare what the clipper gives, for whole primitives that aren't clipped.
    SetupUnit setup;
    setup.Init(c.primitive);
    const u32 per_primitive = c.primitive == Primitive::GX_DRAW_POINTS ? 1 : 2;
    const u32 step = c.primitive == Primitive::GX_DRAW_LINES ? 2 : 1;
    u32 vertex = 0;
    u32 checked_until = 0;
    std::vector<OutVertex> got(counts.vertices);
    for (u32 i = 0; i < counts.vertices; ++i)
      got[i] = RunShader(conv, out.data() + i * stride);
    for (u32 i = 0; i < counts.indices; ++i)
    {
      if (indices[i] < first || u32(indices[i] - first) >= counts.vertices)
        fail("index %u out of range", i);
    }
    (void)checked_until;
    for (u32 i = 0; i + per_primitive <= loaded && ok; i += step)
    {
      // Which ones did the converter leave out? The same rule as the converter's, with room for
      // rounding.
      const auto near_distance = [&](const OutputVertexData& v) {
        const auto& p = v.projectedPosition;
        const double d =
            (p.z * double(xfmem.viewport.zRange) + p.w * double(xfmem.viewport.farZ)) / 16777216.0;
        return p.w - ((p.w - d) * (1 - 2 * DEPTH_MARGIN) + DEPTH_MARGIN * p.w);
      };
      bool near = false, far_side = false;
      for (u32 k = 0; k < per_primitive; ++k)
      {
        const double z = near_distance(ref[i + k]);
        const double w = ref[i + k].projectedPosition.w;
        if (std::fabs(z) < 1e-3 * (1 + std::fabs(w)) || std::fabs(w) < 1e-2)
          near = true;
        if (z < 0 || w <= 0)
          far_side = true;
      }
      if (near)
        break;  // too close to tell whether it is drawn; the rest can't be matched up
      if (far_side)
      {
        // Dropped only if all of its vertices are in front, or w is negative.
        bool all = true;
        for (u32 k = 0; k < per_primitive; ++k)
          all &= near_distance(ref[i + k]) < 0;
        if (per_primitive == 1 && !all)
          continue;
        if (!all)
          break;
        continue;
      }
      g_triangles.clear();
      if (per_primitive == 1)
      {
        OutputVertexData center = ref[i];
        Clipper::ProcessPoint(&center);
      }
      else
      {
        // No clipping, so that whole lines are compared.
        OutputVertexData a = ref[i], b = ref[i + 1];
        const auto mask = [](const OutputVertexData& v) {
          const auto& p = v.projectedPosition;
          return p.w - p.x < 0 || p.x + p.w < 0 || p.w - p.y < 0 || p.y + p.w < 0 ||
                 p.w * p.z > 0 || p.z + p.w < 0;
        };
        if (mask(a) || mask(b))
        {
          vertex += 4;
          continue;
        }
        Clipper::Init();
        Clipper::ProcessLine(&a, &b);
        // Which way a line gets wider is a matter of rounding when it is (nearly) a dot or exactly
        // diagonal.
        const double dx = std::fabs(b.screenPosition.x - a.screenPosition.x);
        const double dy = std::fabs(b.screenPosition.y - a.screenPosition.y);
        if (std::fabs(dx - dy) < 0.02 || std::max(dx, dy) < 0.02)
        {
          vertex += 4;
          continue;
        }
      }
      if (vertex + 4 > counts.vertices)
      {
        fail("primitive %u is missing", i);
        break;
      }
      // All corners of the two triangles must be among the four vertices.
      for (const RefTriangle& t : g_triangles)
      {
        ++triangles_checked;
        for (const OutputVertexData& corner : t.v)
        {
          const double x = (corner.screenPosition.x - c.target.x_offset) * c.target.scale - 1;
          const double y = 1 - (corner.screenPosition.y - c.target.y_offset) * c.target.scale;
          const double z = DepthToClip(corner.screenPosition.z / 16777216.0f);
          bool found = false;
          char differs[160] = "";  // how the one at the same place is different
          for (u32 k = 0; k < 4 && !found; ++k)
          {
            const OutVertex& g = got[vertex + k];
            const double tolerance = 2e-3 * (1 + std::fabs(x) + std::fabs(y)) *
                                     std::max(1.0, 1 / double(corner.projectedPosition.w));
            if (std::fabs(g.clip[0] - x) > tolerance || std::fabs(g.clip[1] - y) > tolerance ||
                std::fabs(g.clip[2] - z) > 1e-3 || g.clip[3] != 1)
              continue;
            bool same = true;
            const auto color = color_wanted(corner);
            for (int q = 0; q < 4; ++q)
              same &= std::fabs(g.color[q] - int(color[q])) <= 1.01;
            if (!same)
              snprintf(differs, sizeof(differs), ", which has another colour");
            for (int unit = 0; unit < c.needs.num_units; ++unit)
            {
              if (c.needs.coord[unit] >= xfmem.numTexGen.numTexGens)
                continue;
              double uv[2];
              const double tolerance2 =
                  std::max(ReferenceCoord(c, unit, corner, in[i], uv),
                           ReferenceCoord(c, unit, corner, in[i + per_primitive - 1], uv));
              for (int k2 = 0; k2 < 2; ++k2)
              {
                if (std::isnan(uv[k2]) || std::fabs(uv[k2]) > 1e7)
                  continue;
                if (CoordError(c, unit, k2, g.tex[unit][k2], uv[k2]) <= tolerance2 * 2)
                  continue;
                same = false;
                snprintf(differs, sizeof(differs),
                         ", which has %c = %g for unit %d, expected %g, tolerance %g", "uv"[k2],
                         g.tex[unit][k2], unit, uv[k2], tolerance2 * 2);
              }
            }
            found = same;
          }
          if (!found)
          {
            fail("primitive %u: no corner at %g %g %g (have %g %g | %g %g | %g %g | %g %g%s)", i, x,
                 y, z, got[vertex].clip[0], got[vertex].clip[1], got[vertex + 1].clip[0],
                 got[vertex + 1].clip[1], got[vertex + 2].clip[0], got[vertex + 2].clip[1],
                 got[vertex + 3].clip[0], got[vertex + 3].clip[1], differs);
            break;
          }
        }
        if (!ok)
          break;
      }
      vertex += 4;
    }
  }
  printf("%llu cases, %llu failed; %llu vertices, %llu line/point triangles checked; %llu colour "
         "components off by one\n",
         (unsigned long long)cases, (unsigned long long)failed,
         (unsigned long long)vertices_checked, (unsigned long long)triangles_checked,
         (unsigned long long)color_off_by_one);
  printf("in the shader: lights %llu, coordinates from positions %llu, normals %llu, divided %llu, "
         "normalized %llu, own matrices %llu, u16 coordinates %llu of %llu draws\n",
         (unsigned long long)in_shader[0], (unsigned long long)in_shader[1],
         (unsigned long long)in_shader[2], (unsigned long long)in_shader[3],
         (unsigned long long)in_shader[4], (unsigned long long)in_shader[5],
         (unsigned long long)in_shader[6], (unsigned long long)drawn);
  printf("colours off by 0: %llu, 1: %llu, 2: %llu, 3: %llu, 4: %llu, more: %llu; %.1f "
         "instructions a vertex\n",
         (unsigned long long)color_histogram[0], (unsigned long long)color_histogram[1],
         (unsigned long long)color_histogram[2], (unsigned long long)color_histogram[3],
         (unsigned long long)color_histogram[4], (unsigned long long)color_histogram[5],
         double(g_shader.executed) / 1);
  printf("largest error / tolerance: x,y %.3f  depth %.3f  w %.3f  texture %.3f\n", g_worst[0],
         g_worst[1], g_worst[2], g_worst[3]);
  return failed != 0;
}
