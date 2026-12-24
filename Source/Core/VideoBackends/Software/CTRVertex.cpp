// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoBackends/Software/CTRVertex.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>
#include <utility>
#include <vector>

#include "Common/Inline.h"
#include "Common/Swap.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/VertexLoaderManager.h"

namespace SW::CTRGPU
{
using namespace DirectDraw;

namespace
{
using OpcodeDecoder::Primitive;

constexpr u32 WHITE = 0xFFFFFFFF;

// Texture coordinate offsets of wide lines and points (BPS_LineWidth).
constexpr float LINE_POINT_OFFSETS[8] = {0, 1 / 16.f, 1 / 8.f, 1 / 4.f, 1 / 2.f, 1, 1, 1};

std::vector<u8> s_kept_vertices;

DOLPHIN_FORCE_INLINE u32 Load32(const void* p)
{
  u32 v;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

DOLPHIN_FORCE_INLINE u16 Load16(const void* p)
{
  u16 v;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

DOLPHIN_FORCE_INLINE void Store32(void* p, u32 v)
{
  std::memcpy(p, &v, sizeof(v));
}

DOLPHIN_FORCE_INLINE void StoreFloat(void* p, float v)
{
  std::memcpy(p, &v, sizeof(v));
}

// Swaps the bytes of both halves.
DOLPHIN_FORCE_INLINE u32 SwapHalves(u32 v)
{
#ifdef __arm__
  u32 result;
  asm("rev16 %0, %1" : "=r"(result) : "r"(v));
  return result;
#else
  return ((v & 0x00FF00FF) << 8) | ((v >> 8) & 0x00FF00FF);
#endif
}

DOLPHIN_FORCE_INLINE float Sqrt(float v)
{
#ifdef __arm__
  float result;
  asm("vsqrt.f32 %0, %1" : "=t"(result) : "t"(v));
  return result;
#else
  return std::sqrt(v);
#endif
}

// Big-endian components as they are in memory.
template <typename T>
DOLPHIN_FORCE_INLINE T ReadComponent(const u8* p)
{
  if constexpr (sizeof(T) == 1)
  {
    return static_cast<T>(*p);
  }
  else if constexpr (sizeof(T) == 2)
  {
    return static_cast<T>(Common::swap16(Load16(p)));
  }
  else
  {
    const u32 raw = Common::swap32(Load32(p));
    float v;
    std::memcpy(&v, &raw, sizeof(v));
    return v;
  }
}

template <typename T>
DOLPHIN_FORCE_INLINE float ReadScaled(const u8* p, float scale)
{
  if constexpr (std::is_same_v<T, float>)
    return ReadComponent<float>(p);
  else
    return static_cast<float>(ReadComponent<T>(p)) * scale;
}

// Where each vertex finds an attribute: in the vertex itself, or through an index into an array.
struct DirectFetch
{
  const u8* src;
  u32 stride;

  DOLPHIN_FORCE_INLINE const u8* Next()
  {
    const u8* const p = src;
    src += stride;
    return p;
  }
};

template <typename Index>
struct IndexedFetch
{
  const u8* src;
  u32 stride;
  const u8* base;
  u32 array_stride;

  DOLPHIN_FORCE_INLINE const u8* Next()
  {
    const u32 index = ReadComponent<Index>(src);
    src += stride;
    return base + index * array_stride;
  }
};

// Calls f with the way to fetch an attribute (`Attribute` is private to the converter).
template <typename Attribute, typename F>
DOLPHIN_FORCE_INLINE void WithFetch(const Attribute& a, const u8* src, u32 stride, F&& f)
{
  if (a.mode == VertexComponentFormat::Direct)
  {
    f(DirectFetch{src + a.offset, stride});
    return;
  }
  const u8* const base = VertexLoaderManager::cached_arraybases[a.array] + a.skip;
  const u32 array_stride = g_main_cp_state.array_strides[a.array];
  if (a.mode == VertexComponentFormat::Index8)
    f(IndexedFetch<u8>{src + a.offset, stride, base, array_stride});
  else
    f(IndexedFetch<u16>{src + a.offset, stride, base, array_stride});
}

// Calls f with a value of the C++ type of a component format.
template <typename F>
DOLPHIN_FORCE_INLINE void WithComponentType(u8 format, F&& f)
{
  switch (static_cast<ComponentFormat>(format))
  {
  case ComponentFormat::UByte:
    f(u8{});
    break;
  case ComponentFormat::Byte:
    f(s8{});
    break;
  case ComponentFormat::UShort:
    f(u16{});
    break;
  case ComponentFormat::Short:
    f(s16{});
    break;
  default:
    f(float{});
    break;
  }
}

// Formats that the 3DS GPU can read as signed 16-bit numbers.
bool FitsShort(u8 format)
{
  const auto f = static_cast<ComponentFormat>(format);
  return f == ComponentFormat::UByte || f == ComponentFormat::Byte || f == ComponentFormat::Short;
}

bool IsFloat(u8 format)
{
  return format >= static_cast<u8>(ComponentFormat::Float);
}

template <ColorFormat Format>
DOLPHIN_FORCE_INLINE u32 ReadColor(const u8* p)
{
  constexpr u32 OPAQUE = 0xFF000000;
  if constexpr (Format == ColorFormat::RGB565)
  {
    const u32 v = Common::swap16(Load16(p));
    u32 c = ((v >> 8) & 0xF8) | ((v << 5) & 0xFC00) | ((v << 19) & 0xF80000);
    c |= ((c >> 5) & 0x070007) | ((c >> 6) & 0x000300);
    return c | OPAQUE;
  }
  else if constexpr (Format == ColorFormat::RGB888 || Format == ColorFormat::RGB888x)
  {
    return Load32(p) | OPAQUE;
  }
  else if constexpr (Format == ColorFormat::RGBA4444)
  {
    const u32 v = Load16(p);
    const u32 c = (v & 0xF0) | ((v & 0x0F) << 12) | ((v & 0xF000) << 8) | ((v & 0x0F00) << 20);
    return c | (c >> 4);
  }
  else if constexpr (Format == ColorFormat::RGBA6666)
  {
    const u32 v = (u32(p[0]) << 16) | (u32(p[1]) << 8) | p[2];
    const u32 c = ((v >> 16) & 0xFC) | ((v >> 2) & 0xFC00) | ((v << 12) & 0xFC0000) |
                  ((v << 26) & 0xFC000000);
    return c | ((c >> 6) & 0x03030303);
  }
  else
  {
    return Load32(p);
  }
}

float SafeDivide(float n, float d)
{
  if (d == 0)
    return n > 0 ? 1.0f : 0.0f;
  return n / d;
}

// XF colours are 0xRRGGBBAA; vertices have the red byte first.
u32 VertexColor(u32 xf_color)
{
  return Common::swap32(xf_color);
}

float ColorByte(u32 color, int component)
{
  return static_cast<float>((color >> (8 * component)) & 0xFF);
}

const float* PositionMatrix(u32 index)
{
  return &xfmem.posMatrices[(index & 63) * 4];
}

const float* NormalMatrix(u32 index)
{
  return &xfmem.normalMatrices[(index & 31) * 3];
}

// As in DirectDraw::s_changed_matrix_rows.
u64 PositionMatrixRows(u32 index)
{
  return u64(7) << (index & 63);
}

u32 CoordMatrixIndex(int coord)
{
  const u32 hex = coord < 4 ? xfmem.MatrixIndexA.Hex : xfmem.MatrixIndexB.Hex;
  // Index A: the position matrix, then texture coordinates 0 to 3. Index B: 4 to 7.
  const int shift = coord < 4 ? 6 * (coord + 1) : 6 * (coord - 4);
  return (hex >> shift) & 63;
}

void TransformPoints(const float* m, const float (*in)[3], float (*out)[3], u32 count)
{
  const float m00 = m[0], m01 = m[1], m02 = m[2], m03 = m[3];
  const float m10 = m[4], m11 = m[5], m12 = m[6], m13 = m[7];
  const float m20 = m[8], m21 = m[9], m22 = m[10], m23 = m[11];
  for (u32 i = 0; i < count; ++i)
  {
    const float x = in[i][0], y = in[i][1], z = in[i][2];
    out[i][0] = m00 * x + m01 * y + m02 * z + m03;
    out[i][1] = m10 * x + m11 * y + m12 * z + m13;
    out[i][2] = m20 * x + m21 * y + m22 * z + m23;
  }
}

void TransformVectors(const float* m, const float (*in)[3], float (*out)[3], u32 count)
{
  const float m00 = m[0], m01 = m[1], m02 = m[2];
  const float m10 = m[3], m11 = m[4], m12 = m[5];
  const float m20 = m[6], m21 = m[7], m22 = m[8];
  for (u32 i = 0; i < count; ++i)
  {
    const float x = in[i][0], y = in[i][1], z = in[i][2];
    out[i][0] = m00 * x + m01 * y + m02 * z;
    out[i][1] = m10 * x + m11 * y + m12 * z;
    out[i][2] = m20 * x + m21 * y + m22 * z;
  }
}

void Normalize(float (*v)[3], u32 count)
{
  for (u32 i = 0; i < count; ++i)
  {
    const float x = v[i][0], y = v[i][1], z = v[i][2];
    const float square = x * x + y * y + z * z;
    float scale;
    // Most normals are a unit long already, or nearly (they are rounded to bytes): two terms of
    // the series of 1 / sqrt(square) do, and save the square root and the division.
    const float off = square - 1.0f;
    if (off < 0.06f && off > -0.06f)
      scale = 1.0f - off * (0.5f - 0.375f * off);
    else if (square > 0.0f)
      scale = 1.0f / Sqrt(square);
    else
      scale = 0.0f;
    v[i][0] = x * scale;
    v[i][1] = y * scale;
    v[i][2] = z * scale;
  }
}

template <size_t Rows>
void SetIdentity(float (&m)[Rows][4])
{
  std::memset(m, 0, sizeof(m));
  for (size_t i = 0; i < Rows; ++i)
    m[i][i] = 1.0f;
}

template <typename T>
void WriteTriangle(T*& out, u32 a, u32 b, u32 c)
{
  out[0] = static_cast<T>(a);
  out[1] = static_cast<T>(b);
  out[2] = static_cast<T>(c);
  out += 3;
}

// The same triangles, in the same order and with the same winding, as Dolphin's IndexGenerator.
// Returns where the next ones go.
u16* WriteIndices(Primitive primitive, u32 count, u32 first, u16* out)
{
  switch (primitive)
  {
  case Primitive::GX_DRAW_QUADS:
  case Primitive::GX_DRAW_QUADS_2:
  {
    u32 i = 0;
    for (; i + 4 <= count; i += 4)
    {
      const u32 v = first + i;
      WriteTriangle(out, v, v + 1, v + 2);
      WriteTriangle(out, v, v + 2, v + 3);
    }
    // Three left over vertices are a triangle.
    if (i + 3 == count)
      WriteTriangle(out, first + i, first + i + 1, first + i + 2);
    break;
  }
  case Primitive::GX_DRAW_TRIANGLES:
    for (u32 i = 0; i + 3 <= count; i += 3)
      WriteTriangle(out, first + i, first + i + 1, first + i + 2);
    break;
  case Primitive::GX_DRAW_TRIANGLE_STRIP:
  {
    // Two indices at a time: v and v + 1, v + 2 and v + 1, v + 3 and v + 2 are two triangles.
    u32 a = first | (first + 1) << 16;
    u32 b = (first + 2) | (first + 1) << 16;
    u32 c = (first + 3) | (first + 2) << 16;
    for (; count >= 4; count -= 2)
    {
      Store32(out, a);
      Store32(out + 2, b);
      Store32(out + 4, c);
      out += 6;
      a += 0x00020002;
      b += 0x00020002;
      c += 0x00020002;
    }
    if (count == 3)
    {
      Store32(out, a);
      out[2] = static_cast<u16>(b);
      out += 3;
    }
    break;
  }
  case Primitive::GX_DRAW_TRIANGLE_FAN:
    for (u32 i = 2; i < count; ++i)
      WriteTriangle(out, first, first + i - 1, first + i);
    break;
  default:
    break;
  }
  return out;
}

bool IsLineOrPoint(Primitive primitive)
{
  return primitive >= Primitive::GX_DRAW_LINES;
}

u32 PositionSize(PositionType type)
{
  return type == PositionType::Short ? 8 : 12;
}

u32 NormalSize(NormalType type)
{
  constexpr u8 SIZES[] = {0, 4, 8, 12};
  return SIZES[static_cast<u8>(type)];
}

u32 CoordSize(CoordType type)
{
  return type == CoordType::None ? 0 : type == CoordType::Float ? 8 : 4;
}

// The type of the 3DS vertex' normal for a GameCube format.
NormalType GetNormalType(u8 format)
{
  switch (static_cast<ComponentFormat>(format))
  {
  case ComponentFormat::Byte:
    return NormalType::Byte;
  case ComponentFormat::Short:
    return NormalType::Short;
  default:
    return NormalType::Float;
  }
}

template <size_t N>
bool AreBelow(float limit, const float (&values)[N])
{
  return std::ranges::all_of(values, [limit](float v) { return std::fabs(v) < limit; });
}

// IsGpuFloat() for many numbers, without moving them to the floating-point unit: the largest of
// their bits, less the sign.
class LargestFloat
{
public:
  DOLPHIN_FORCE_INLINE void Add(u32 bits) { m_largest = std::max(m_largest, bits << 1); }
  bool IsGpuFloat() const { return m_largest < LIMIT; }

  static constexpr u32 LIMIT = std::bit_cast<u32>(MAX_GPU_FLOAT) << 1;

private:
  u32 m_largest = 0;
};

template <size_t Rows, size_t N>
bool AreGpuFloats(const float (&rows)[Rows][N])
{
  LargestFloat largest;
  for (const auto& row : rows)
  {
    for (const float& value : row)
      largest.Add(Load32(&value));
  }
  return largest.IsGpuFloat();
}

// Something else in the place of numbers that aren't for the GPU.
DOLPHIN_FORCE_INLINE u32 ReplaceBadFloat(u32 bits, u32 replacement)
{
  return (bits << 1) < LargestFloat::LIMIT ? bits : replacement;
}
}  // namespace

u32 MixChannels(const VertexNeeds& needs, u32 color0, u32 color1)
{
  const auto mix = [&](ColorSource source, int shift) {
    const u32 a = (color0 >> shift) & 0xFF, b = (color1 >> shift) & 0xFF;
    switch (source)
    {
    case ColorSource::Channel0:
      return a << shift;
    case ColorSource::Channel1:
      return b << shift;
    case ColorSource::Sum:
      return std::min(a + b, 255u) << shift;
    case ColorSource::Product:
      return (a * b + 127) / 255 << shift;
    default:
      return 0u;
    }
  };
  return mix(needs.rgb, 0) | mix(needs.rgb, 8) | mix(needs.rgb, 16) | mix(needs.alpha, 24);
}

u32 VertexLayout::MatrixIndicesOffset() const
{
  return PositionSize(position);
}

u32 VertexLayout::ColorOffset() const
{
  return MatrixIndicesOffset() + (matrix_indices ? 4 : 0);
}

u32 VertexLayout::NormalOffset() const
{
  return ColorOffset() + (color ? 4 : 0);
}

u32 VertexLayout::CoordOffset(int unit) const
{
  u32 offset = NormalOffset() + NormalSize(normal);
  for (int i = 0; i < unit; ++i)
    offset += CoordSize(coords[i]);
  return offset;
}

u32 VertexLayout::Stride() const
{
  return CoordOffset(NUM_UNITS);
}

VertexConverter::VertexConverter()
{
  m_coord_index_offset.fill(-1);
  m_block.src = nullptr;
  m_block.count = 0;
  m_block.valid = 0;
}

void VertexConverter::SetFormat(const TVtxDesc& desc, const VAT& vat)
{
  if (desc.low.Normal == VertexComponentFormat::NotPresent ||
      vat.g0.NormalElements != NormalComponentCount::NTB)
  {
    StoreLastNormal();
  }

  u32 offset = 0;
  const auto index_size = [](VertexComponentFormat mode) {
    return mode == VertexComponentFormat::Index8 ? 1u : 2u;
  };

  m_position_index_offset = -1;
  if (desc.low.PosMatIdx)
    m_position_index_offset = static_cast<int>(offset++);
  for (size_t i = 0; i < 8; ++i)
  {
    m_coord_index_offset[i] = -1;
    if (desc.low.TexMatIdx[i])
      m_coord_index_offset[i] = static_cast<int>(offset++);
  }

  const auto component_scale = [](ComponentFormat format, u32 frac) {
    return format >= ComponentFormat::Float ? 1.0f : 1.0f / static_cast<float>(1u << frac);
  };

  m_position = {};
  m_position.mode = desc.low.Position;
  m_position.format = static_cast<u8>(vat.g0.PosFormat.Value());
  m_position.elements = vat.g0.PosElements == CoordComponentCount::XYZ ? 3 : 2;
  m_position.offset = offset;
  m_position.array = CPArray::Position;
  m_position.scale = component_scale(vat.g0.PosFormat, vat.g0.PosFrac);
  if (m_position.mode == VertexComponentFormat::Direct)
    offset += m_position.elements * GetElementSize(vat.g0.PosFormat);
  else if (m_position.mode != VertexComponentFormat::NotPresent)
    offset += index_size(m_position.mode);

  const VertexComponentFormat normal_mode = desc.low.Normal;
  const ComponentFormat normal_format = vat.g0.NormalFormat;
  const bool has_tangents = vat.g0.NormalElements == NormalComponentCount::NTB;
  const u32 normal_size = 3 * GetElementSize(normal_format);
  for (u32 i = 0; i < 3; ++i)
  {
    Attribute& a = m_normals[i];
    a = {};
    if (normal_mode == VertexComponentFormat::NotPresent || (i > 0 && !has_tangents))
      continue;
    a.mode = normal_mode;
    a.format = static_cast<u8>(normal_format);
    a.elements = 3;
    a.array = CPArray::Normal;
    // 1.6 and 1.14 fixed point; the unsigned formats, which no game should use, 1.7 and 1.15.
    static constexpr float SCALES[4] = {1 / 128.f, 1 / 64.f, 1 / 32768.f, 1 / 16384.f};
    a.scale = IsFloat(a.format) ? 1.0f : SCALES[a.format];
    a.offset = offset;
    if (normal_mode == VertexComponentFormat::Direct)
    {
      offset += normal_size;
    }
    else
    {
      a.skip = static_cast<u8>(i * normal_size);
      // One index for all three vectors, or one for each.
      const bool last = i == (has_tangents ? 2u : 0u);
      if (vat.g0.NormalIndex3 || last)
        offset += index_size(normal_mode);
    }
  }

  for (u32 i = 0; i < 2; ++i)
  {
    Attribute& a = m_colors[i];
    a = {};
    a.mode = desc.low.Color[i];
    a.format = static_cast<u8>(vat.GetColorFormat(i));
    a.array = CPArray::Color0 + static_cast<u8>(i);
    a.offset = offset;
    if (a.mode == VertexComponentFormat::Direct)
    {
      static constexpr u8 SIZES[8] = {2, 3, 4, 2, 3, 4, 0, 0};
      offset += SIZES[a.format & 7];
    }
    else if (a.mode != VertexComponentFormat::NotPresent)
    {
      offset += index_size(a.mode);
    }
  }
  // A lone second colour is used for the first channel.
  if (m_colors[0].mode == VertexComponentFormat::NotPresent)
  {
    m_colors[0] = m_colors[1];
    m_colors[1].mode = VertexComponentFormat::NotPresent;
  }

  for (u32 i = 0; i < 8; ++i)
  {
    Attribute& a = m_coords[i];
    a = {};
    a.mode = desc.high.TexCoord[i];
    const ComponentFormat format = vat.GetTexFormat(i);
    a.format = static_cast<u8>(format);
    a.elements = vat.GetTexElements(i) == TexComponentCount::ST ? 2 : 1;
    a.array = CPArray::TexCoord0 + static_cast<u8>(i);
    a.scale = component_scale(format, vat.GetTexFrac(i));
    a.offset = offset;
    if (a.mode == VertexComponentFormat::Direct)
      offset += a.elements * GetElementSize(format);
    else if (a.mode != VertexComponentFormat::NotPresent)
      offset += index_size(a.mode);
  }
  m_src_stride = offset;
}

void VertexConverter::Update(u32 dirty, u64 dirty_rows, const VertexNeeds& needs,
                             const VertexTarget& target, Primitive primitive)
{
  const bool expand = IsLineOrPoint(primitive);
  if (expand != m_expand)
  {
    m_expand = expand;
    dirty = DIRTY_ALL;
  }
  const bool needs_changed = (dirty & (DIRTY_TEV | DIRTY_TEXTURES)) != 0 && !(needs == m_needs);
  if (needs_changed)
    m_needs = needs;

  if (dirty & (DIRTY_FORMAT | DIRTY_CHANNELS | DIRTY_LIGHTS))
  {
    m_channels[0].valid = false;
    m_channels[1].valid = false;
  }
  for (int channel = 0; channel < 2; ++channel)
  {
    if (m_needs.UsesChannel(channel) && !m_channels[channel].valid)
      PlanChannel(channel);
  }

  const bool shader_skins = CanShaderSkin();
  if (shader_skins != m_shader_skins)
  {
    m_shader_skins = m_layout.matrix_indices = shader_skins;
    dirty = DIRTY_ALL;
  }

  if (dirty & (DIRTY_FORMAT | DIRTY_VIEWPORT | DIRTY_SCISSOR))
    PlanView(target);
  // Games load a matrix for nearly every model. That mustn't cost more than it has to: most of the
  // rest stays as it is then.
  const bool matrix_changed =
      !HasOwnMatrices() &&
      (dirty_rows & PositionMatrixRows(xfmem.MatrixIndexA.PosNormalMtxIdx)) != 0;
  if (matrix_changed || (dirty & (DIRTY_FORMAT | DIRTY_MATRIX_INDEX | DIRTY_VIEWPORT |
                                  DIRTY_SCISSOR | DIRTY_LINE_WIDTH)))
  {
    PlanPosition(target);
  }
  const bool coords_changed = needs_changed || (dirty_rows & m_coord_rows) != 0 ||
                              (dirty & (DIRTY_FORMAT | DIRTY_POST_MATRICES | DIRTY_MATRIX_INDEX |
                                        DIRTY_TEXGENS | DIRTY_COORD_SCALE)) != 0;
  if (coords_changed)
    PlanCoords(m_needs);
  const bool colors_changed =
      needs_changed || (dirty & (DIRTY_FORMAT | DIRTY_CHANNELS | DIRTY_LIGHTS)) != 0;
  if (colors_changed)
    PlanColors();
  if (coords_changed || colors_changed || matrix_changed ||
      (dirty & (DIRTY_NORMAL_MATRICES | DIRTY_MATRIX_INDEX)))
  {
    PlanNormals();
  }
  // This depends on what has been found out for coordinates and colours, not on matrices.
  if (coords_changed || colors_changed)
    PlanCopy();
}

// From view space to the 3DS' clip space: the projection and the viewport in one matrix.
void VertexConverter::PlanView(const VertexTarget& target)
{
  const Viewport& viewport = xfmem.viewport;
  const Projection::Raw& p = xfmem.projection.rawProjection;
  const float sx = viewport.wd * target.scale;
  const float sy = -viewport.ht * target.scale;
  const float ox = (viewport.xOrig - target.x_offset) * target.scale - 1.0f;
  const float oy = 1.0f - (viewport.yOrig - target.y_offset) * target.scale;
  // z = -DepthToBuffer(depth) * w, for depth = (zRange * z / w + farZ) / 2^24.
  constexpr float DEPTH_SCALE = (1.0f - 2 * DEPTH_MARGIN) / 16777216.0f;
  const float sz = viewport.zRange * DEPTH_SCALE;
  const float oz = -((16777216.0f - viewport.farZ) * DEPTH_SCALE + DEPTH_MARGIN);

  float(&m)[4][4] = m_view_to_clip;
  std::memset(m, 0, sizeof(m));
  if (xfmem.projection.type == ProjectionType::Perspective)
  {
    // w = -z
    m[0][0] = p[0] * sx;
    m[0][2] = p[1] * sx - ox;
    m[1][1] = p[2] * sy;
    m[1][2] = p[3] * sy - oy;
    m[2][2] = p[4] * sz - oz;
    m[2][3] = p[5] * sz;
    m[3][2] = -1.0f;
  }
  else
  {
    m[0][0] = p[0] * sx;
    m[0][3] = p[1] * sx + ox;
    m[1][1] = p[2] * sy;
    m[1][3] = p[3] * sy + oy;
    m[2][2] = p[4] * sz;
    m[2][3] = p[5] * sz + oz;
    m[3][3] = 1.0f;
  }
}

void VertexConverter::PlanPosition(const VertexTarget& target)
{
  const float(&m)[4][4] = m_view_to_clip;
  float combined[4][4];
  if (HasOwnMatrices())
  {
    // Vertices with their own matrices are moved to view space first: here, or by
    // CTRGPUSkin.v.pica.
    std::memcpy(combined, m, sizeof(combined));
    m_uniforms.scales[0] = m_position.scale;
    m_uniforms.scales[1] = m_normals[0].scale;
    m_changed_uniforms |= UNIFORMS_SELECTORS;
  }
  else
  {
    const float* const model = PositionMatrix(xfmem.MatrixIndexA.PosNormalMtxIdx);
    const float* const model_z = model + 8;
    // The raw numbers go to the GPU, except for lines and points, which are transformed here.
    const float scale = m_expand ? 1.0f : m_position.scale;
    // Apart from what PlanView() has put there, everything in `m` is zero.
    for (int row = 0; row < 2; ++row)
    {
      const float a = m[row][row], b = m[row][2];
      const float scaled_a = a * scale, scaled_b = b * scale;
      for (int c = 0; c < 3; ++c)
        combined[row][c] = scaled_a * model[row * 4 + c] + scaled_b * model_z[c];
      combined[row][3] = a * model[row * 4 + 3] + b * model_z[3] + m[row][3];
    }
    for (int row = 2; row < 4; ++row)
    {
      const float b = m[row][2];
      const float scaled_b = b * scale;
      for (int c = 0; c < 3; ++c)
        combined[row][c] = scaled_b * model_z[c];
      combined[row][3] = b * model_z[3] + m[row][3];
    }
  }

  m_is_visible = AreGpuFloats(combined);

  m_changed_uniforms |= UNIFORMS_TRANSFORM;
  if (m_expand)
  {
    std::memcpy(m_expand_position_matrix, combined, sizeof(combined));
    SetIdentity(m_uniforms.transform);
    // Widths are in sixths of a pixel.
    m_line_radius = bpmem.lineptwidth.linesize / 12.0f * target.scale;
    m_point_radius = bpmem.lineptwidth.pointsize / 12.0f * target.scale;
  }
  else
  {
    std::memcpy(m_uniforms.transform, combined, sizeof(combined));
  }

  m_layout.position = m_expand || IsSkinned() || !FitsShort(m_position.format) ?
                          PositionType::Float :
                          PositionType::Short;
}

void VertexConverter::PlanChannel(int channel)
{
  ChannelPlan& plan = m_channels[channel];
  const LitChannel& color = xfmem.color[channel];
  const LitChannel& alpha = xfmem.alpha[channel];
  const bool has_vertex_color = m_colors[channel].mode != VertexComponentFormat::NotPresent;
  const u32 material = VertexColor(xfmem.matColor[channel]);

  plan.valid = true;
  plan.lit = false;
  plan.needs_normal = false;
  plan.needs_view_position = false;
  plan.num_passes = 0;

  // The material colour, before any lighting.
  u32 vertex_mask = 0;
  if (color.matsource == MatSource::Vertex)
    vertex_mask |= 0x00FFFFFF;
  if (alpha.matsource == MatSource::Vertex)
    vertex_mask |= 0xFF000000;
  plan.constant = material & ~vertex_mask;
  if (!has_vertex_color)
  {
    plan.constant |= WHITE & vertex_mask;
    vertex_mask = 0;
  }
  plan.vertex_mask = vertex_mask;

  plan.lighting_enabled[0] = color.enablelighting;
  plan.lighting_enabled[1] = alpha.enablelighting;
  if (!color.enablelighting && !alpha.enablelighting)
  {
    plan.uses_vertex_color = vertex_mask != 0;
    return;
  }

  plan.lit = true;
  const u32 ambient = VertexColor(xfmem.ambColor[channel]);
  plan.ambient_vertex[0] = color.ambsource == AmbSource::Vertex && has_vertex_color;
  plan.ambient_vertex[1] = alpha.ambsource == AmbSource::Vertex && has_vertex_color;
  for (int i = 0; i < 4; ++i)
  {
    const LitChannel& control = i < 3 ? color : alpha;
    if (control.ambsource != AmbSource::Vertex)
      plan.ambient[i] = ColorByte(ambient, i);
    else
      plan.ambient[i] = has_vertex_color ? 0.0f : 255.0f;
  }
  plan.uses_vertex_color = vertex_mask != 0 || (color.enablelighting && plan.ambient_vertex[0]) ||
                           (alpha.enablelighting && plan.ambient_vertex[1]);

  const u32 color_lights = color.GetFullLightMask();
  const u32 alpha_lights = alpha.GetFullLightMask();
  const bool same_functions =
      color.attnfunc == alpha.attnfunc && color.diffusefunc == alpha.diffusefunc;

  const auto add_light = [&](int index, const LitChannel& control, bool rgb, bool with_alpha) {
    const Light& light = xfmem.lights[index];
    // Games switch lights off by making them black. The position of such a light can be anything:
    // Sonic Adventure 2 has NaNs there.
    rgb = rgb && (light.color[1] | light.color[2] | light.color[3]) != 0;
    with_alpha = with_alpha && light.color[0] != 0;
    if (!rgb && !with_alpha)
      return;

    // Colours are stored alpha first.
    float light_color[4] = {float(light.color[3]), float(light.color[2]), float(light.color[1]),
                            float(light.color[0])};
    Attenuation attenuation;
    DiffuseFunc diffuse = control.diffusefunc;
    if (diffuse != DiffuseFunc::Sign && diffuse != DiffuseFunc::Clamp)
      diffuse = DiffuseFunc::None;

    switch (control.attnfunc)
    {
    case AttenuationFunc::Spec:
      attenuation = Attenuation::Specular;
      break;
    case AttenuationFunc::Spot:
      attenuation = Attenuation::Spot;
      if (light.cosatt[1] == 0 && light.cosatt[2] == 0 && light.distatt[1] == 0 &&
          light.distatt[2] == 0)
      {
        // The attenuation is the same everywhere.
        const float strength = SafeDivide(std::max(0.0f, light.cosatt[0]), light.distatt[0]);
        for (float& c : light_color)
          c *= strength;
        attenuation = Attenuation::None;
      }
      break;
    default:
      attenuation = Attenuation::None;
      break;
    }

    if (attenuation == Attenuation::None && diffuse == DiffuseFunc::None)
    {
      // The same light for every vertex.
      if (rgb)
      {
        for (int i = 0; i < 3; ++i)
          plan.ambient[i] += light_color[i];
      }
      if (with_alpha)
        plan.ambient[3] += light_color[3];
      return;
    }

    LightPass& pass = plan.passes[plan.num_passes++];
    PreparedLight& out = pass.light;
    std::memcpy(out.position, light.dpos, sizeof(out.position));
    std::memcpy(out.direction, light.ddir, sizeof(out.direction));
    std::memcpy(out.cos_attenuation, light.cosatt, sizeof(out.cos_attenuation));
    std::memcpy(out.distance_attenuation, light.distatt, sizeof(out.distance_attenuation));
    std::memcpy(out.color, light_color, sizeof(out.color));
    pass.diffuse = diffuse;
    pass.rgb = rgb;
    pass.alpha = with_alpha;

    if (attenuation == Attenuation::Specular && diffuse != DiffuseFunc::None)
    {
      float* const d = out.distance_attenuation;
      const float length = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
      for (int i = 0; i < 3; ++i)
        d[i] /= length;
    }
    if (attenuation == Attenuation::None)
    {
      // Games make directional lights by putting them very far away.
      const float square = out.position[0] * out.position[0] + out.position[1] * out.position[1] +
                           out.position[2] * out.position[2];
      if (square > 1e12f)
      {
        attenuation = Attenuation::Directional;
        const float scale = 1.0f / std::sqrt(square);
        for (float& v : out.position)
          v *= scale;
      }
    }
    pass.attenuation = attenuation;
    plan.needs_normal |= diffuse != DiffuseFunc::None || attenuation == Attenuation::Specular;
    plan.needs_view_position |= attenuation != Attenuation::Directional;
  };

  for (int i = 0; i < 8; ++i)
  {
    const bool in_color = (color_lights >> i) & 1;
    const bool in_alpha = (alpha_lights >> i) & 1;
    if (in_color && in_alpha && same_functions)
    {
      add_light(i, color, true, true);
      continue;
    }
    if (in_color)
      add_light(i, color, true, false);
    if (in_alpha)
      add_light(i, alpha, false, true);
  }
}

// Whether CTRGPUSkin.v.pica can take the vertices' own matrices.
bool VertexConverter::CanShaderSkin() const
{
  if (!m_shader_can_skin || !HasOwnMatrices() || m_expand)
    return false;
  // It has no lights.
  for (int channel = 0; channel < 2; ++channel)
  {
    if (m_needs.UsesChannel(channel) && m_channels[channel].lit)
      return false;
  }
  return true;
}

// Which of the vertices' first bytes CTRGPUSkin.v.pica gets. The first one is the position's
// matrix, and those of the texture coordinates that have one come after it.
void VertexConverter::PlanMatrixIndices(const VertexNeeds& needs)
{
  bool needs_fourth = false, needs_one = false;
  for (int unit = 0; unit < needs.num_units; ++unit)
  {
    const int coord = needs.coord[unit];
    if (xfmem.texMtxInfo[coord].sourcerow != SourceRow::Normal)
      continue;
    needs_fourth |= m_coord_index_offset[coord] == 3;
    needs_one |= m_coord_index_offset[coord] < 0;
  }
  m_has_index_one = needs_one || !needs_fourth;
}

// Tells CTRGPUSkin.v.pica which matrix a unit takes. Returns false if the vertices don't have it.
bool VertexConverter::PlanSelector(int unit, int coord)
{
  float(&selector)[4] = m_uniforms.selectors[unit];
  const int offset = m_coord_index_offset[coord];
  if (offset < 0)
  {
    selector[3] = static_cast<float>(CoordMatrixIndex(coord));
    return m_has_index_one;
  }
  if (offset > (m_has_index_one ? 2 : 3))
    return false;
  selector[offset] = 1.0f;
  return true;
}

// Works out how the vertex shader gets a unit's texture coordinates. Returns false if it can't.
bool VertexConverter::PlanShaderCoord(int unit, const VertexNeeds& needs)
{
  const int coord = needs.coord[unit];
  const TexMtxInfo& info = xfmem.texMtxInfo[coord];
  if (m_expand || info.texgentype != TexGenType::Regular)
    return false;

  // What they are made from. The shader has no raw position or normal if the vertices are moved to
  // view space here, and CTRGPUSkin.v.pica only takes the normal.
  const SourceRow source = info.sourcerow;
  const bool is_coord = source >= SourceRow::Tex0 && source <= SourceRow::Tex7;
  const Attribute* attribute;
  if (is_coord)
    attribute = &m_coords[static_cast<int>(source) - static_cast<int>(SourceRow::Tex0)];
  else if (!m_shader_can_shade || IsSkinned())
    return false;
  else if (source == SourceRow::Geom && !m_shader_skins)
    attribute = &m_position;
  else if (source == SourceRow::Normal)
    attribute = &m_normals[0];
  else
    return false;
  if (attribute->mode == VertexComponentFormat::NotPresent)
    return false;

  const bool has_z = !is_coord && info.inputform == TexInputForm::ABC1;
  const bool has_q = info.projection == TexSize::STQ;
  const PostMtxInfo& post_info = xfmem.postMtxInfo[coord];
  const bool normalizes = xfmem.dualTexTrans.enabled && post_info.normalize;
  // CTRGPUSkin.v.pica multiplies normals by one of the game's matrices, and only normalizes those.
  const bool takes_matrix = m_shader_skins && !is_coord;
  if (normalizes && (!m_shader_can_shade || (m_shader_skins && is_coord)))
    return false;
  if (takes_matrix)
  {
    if (!has_z || (normalizes && !has_q) || !PlanSelector(unit, coord))
      return false;
  }
  else if (m_coord_index_offset[coord] >= 0)
  {
    return false;
  }

  // Factors of x, y, z and 1 for s, t and q. Texture coordinates have a z of 1, and so has
  // everything else if only two components are to be used.
  float rows[3][4] = {{}, {}, {0, 0, 0, 1}};
  const float* const m = PositionMatrix(CoordMatrixIndex(coord));
  for (int r = 0; r < (has_q ? 3 : 2); ++r)
  {
    const float* const row = &m[r * 4];
    rows[r][0] = row[0];
    rows[r][1] = row[1];
    rows[r][2] = has_z ? row[2] : 0.0f;
    rows[r][3] = has_z ? row[3] : row[2] + row[3];
  }
  float source_scale = attribute->scale;
  float vectors[3][4] = {};
  if (takes_matrix || normalizes)
  {
    // The shader makes s, t and q first. The rest is for these.
    if (!takes_matrix)
    {
      for (int r = 0; r < 3; ++r)
      {
        for (int c = 0; c < 4; ++c)
          vectors[r][c] = rows[r][c] * (c < 3 ? source_scale : 1.0f);
      }
    }
    source_scale = 1.0f;
    SetIdentity(rows);
    if (takes_matrix && !has_q)
    {
      rows[2][2] = 0.0f;
      rows[2][3] = 1.0f;
    }
  }
  if (xfmem.dualTexTrans.enabled)
  {
    const float* const post = &xfmem.postMatrices[post_info.index * 4];
    float result[3][4];
    for (int r = 0; r < 3; ++r)
    {
      const float* const p = &post[r * 4];
      for (int c = 0; c < 4; ++c)
        result[r][c] = p[0] * rows[0][c] + p[1] * rows[1][c] + p[2] * rows[2][c];
      result[r][3] += p[3];
    }
    std::memcpy(rows, result, sizeof(rows));
  }

  // A q that is the same for the whole draw goes into the matrix.
  float(&q)[4] = rows[2];
  const bool divides = q[0] != 0 || q[1] != 0 || q[2] != 0;
  float scale = 1.0f;
  if (divides)
  {
    if (!m_shader_can_shade)
      return false;
  }
  else
  {
    // (There's a special case for q = 0.)
    if (q[3] == 0)
      return false;
    if (std::fabs(q[3]) > 1e-6f)
      scale = 1.0f / q[3];
  }

  const float size[2] = {
      static_cast<float>(bpmem.texcoords[coord].s.scale_minus_1 + 1),
      static_cast<float>(bpmem.texcoords[coord].t.scale_minus_1 + 1),
  };
  float matrix[3][4];
  for (int r = 0; r < 2; ++r)
  {
    const float row_scale = scale * size[r] * needs.scale[unit][r];
    float(&out)[4] = matrix[r];
    for (int c = 0; c < 3; ++c)
      out[c] = rows[r][c] * row_scale * source_scale;
    out[3] = rows[r][3] * row_scale;
    // Keep the numbers small: the shader's have only 16 bits of mantissa.
    if (needs.repeats[unit][r] && !divides && std::fabs(out[3]) > 4.0f)
      out[3] -= 2.0f * std::floor(out[3] * 0.5f);
  }
  float(&divisor)[4] = matrix[2];
  for (int c = 0; c < 3; ++c)
    divisor[c] = divides ? q[c] * source_scale : 0.0f;
  divisor[3] = divides ? q[3] : 0.0f;

  CoordType type = FitsShort(attribute->format) ? CoordType::Short : CoordType::Float;
  float(&offsets)[4] = m_uniforms.offsets[unit];
  if (is_coord && m_shader_can_shade &&
      attribute->format == static_cast<u8>(ComponentFormat::UShort))
  {
    // The bytes of u and v take all four components.
    if (normalizes)
      return false;
    type = CoordType::Bytes;
    for (int r = 0; r < 3; ++r)
    {
      const float u = matrix[r][0], v = attribute->elements == 2 ? matrix[r][1] : 0.0f;
      offsets[r] = matrix[r][3];
      matrix[r][0] = u * 256;
      matrix[r][1] = u;
      matrix[r][2] = v * 256;
      matrix[r][3] = v;
    }
  }
  if (!AreGpuFloats(matrix) || !AreGpuFloats(vectors) || !AreBelow(MAX_GPU_FLOAT, offsets))
    return false;
  std::memcpy(m_uniforms.coords[unit], matrix, sizeof(m_uniforms.coords[unit]));
  std::memcpy(m_uniforms.divisors[unit], divisor, sizeof(divisor));
  std::memcpy(m_uniforms.vectors[unit], vectors, sizeof(vectors));
  if (divides)
    m_shading.switches |= DIVIDES << unit;
  if (normalizes)
    m_shading.switches |= NORMALIZES << unit;

  if (source == SourceRow::Geom)
  {
    m_shading.switches |= USES_POSITION << unit;
    return true;
  }
  if (source == SourceRow::Normal)
  {
    m_shading.switches |= USES_NORMAL << unit;
    return true;
  }
  m_coord_origin[unit] = Origin::Raw;
  m_raw_coord[unit] = static_cast<u8>(attribute - m_coords.data());
  m_layout.coords[unit] = type;
  return true;
}

void VertexConverter::PlanCoords(const VertexNeeds& needs)
{
  m_changed_uniforms |= UNIFORMS_COORDS | UNIFORMS_VECTORS | UNIFORMS_SELECTORS;
  m_coord_rows = 0;
  for (int unit = 0; unit < needs.num_units; ++unit)
    m_coord_rows |= PositionMatrixRows(CoordMatrixIndex(needs.coord[unit]));

  std::memset(m_uniforms.coords, 0, sizeof(m_uniforms.coords));
  std::memset(m_uniforms.divisors, 0, sizeof(m_uniforms.divisors));
  std::memset(m_uniforms.offsets, 0, sizeof(m_uniforms.offsets));
  std::memset(m_uniforms.vectors, 0, sizeof(m_uniforms.vectors));
  std::memset(m_uniforms.selectors, 0, sizeof(m_uniforms.selectors));
  m_shading.switches &= ~(7 * (USES_POSITION | USES_NORMAL | DIVIDES | NORMALIZES));
  if (m_shader_skins)
    PlanMatrixIndices(needs);
  for (int unit = 0; unit < NUM_UNITS; ++unit)
  {
    m_coord_origin[unit] = Origin::None;
    m_layout.coords[unit] = CoordType::None;
    if (unit >= needs.num_units || needs.coord[unit] >= xfmem.numTexGen.numTexGens ||
        PlanShaderCoord(unit, needs))
    {
      continue;
    }
    m_coord_origin[unit] = Origin::Computed;
    m_layout.coords[unit] = CoordType::Float;
    std::ranges::fill(m_uniforms.offsets[unit], 0.0f);
    m_uniforms.coords[unit][0][0] = 1.0f;
    m_uniforms.coords[unit][1][1] = 1.0f;
  }
}

// Has the vertex shader work out a channel's lights. Returns false if it can't.
bool VertexConverter::PlanShaderLights(const ChannelPlan& plan)
{
  if (plan.num_passes > MAX_SHADER_LIGHTS ||
      (plan.needs_normal && m_normals[0].mode == VertexComponentFormat::NotPresent))
  {
    return false;
  }
  u32 num_spot = 0;
  for (int i = 0; i < plan.num_passes; ++i)
  {
    const LightPass& pass = plan.passes[i];
    const PreparedLight& light = pass.light;
    // The shader's numbers go up to 2^64, and it needs the square of the distance.
    if (!AreBelow(1e9f, light.position))
      return false;
    // The others can have anything there: Super Mario Galaxy 2 has directions with a NaN.
    if (pass.attenuation == Attenuation::Spot || pass.attenuation == Attenuation::Specular)
    {
      const float(&d)[3] = light.distance_attenuation;
      if (!AreBelow(1e9f, light.direction) || !AreBelow(1e18f, light.cos_attenuation) ||
          !AreBelow(1e18f, d) || (d[0] == 0 && d[1] == 0 && d[2] == 0))
      {
        return false;
      }
    }
    if (pass.attenuation != Attenuation::Specular)
      ++num_spot;
  }

  VertexUniforms::Light* spot = m_uniforms.lights;
  VertexUniforms::Light* specular = m_uniforms.lights + num_spot;
  for (int i = 0; i < plan.num_passes; ++i)
  {
    const LightPass& pass = plan.passes[i];
    const PreparedLight& light = pass.light;
    VertexUniforms::Light& out = *(pass.attenuation == Attenuation::Specular ? specular : spot)++;
    std::memset(&out, 0, sizeof(out));
    std::memcpy(out.position, light.position, sizeof(out.position));
    if (pass.attenuation == Attenuation::Directional)
    {
      // Very far away, but near enough for the square of the distance.
      for (float& v : out.position)
        v *= 1e8f;
    }
    if (pass.attenuation == Attenuation::None || pass.attenuation == Attenuation::Directional)
    {
      out.cos_attenuation[0] = 1.0f;
      out.distance_attenuation[0] = 1.0f;
    }
    else
    {
      std::memcpy(out.axis, light.direction, sizeof(out.axis));
      std::memcpy(out.cos_attenuation, light.cos_attenuation, sizeof(out.cos_attenuation));
      std::memcpy(out.distance_attenuation, light.distance_attenuation,
                  sizeof(out.distance_attenuation));
    }
    switch (pass.diffuse)
    {
    case DiffuseFunc::Sign:
      out.diffuse_factor = 1.0f;
      out.diffuse_minimum = -2.0f;
      break;
    case DiffuseFunc::Clamp:
      out.diffuse_factor = 1.0f;
      break;
    default:
      out.diffuse_constant = 1.0f;
      out.diffuse_minimum = 1.0f;
      break;
    }
    for (int c = 0; c < 4; ++c)
    {
      if (c < 3 ? pass.rgb : pass.alpha)
        out.color[c] = light.color[c] * (1.0f / 255);
    }
  }
  m_shading.num_spot_lights = num_spot;
  m_shading.num_specular_lights = plan.num_passes - num_spot;
  m_shading.switches |= IS_LIT;
  if (m_shading.num_spot_lights != 0)
    m_shading.switches |= HAS_SPOT_LIGHTS;
  if (m_shading.num_specular_lights != 0)
    m_shading.switches |= HAS_SPECULAR_LIGHTS;

  // Without lighting, there is as much light as there can be. The GameCube rounds the light down,
  // so half a step less comes closest.
  for (int c = 0; c < 4; ++c)
  {
    const int part = c < 3 ? 0 : 1;
    const bool enabled = plan.lighting_enabled[part];
    m_uniforms.ambient[0][c] = enabled && plan.ambient_vertex[part] ? 1.0f / 255 : 0.0f;
    m_uniforms.ambient[1][c] = enabled ? (plan.ambient[c] - 0.5f) * (1.0f / 255) : 1.0f;
  }
  m_lights_need_normal = plan.needs_normal;
  return true;
}

// Where the colours are worked out.
void VertexConverter::PlanColors()
{
  m_changed_uniforms |= UNIFORMS_MATERIAL | UNIFORMS_FIRST_LIGHT * ((1u << MAX_SHADER_LIGHTS) - 1);
  m_shading.switches &= ~(IS_LIT | HAS_SPOT_LIGHTS | HAS_SPECULAR_LIGHTS);
  m_shading.num_spot_lights = 0;
  m_shading.num_specular_lights = 0;
  m_lights_need_normal = false;

  // The channel that both the colour and the alpha are from; -1: neither is used.
  const int channel = static_cast<int>(m_needs.rgb) - static_cast<int>(ColorSource::Channel0);
  const bool in_shader = m_shader_can_shade && !m_expand && m_needs.HasSingleChannel();
  const auto& plan = m_channels[std::max(channel, 0)];
  if (!in_shader || (channel >= 0 && plan.lit && !PlanShaderLights(plan)))
  {
    m_color_origin = Origin::Computed;
    for (int c = 0; c < 4; ++c)
    {
      m_uniforms.material[0][c] = 1.0f / 255;
      m_uniforms.material[1][c] = 0.0f;
    }
  }
  else
  {
    m_color_origin = channel >= 0 && plan.uses_vertex_color ? Origin::Raw : Origin::None;
    const u32 factor = channel >= 0 ? plan.vertex_mask : 0;
    const u32 constant = channel >= 0 ? plan.constant : 0;
    for (int c = 0; c < 4; ++c)
    {
      m_uniforms.material[0][c] = ((factor >> (8 * c)) & 1) != 0 ? 1.0f / 255 : 0.0f;
      m_uniforms.material[1][c] = ColorByte(constant, c) * (1.0f / 255);
    }
  }
  m_layout.color = m_color_origin != Origin::None;
}

// What the shader needs for normals, and for positions in view space.
void VertexConverter::PlanNormals()
{
  const bool uses_normal = (m_shading.switches & (7 * USES_NORMAL)) != 0;
  if (!m_lights_need_normal && !uses_normal)
    m_layout.normal = NormalType::None;
  else if (IsSkinned())
    m_layout.normal = NormalType::Float;
  else
    m_layout.normal = GetNormalType(m_normals[0].format);

  if ((m_shading.switches & IS_LIT) == 0)
    return;
  m_changed_uniforms |= UNIFORMS_VIEW;
  if (IsSkinned())
  {
    // Vertices with their own matrices are moved to view space here.
    SetIdentity(m_uniforms.view);
    SetIdentity(m_uniforms.normals);
    return;
  }
  const float* const position = PositionMatrix(xfmem.MatrixIndexA.PosNormalMtxIdx);
  const float* const normal = NormalMatrix(xfmem.MatrixIndexA.PosNormalMtxIdx);
  for (int row = 0; row < 3; ++row)
  {
    for (int c = 0; c < 3; ++c)
    {
      m_uniforms.view[row][c] = position[row * 4 + c] * m_position.scale;
      m_uniforms.normals[row][c] = normal[row * 3 + c] * m_normals[0].scale;
    }
    m_uniforms.view[row][3] = position[row * 4 + 3];
    m_uniforms.normals[row][3] = 0.0f;
  }
  // Without a direction, no light falls on it, and with a bad position, any light will do.
  if (!AreGpuFloats(m_uniforms.normals))
    std::memset(m_uniforms.normals, 0, sizeof(m_uniforms.normals));
  if (!AreGpuFloats(m_uniforms.view))
    std::memset(m_uniforms.view, 0, sizeof(m_uniforms.view));
}

void VertexConverter::PlanCopy()
{
  VertexCopyFormat format;
  if (!DescribeCopy(&format))
  {
    m_copy_format = {};
    m_copy_code = {};
  }
  else if (format != m_copy_format)
  {
    m_copy_format = format;
    m_copy_code = GetCopyCode(format);
  }
}

// Returns false if there's more to do for a vertex than to copy it.
bool VertexConverter::DescribeCopy(VertexCopyFormat* format)
{
  if (m_expand || IsSkinned() || m_position.mode == VertexComponentFormat::NotPresent)
    return false;

  u32 num_attributes = 0;
  const auto add = [&](const Attribute& attribute, CopyType type, u32 out_elements,
                       u32 out_offset) {
    CopiedAttribute& copied = format->attributes[num_attributes];
    copied.type = type;
    if (attribute.mode != VertexComponentFormat::Direct)
    {
      m_copied_arrays[num_attributes] = attribute.array;
      copied.index_size = attribute.mode == VertexComponentFormat::Index8 ? 1 : 2;
      copied.array_stride = static_cast<u8>(g_main_cp_state.array_strides[attribute.array]);
    }
    copied.offset = static_cast<u8>(attribute.offset);
    copied.out_offset = static_cast<u8>(out_offset);
    copied.elements = attribute.elements;
    copied.out_elements = static_cast<u8>(out_elements);
    ++num_attributes;
  };
  const auto add_numbers = [&](const Attribute& attribute, u32 out_elements, u32 out_offset) {
    CopyType type = CopyType::Float;
    switch (static_cast<ComponentFormat>(attribute.format))
    {
    case ComponentFormat::UByte:
      type = CopyType::U8;
      break;
    case ComponentFormat::Byte:
      type = CopyType::S8;
      break;
    case ComponentFormat::Short:
      type = CopyType::S16;
      break;
    case ComponentFormat::UShort:
      return false;
    default:
      break;
    }
    add(attribute, type, out_elements, out_offset);
    return true;
  };

  if (!add_numbers(m_position, 3, 0))
    return false;

  if (m_layout.matrix_indices)
  {
    add({.mode = VertexComponentFormat::Direct},
        m_has_index_one ? CopyType::WordWithOne : CopyType::Word, 0,
        m_layout.MatrixIndicesOffset());
  }

  if (m_color_origin == Origin::Computed)
    return false;
  if (m_color_origin == Origin::Raw)
  {
    const int channel = static_cast<int>(m_needs.rgb) - static_cast<int>(ColorSource::Channel0);
    const Attribute& color = m_colors[channel];
    CopyType type = CopyType::OpaqueWord;
    switch (static_cast<ColorFormat>(color.format))
    {
    case ColorFormat::RGBA8888:
      type = CopyType::Word;
      break;
    case ColorFormat::RGB888:
    case ColorFormat::RGB888x:
      break;
    default:
      return false;
    }
    add(color, type, 0, m_layout.ColorOffset());
  }

  if (m_layout.normal == NormalType::Byte)
    add(m_normals[0], CopyType::Word, 0, m_layout.NormalOffset());
  else if (m_layout.normal != NormalType::None &&
           (m_normals[0].format == static_cast<u8>(ComponentFormat::UByte) ||
            !add_numbers(m_normals[0], 3, m_layout.NormalOffset())))
  {
    return false;
  }

  for (int unit = 0; unit < NUM_UNITS; ++unit)
  {
    if (m_coord_origin[unit] == Origin::Computed)
      return false;
    if (m_coord_origin[unit] == Origin::None)
      continue;
    const Attribute& coord = m_coords[m_raw_coord[unit]];
    if (m_layout.coords[unit] == CoordType::Bytes && coord.elements == 2)
      add(coord, CopyType::Word, 0, m_layout.CoordOffset(unit));
    else if (!add_numbers(coord, 2, m_layout.CoordOffset(unit)))
      return false;
  }

  format->stride = static_cast<u8>(m_src_stride);
  format->out_stride = static_cast<u8>(m_layout.Stride());
  format->num_attributes = static_cast<u8>(num_attributes);
  return true;
}

u32 VertexConverter::MaxVertices(Primitive primitive, u32 count)
{
  switch (primitive)
  {
  case Primitive::GX_DRAW_LINES:
    return count * 2;
  case Primitive::GX_DRAW_LINE_STRIP:
  case Primitive::GX_DRAW_POINTS:
    return count * 4;
  default:
    return count;
  }
}

u32 VertexConverter::MaxIndices(Primitive primitive, u32 count)
{
  switch (primitive)
  {
  case Primitive::GX_DRAW_LINES:
    return count * 3;
  case Primitive::GX_DRAW_LINE_STRIP:
  case Primitive::GX_DRAW_POINTS:
    return count * 6;
  case Primitive::GX_DRAW_TRIANGLES:
    return count;
  case Primitive::GX_DRAW_QUADS:
  case Primitive::GX_DRAW_QUADS_2:
    return count * 3 / 2 + 3;
  default:
    return count * 3;
  }
}

// A position index with all bits set means that the vertex isn't there.
u32 VertexConverter::RemoveSkipped(const u8** src, u32 count)
{
  const u32 stride = m_src_stride;
  const u8* p = *src + m_position.offset;
  const bool wide = m_position.mode == VertexComponentFormat::Index16;
  bool found = false;
  if (wide)
  {
    for (u32 i = 0; i < count; ++i, p += stride)
      found |= Load16(p) == 0xFFFF;
  }
  else
  {
    for (u32 i = 0; i < count; ++i, p += stride)
      found |= *p == 0xFF;
  }
  if (!found) [[likely]]
    return count;

  s_kept_vertices.resize(size_t(count) * stride);
  u8* out = s_kept_vertices.data();
  p = *src;
  u32 kept = 0;
  for (u32 i = 0; i < count; ++i, p += stride)
  {
    const u8* const index = p + m_position.offset;
    if (wide ? Load16(index) == 0xFFFF : *index == 0xFF)
      continue;
    std::memcpy(out, p, stride);
    out += stride;
    ++kept;
  }
  *src = s_kept_vertices.data();
  return kept;
}

void VertexConverter::StartBlock(const u8* src, u32 count)
{
  m_block.src = src;
  m_block.count = count;
  m_block.valid = 0;
  if (HasOwnMatrices())
  {
    const u8* p = src + m_position_index_offset;
    for (u32 i = 0; i < count; ++i, p += m_src_stride)
      m_block.position_index[i] = *p & 0x3F;
  }
}

void VertexConverter::ReadVec3(const Attribute& attribute, float (*out)[3]) const
{
  const u32 count = m_block.count;
  const float scale = attribute.scale;
  WithFetch(attribute, m_block.src, m_src_stride, [&](auto fetch) {
    WithComponentType(attribute.format, [&](auto type) {
      using T = decltype(type);
      const bool three = attribute.elements == 3;
      for (u32 i = 0; i < count; ++i)
      {
        const u8* const p = fetch.Next();
        out[i][0] = ReadScaled<T>(p, scale);
        out[i][1] = ReadScaled<T>(p + sizeof(T), scale);
        out[i][2] = three ? ReadScaled<T>(p + 2 * sizeof(T), scale) : 0.0f;
      }
    });
  });
}

void VertexConverter::NeedObjectPositions()
{
  if (m_block.valid & VALID_OBJECT)
    return;
  m_block.valid |= VALID_OBJECT;
  ReadVec3(m_position, m_block.object);
}

void VertexConverter::NeedViewPositions()
{
  if (m_block.valid & VALID_VIEW)
    return;
  m_block.valid |= VALID_VIEW;
  NeedObjectPositions();
  if (!HasOwnMatrices())
  {
    TransformPoints(PositionMatrix(xfmem.MatrixIndexA.PosNormalMtxIdx), m_block.object,
                    m_block.view, m_block.count);
    return;
  }
  // Neighbouring vertices often share a matrix.
  for (u32 i = 0; i < m_block.count;)
  {
    const u8 index = m_block.position_index[i];
    u32 end = i + 1;
    while (end < m_block.count && m_block.position_index[end] == index)
      ++end;
    TransformPoints(PositionMatrix(index), &m_block.object[i], &m_block.view[i], end - i);
    i = end;
  }
}

void VertexConverter::NeedNormals(bool tangents)
{
  const auto fill = [&](float(*out)[3], const std::array<float, 4>& value) {
    for (u32 i = 0; i < m_block.count; ++i)
      std::memcpy(out[i], value.data(), sizeof(out[i]));
  };
  if (!(m_block.valid & VALID_NORMALS))
  {
    m_block.valid |= VALID_NORMALS;
    if (m_normals[0].mode != VertexComponentFormat::NotPresent)
      ReadVec3(m_normals[0], m_block.normals[0]);
    else
      fill(m_block.normals[0], VertexLoaderManager::normal_cache);
  }
  if (tangents && !(m_block.valid & VALID_TANGENTS))
  {
    m_block.valid |= VALID_TANGENTS;
    if (m_normals[1].mode != VertexComponentFormat::NotPresent)
    {
      ReadVec3(m_normals[1], m_block.normals[1]);
      ReadVec3(m_normals[2], m_block.normals[2]);
    }
    else
    {
      fill(m_block.normals[1], VertexLoaderManager::tangent_cache);
      fill(m_block.normals[2], VertexLoaderManager::binormal_cache);
    }
  }
}

void VertexConverter::NeedViewNormals()
{
  if (m_block.valid & VALID_VIEW_NORMALS)
    return;
  m_block.valid |= VALID_VIEW_NORMALS;
  NeedNormals(false);
  if (!HasOwnMatrices())
  {
    TransformVectors(NormalMatrix(xfmem.MatrixIndexA.PosNormalMtxIdx), m_block.normals[0],
                     m_block.view_normals[0], m_block.count);
  }
  else
  {
    for (u32 i = 0; i < m_block.count;)
    {
      const u8 index = m_block.position_index[i];
      u32 end = i + 1;
      while (end < m_block.count && m_block.position_index[end] == index)
        ++end;
      TransformVectors(NormalMatrix(index), &m_block.normals[0][i], &m_block.view_normals[0][i],
                       end - i);
      i = end;
    }
  }
  Normalize(m_block.view_normals[0], m_block.count);
}

void VertexConverter::NeedViewTangents()
{
  if (m_block.valid & VALID_VIEW_TANGENTS)
    return;
  m_block.valid |= VALID_VIEW_TANGENTS;
  NeedNormals(true);
  // Not normalised: their length sets the strength of the emboss effect.
  for (int v = 1; v < 3; ++v)
  {
    for (u32 i = 0; i < m_block.count; ++i)
    {
      const u32 index =
          HasOwnMatrices() ? m_block.position_index[i] : u32(xfmem.MatrixIndexA.PosNormalMtxIdx);
      TransformVectors(NormalMatrix(index), &m_block.normals[v][i], &m_block.view_normals[v][i], 1);
    }
  }
}

void VertexConverter::NeedVertexColor(int channel)
{
  if (m_block.valid & (VALID_VERTEX_COLOR << channel))
    return;
  m_block.valid |= VALID_VERTEX_COLOR << channel;
  u32* const out = m_block.vertex_color[channel];
  const u32 count = m_block.count;
  const Attribute& attribute = m_colors[channel];
  if (attribute.mode == VertexComponentFormat::NotPresent)
  {
    std::fill_n(out, count, WHITE);
    return;
  }
  WithFetch(attribute, m_block.src, m_src_stride, [&](auto fetch) {
    const auto read = [&]<ColorFormat Format>() {
      for (u32 i = 0; i < count; ++i)
        out[i] = ReadColor<Format>(fetch.Next());
    };
    switch (static_cast<ColorFormat>(attribute.format))
    {
    case ColorFormat::RGB565:
      read.template operator()<ColorFormat::RGB565>();
      break;
    case ColorFormat::RGB888:
    case ColorFormat::RGB888x:
      read.template operator()<ColorFormat::RGB888>();
      break;
    case ColorFormat::RGBA4444:
      read.template operator()<ColorFormat::RGBA4444>();
      break;
    case ColorFormat::RGBA6666:
      read.template operator()<ColorFormat::RGBA6666>();
      break;
    default:
      read.template operator()<ColorFormat::RGBA8888>();
      break;
    }
  });
}

const u8* VertexConverter::FindArrayData(const u8* src) const
{
  for (const Attribute* const a : {&m_position, &m_normals[0]})
  {
    u32 index;
    if (a->mode == VertexComponentFormat::Index8)
    {
      index = src[a->offset];
      if (index == 0xFF)
        return nullptr;
    }
    else if (a->mode == VertexComponentFormat::Index16)
    {
      index = Common::swap16(src + a->offset);
      if (index == 0xFFFF)
        return nullptr;
    }
    else
    {
      continue;
    }
    return VertexLoaderManager::cached_arraybases[a->array] +
           index * g_main_cp_state.array_strides[a->array];
  }
  return nullptr;
}

void VertexConverter::AddLight(const LightPass& pass)
{
  const PreparedLight& light = pass.light;
  const u32 count = m_block.count;

  const auto run = [&]<Attenuation Attn, DiffuseFunc Diffuse, bool Rgb, bool Alpha>() {
    const float px = light.position[0], py = light.position[1], pz = light.position[2];
    const float dx = light.direction[0], dy = light.direction[1], dz = light.direction[2];
    const float c0 = light.cos_attenuation[0], c1 = light.cos_attenuation[1],
                c2 = light.cos_attenuation[2];
    const float d0 = light.distance_attenuation[0], d1 = light.distance_attenuation[1],
                d2 = light.distance_attenuation[2];
    const float red = light.color[0], green = light.color[1], blue = light.color[2],
                alpha = light.color[3];
    for (u32 i = 0; i < count; ++i)
    {
      const float* const n = m_block.view_normals[0][i];
      // Towards the light.
      float x = px, y = py, z = pz;
      if constexpr (Attn != Attenuation::Directional)
      {
        x -= m_block.view[i][0];
        y -= m_block.view[i][1];
        z -= m_block.view[i][2];
      }

      float facing = 0;
      if constexpr (Diffuse != DiffuseFunc::None || Attn == Attenuation::Specular)
      {
        facing = x * n[0] + y * n[1] + z * n[2];
        // Faces away: no light, so the rest needn't be worked out.
        if constexpr (Diffuse == DiffuseFunc::Clamp)
        {
          // Not `facing <= 0`, because a NaN must not get into the sum.
          if (!(facing > 0))
            continue;
        }
      }

      float strength = 1.0f;
      if constexpr (Attn == Attenuation::Specular)
      {
        if (facing >= 0)
          strength = std::max(0.0f, dx * n[0] + dy * n[1] + dz * n[2]);
        else
          strength = 0.0f;
        const float cosine = c0 + strength * (c1 + strength * c2);
        const float distance = d0 + strength * (d1 + strength * d2);
        strength = SafeDivide(std::max(0.0f, cosine), distance);
        if constexpr (Diffuse != DiffuseFunc::None)
          facing *= 1.0f / Sqrt(x * x + y * y + z * z);
      }
      else if constexpr (Attn == Attenuation::Spot)
      {
        const float square = x * x + y * y + z * z;
        const float distance = Sqrt(square);
        const float inverse = 1.0f / distance;
        const float angle = std::max(0.0f, (x * dx + y * dy + z * dz) * inverse);
        const float cosine = c0 + angle * (c1 + angle * c2);
        const float falloff = d0 + d1 * distance + d2 * square;
        strength = SafeDivide(std::max(0.0f, cosine), falloff);
        facing *= inverse;
      }
      else if constexpr (Attn == Attenuation::None)
      {
        facing *= 1.0f / Sqrt(x * x + y * y + z * z);
      }
      if constexpr (Diffuse != DiffuseFunc::None)
        strength *= facing;
      if constexpr (Attn != Attenuation::Directional)
      {
        if (std::isnan(strength))
          continue;
      }

      float* const sum = m_block.light[i];
      if constexpr (Rgb)
      {
        sum[0] += red * strength;
        sum[1] += green * strength;
        sum[2] += blue * strength;
      }
      if constexpr (Alpha)
        sum[3] += alpha * strength;
    }
  };

  const auto with_components = [&]<Attenuation Attn, DiffuseFunc Diffuse>() {
    if (pass.rgb && pass.alpha)
      run.template operator()<Attn, Diffuse, true, true>();
    else if (pass.rgb)
      run.template operator()<Attn, Diffuse, true, false>();
    else
      run.template operator()<Attn, Diffuse, false, true>();
  };
  const auto with_diffuse = [&]<Attenuation Attn>() {
    switch (pass.diffuse)
    {
    case DiffuseFunc::Sign:
      with_components.template operator()<Attn, DiffuseFunc::Sign>();
      break;
    case DiffuseFunc::Clamp:
      with_components.template operator()<Attn, DiffuseFunc::Clamp>();
      break;
    default:
      // Without attenuation either, it was added to the ambient colour.
      if constexpr (Attn == Attenuation::Specular || Attn == Attenuation::Spot)
        with_components.template operator()<Attn, DiffuseFunc::None>();
      break;
    }
  };
  switch (pass.attenuation)
  {
  case Attenuation::None:
    with_diffuse.template operator()<Attenuation::None>();
    break;
  case Attenuation::Directional:
    with_diffuse.template operator()<Attenuation::Directional>();
    break;
  case Attenuation::Specular:
    with_diffuse.template operator()<Attenuation::Specular>();
    break;
  case Attenuation::Spot:
    with_diffuse.template operator()<Attenuation::Spot>();
    break;
  }
}

void VertexConverter::NeedChannel(int channel)
{
  if (m_block.valid & (VALID_CHANNEL << channel))
    return;
  m_block.valid |= VALID_CHANNEL << channel;
  if (!m_channels[channel].valid)
    PlanChannel(channel);

  const ChannelPlan& plan = m_channels[channel];
  u32* const out = m_block.channel[channel];
  const u32* const vertex_color = m_block.vertex_color[channel];
  const u32 count = m_block.count;
  if (plan.uses_vertex_color)
    NeedVertexColor(channel);

  if (!plan.lit)
  {
    if (!plan.uses_vertex_color)
    {
      std::fill_n(out, count, plan.constant);
      return;
    }
    for (u32 i = 0; i < count; ++i)
      out[i] = (vertex_color[i] & plan.vertex_mask) | plan.constant;
    return;
  }

  if (plan.needs_view_position)
    NeedViewPositions();
  if (plan.needs_normal)
    NeedViewNormals();

  // Start with the ambient colour.
  for (u32 i = 0; i < count; ++i)
    std::memcpy(m_block.light[i], plan.ambient, sizeof(plan.ambient));
  if (plan.ambient_vertex[0])
  {
    for (u32 i = 0; i < count; ++i)
    {
      for (int c = 0; c < 3; ++c)
        m_block.light[i][c] += ColorByte(vertex_color[i], c);
    }
  }
  if (plan.ambient_vertex[1])
  {
    for (u32 i = 0; i < count; ++i)
      m_block.light[i][3] += ColorByte(vertex_color[i], 3);
  }

  for (int i = 0; i < plan.num_passes; ++i)
    AddLight(plan.passes[i]);

  // Multiply by the material colour.
  const bool rgb = plan.lighting_enabled[0];
  const bool alpha = plan.lighting_enabled[1];
  for (u32 i = 0; i < count; ++i)
  {
    const u32 material =
        plan.vertex_mask ? ((vertex_color[i] & plan.vertex_mask) | plan.constant) : plan.constant;
    const auto shade = [&](int component) {
      int light = static_cast<int>(m_block.light[i][component]);
      light = std::clamp(light, 0, 255);
      light += light >> 7;
      return ((((material >> (8 * component)) & 0xFF) * static_cast<u32>(light)) >> 8)
             << (8 * component);
    };
    u32 result = 0;
    result |= rgb ? (shade(0) | shade(1) | shade(2)) : (material & 0x00FFFFFF);
    result |= alpha ? shade(3) : (material & 0xFF000000);
    out[i] = result;
  }
}

// The generated texture coordinate, before it is scaled to texels and divided by q.
void VertexConverter::NeedCoord(int coord)
{
  if (m_block.valid & (VALID_COORD << coord))
    return;
  m_block.valid |= VALID_COORD << coord;

  const u32 count = m_block.count;
  float(*const out)[3] = m_block.coords[coord];
  const TexMtxInfo& info = xfmem.texMtxInfo[coord];
  const auto clear = [&] { std::memset(out, 0, sizeof(out[0]) * count); };

  if (info.texgentype == TexGenType::EmbossMap)
  {
    const int source = static_cast<int>(info.embosssourceshift);
    if (source >= coord)
    {
      clear();
      return;
    }
    NeedCoord(source);
    NeedViewPositions();
    NeedViewTangents();
    const Light& light = xfmem.lights[info.embosslightshift];
    for (u32 i = 0; i < count; ++i)
    {
      const float x = light.dpos[0] - m_block.view[i][0];
      const float y = light.dpos[1] - m_block.view[i][1];
      const float z = light.dpos[2] - m_block.view[i][2];
      const float scale = 1.0f / Sqrt(x * x + y * y + z * z);
      const float* const t = m_block.view_normals[1][i];
      const float* const b = m_block.view_normals[2][i];
      const float* const base = m_block.coords[source][i];
      out[i][0] = base[0] + (x * t[0] + y * t[1] + z * t[2]) * scale;
      out[i][1] = base[1] + (x * b[0] + y * b[1] + z * b[2]) * scale;
      out[i][2] = base[2];
    }
    return;
  }
  if (info.texgentype == TexGenType::Color0 || info.texgentype == TexGenType::Color1)
  {
    const int channel = info.texgentype == TexGenType::Color0 ? 0 : 1;
    NeedChannel(channel);
    for (u32 i = 0; i < count; ++i)
    {
      out[i][0] = ColorByte(m_block.channel[channel][i], 0) * (1.0f / 255);
      out[i][1] = ColorByte(m_block.channel[channel][i], 1) * (1.0f / 255);
      out[i][2] = 1.0f;
    }
    return;
  }

  // Where the coordinates come from.
  const float(*in)[3] = out;
  switch (info.sourcerow)
  {
  case SourceRow::Geom:
    NeedObjectPositions();
    in = m_block.object;
    break;
  case SourceRow::Normal:
    NeedNormals(false);
    in = m_block.normals[0];
    break;
  case SourceRow::BinormalT:
    NeedNormals(true);
    in = m_block.normals[1];
    break;
  case SourceRow::BinormalB:
    NeedNormals(true);
    in = m_block.normals[2];
    break;
  default:
  {
    const u32 index = static_cast<u32>(info.sourcerow.Value()) - static_cast<u32>(SourceRow::Tex0);
    if (index > 7 || m_coords[index].mode == VertexComponentFormat::NotPresent)
    {
      for (u32 i = 0; i < count; ++i)
      {
        out[i][0] = out[i][1] = 0.0f;
        out[i][2] = 1.0f;
      }
      break;
    }
    const Attribute& attribute = m_coords[index];
    const float scale = attribute.scale;
    WithFetch(attribute, m_block.src, m_src_stride, [&](auto fetch) {
      WithComponentType(attribute.format, [&](auto type) {
        using T = decltype(type);
        const bool two = attribute.elements == 2;
        // Shadow the Hedgehog has NaNs here, and expects them to be 1.
        const auto read = [&](const u8* p) {
          const float v = ReadScaled<T>(p, scale);
          if constexpr (std::is_same_v<T, float>)
            return v == v ? v : 1.0f;
          else
            return v;
        };
        for (u32 i = 0; i < count; ++i)
        {
          const u8* const p = fetch.Next();
          out[i][0] = read(p);
          out[i][1] = two ? read(p + sizeof(T)) : 0.0f;
          out[i][2] = 1.0f;
        }
      });
    });
    break;
  }
  }
  // Two input components: the third is 1.
  const bool keep_z = info.inputform == TexInputForm::ABC1;

  const float* m = PositionMatrix(CoordMatrixIndex(coord));
  const u8* matrix_index = nullptr;
  if (m_coord_index_offset[coord] >= 0)
    matrix_index = m_block.src + m_coord_index_offset[coord];
  const bool has_q = info.projection == TexSize::STQ;
  for (u32 i = 0; i < count; ++i)
  {
    if (matrix_index)
    {
      m = PositionMatrix(*matrix_index);
      matrix_index += m_src_stride;
    }
    const float x = in[i][0], y = in[i][1], z = keep_z ? in[i][2] : 1.0f;
    out[i][0] = m[0] * x + m[1] * y + m[2] * z + m[3];
    out[i][1] = m[4] * x + m[5] * y + m[6] * z + m[7];
    out[i][2] = has_q ? m[8] * x + m[9] * y + m[10] * z + m[11] : 1.0f;
  }

  if (xfmem.dualTexTrans.enabled)
  {
    const PostMtxInfo& post_info = xfmem.postMtxInfo[coord];
    if (post_info.normalize)
    {
      for (u32 i = 0; i < count; ++i)
      {
        const float square = out[i][0] * out[i][0] + out[i][1] * out[i][1] + out[i][2] * out[i][2];
        const float scale = 1.0f / Sqrt(square);
        for (int c = 0; c < 3; ++c)
          out[i][c] *= scale;
      }
    }
    TransformPoints(&xfmem.postMatrices[post_info.index * 4], out, out, count);
  }

  // The GameCube has a special case for q = 0 (Rogue Squadron 3's Hoth sky, The Last Story).
  for (u32 i = 0; i < count; ++i)
  {
    if ((Load32(&out[i][2]) & 0x7FFFFFFF) == 0)
    {
      out[i][0] = std::clamp(out[i][0] * 0.5f, -1.0f, 1.0f);
      out[i][1] = std::clamp(out[i][1] * 0.5f, -1.0f, 1.0f);
    }
  }
}

bool VertexConverter::WritePositions(u8* out, u32 stride)
{
  const u32 count = m_block.count;
  LargestFloat largest;
  if (IsSkinned())
  {
    NeedViewPositions();
    for (u32 i = 0; i < count; ++i, out += stride)
    {
      for (u32 c = 0; c < 3; ++c)
      {
        const u32 bits = Load32(&m_block.view[i][c]);
        largest.Add(bits);
        Store32(out + c * 4, bits);
      }
    }
    return largest.IsGpuFloat();
  }

  const bool three = m_position.elements == 3;
  WithFetch(m_position, m_block.src, m_src_stride, [&](auto fetch) {
    WithComponentType(m_position.format, [&](auto type) {
      using T = decltype(type);
      if constexpr (std::is_same_v<T, s16>)
      {
        if (three)
        {
          for (u32 i = 0; i < count; ++i, out += stride)
          {
            const u8* const p = fetch.Next();
            Store32(out, SwapHalves(Load32(p)));
            Store32(out + 4, Common::swap16(Load16(p + 4)) | 0x10000u);
          }
        }
        else
        {
          for (u32 i = 0; i < count; ++i, out += stride)
          {
            Store32(out, SwapHalves(Load32(fetch.Next())));
            Store32(out + 4, 0x10000u);
          }
        }
      }
      else if constexpr (std::is_same_v<T, float>)
      {
        for (u32 i = 0; i < count; ++i, out += stride)
        {
          const u8* const p = fetch.Next();
          const u32 x = Common::swap32(Load32(p));
          const u32 y = Common::swap32(Load32(p + 4));
          const u32 z = three ? Common::swap32(Load32(p + 8)) : 0;
          largest.Add(x);
          largest.Add(y);
          largest.Add(z);
          Store32(out, x);
          Store32(out + 4, y);
          Store32(out + 8, z);
        }
      }
      else if constexpr (std::is_same_v<T, u16>)
      {
        for (u32 i = 0; i < count; ++i, out += stride)
        {
          const u8* const p = fetch.Next();
          StoreFloat(out, ReadComponent<u16>(p));
          StoreFloat(out + 4, ReadComponent<u16>(p + 2));
          StoreFloat(out + 8, three ? ReadComponent<u16>(p + 4) : 0.0f);
        }
      }
      else
      {
        for (u32 i = 0; i < count; ++i, out += stride)
        {
          const u8* const p = fetch.Next();
          const u32 x = static_cast<u16>(static_cast<s16>(static_cast<T>(p[0])));
          const u32 y = static_cast<u16>(static_cast<s16>(static_cast<T>(p[1])));
          const u32 z = three ? static_cast<u16>(static_cast<s16>(static_cast<T>(p[2]))) : 0;
          Store32(out, x | (y << 16));
          Store32(out + 4, z | 0x10000u);
        }
      }
    });
  });
  return largest.IsGpuFloat();
}

void VertexConverter::WriteMatrixIndices(u8* out, u32 stride)
{
  const u8* src = m_block.src;
  for (u32 i = 0; i < m_block.count; ++i, src += m_src_stride, out += stride)
  {
    const u32 indices = Load32(src);
    Store32(out, m_has_index_one ? (indices & 0x00FFFFFF) | 1 << 24 : indices);
  }
}

void VertexConverter::WriteColors(u8* out, u32 stride)
{
  if (m_color_origin == Origin::Computed)
  {
    WriteComputedColors(out, stride);
    return;
  }
  const int channel = static_cast<int>(m_needs.rgb) - static_cast<int>(ColorSource::Channel0);
  NeedVertexColor(channel);
  for (u32 i = 0; i < m_block.count; ++i, out += stride)
    Store32(out, m_block.vertex_color[channel][i]);
}

void VertexConverter::WriteComputedColors(u8* out, u32 stride)
{
  const u32 count = m_block.count;
  if (!m_needs.HasSingleChannel())
  {
    NeedChannel(0);
    NeedChannel(1);
    for (u32 i = 0; i < count; ++i, out += stride)
      Store32(out, MixChannels(m_needs, m_block.channel[0][i], m_block.channel[1][i]));
    return;
  }

  // -1: it isn't used.
  const int channel = int(m_needs.rgb) - int(ColorSource::Channel0);
  if (channel < 0 || (!m_channels[channel].lit && !m_channels[channel].uses_vertex_color))
  {
    const u32 constant = channel < 0 ? 0 : m_channels[channel].constant;
    for (u32 i = 0; i < count; ++i, out += stride)
      Store32(out, constant);
    return;
  }
  const u32* in;
  if (!m_channels[channel].lit && m_channels[channel].vertex_mask == WHITE)
  {
    NeedVertexColor(channel);
    in = m_block.vertex_color[channel];
  }
  else
  {
    NeedChannel(channel);
    in = m_block.channel[channel];
  }
  for (u32 i = 0; i < count; ++i, out += stride)
    Store32(out, in[i]);
}

void VertexConverter::WriteNormals(u8* out, u32 stride)
{
  const u32 count = m_block.count;
  if (IsSkinned())
  {
    // In view space, but as long as the matrices make them: the shader takes care of that.
    NeedNormals(false);
    for (u32 i = 0; i < count; ++i, out += stride)
    {
      float normal[1][3];
      TransformVectors(NormalMatrix(m_block.position_index[i]), &m_block.normals[0][i], normal, 1);
      for (u32 c = 0; c < 3; ++c)
        Store32(out + c * 4, ReplaceBadFloat(Load32(&normal[0][c]), 0));
    }
    return;
  }

  WithFetch(m_normals[0], m_block.src, m_src_stride, [&](auto fetch) {
    WithComponentType(m_normals[0].format, [&](auto type) {
      using T = decltype(type);
      for (u32 i = 0; i < count; ++i, out += stride)
      {
        const u8* const p = fetch.Next();
        if constexpr (std::is_same_v<T, s8>)
        {
          Store32(out, p[0] | (p[1] << 8) | (p[2] << 16));
        }
        else if constexpr (std::is_same_v<T, s16>)
        {
          Store32(out, SwapHalves(Load32(p)));
          Store32(out + 4, Common::swap16(Load16(p + 4)));
        }
        else if constexpr (std::is_same_v<T, float>)
        {
          for (u32 c = 0; c < 3; ++c)
            Store32(out + c * 4, ReplaceBadFloat(Common::swap32(Load32(p + c * 4)), 0));
        }
        else
        {
          for (u32 c = 0; c < 3; ++c)
            StoreFloat(out + c * 4, ReadComponent<T>(p + c * sizeof(T)));
        }
      }
    });
  });
}

static float InverseQ(float q)
{
  return std::fabs(q) > 1e-6f ? 1.0f / q : 1.0f;
}

void VertexConverter::WriteCoords(int unit, u8* out, u32 stride)
{
  const u32 count = m_block.count;
  if (m_coord_origin[unit] == Origin::None)
    return;

  if (m_coord_origin[unit] == Origin::Computed)
  {
    const int coord = m_needs.coord[unit];
    NeedCoord(coord);
    const float su =
        m_needs.scale[unit][0] * static_cast<float>(bpmem.texcoords[coord].s.scale_minus_1 + 1);
    const float sv =
        m_needs.scale[unit][1] * static_cast<float>(bpmem.texcoords[coord].t.scale_minus_1 + 1);
    const float(*const in)[3] = m_block.coords[coord];
    for (u32 i = 0; i < count; ++i, out += stride)
    {
      float u = in[i][0] * su;
      float v = in[i][1] * sv;
      if (Load32(&in[i][2]) != 0x3F800000)  // 1.0
      {
        const float inverse_q = InverseQ(in[i][2]);
        u *= inverse_q;
        v *= inverse_q;
      }
      Store32(out, ReplaceBadFloat(Load32(&u), 0));
      Store32(out + 4, ReplaceBadFloat(Load32(&v), 0));
    }
    return;
  }

  const Attribute& attribute = m_coords[m_raw_coord[unit]];
  const bool two = attribute.elements == 2;
  WithFetch(attribute, m_block.src, m_src_stride, [&](auto fetch) {
    WithComponentType(attribute.format, [&](auto type) {
      using T = decltype(type);
      if constexpr (std::is_same_v<T, s16>)
      {
        for (u32 i = 0; i < count; ++i, out += stride)
        {
          const u8* const p = fetch.Next();
          Store32(out, two ? SwapHalves(Load32(p)) : Common::swap16(Load16(p)));
        }
      }
      else if constexpr (std::is_same_v<T, float>)
      {
        // Shadow the Hedgehog has NaNs here, and expects them to be 1.
        const auto read = [](const u8* p) {
          return ReplaceBadFloat(Common::swap32(Load32(p)), 0x3F800000);
        };
        for (u32 i = 0; i < count; ++i, out += stride)
        {
          const u8* const p = fetch.Next();
          Store32(out, read(p));
          Store32(out + 4, two ? read(p + 4) : 0);
        }
      }
      else if constexpr (std::is_same_v<T, u16>)
      {
        if (m_layout.coords[unit] == CoordType::Bytes)
        {
          for (u32 i = 0; i < count; ++i, out += stride)
          {
            const u8* const p = fetch.Next();
            Store32(out, two ? Load32(p) : Load16(p));
          }
          return;
        }
        for (u32 i = 0; i < count; ++i, out += stride)
        {
          const u8* const p = fetch.Next();
          StoreFloat(out, ReadComponent<u16>(p));
          StoreFloat(out + 4, two ? ReadComponent<u16>(p + 2) : 0.0f);
        }
      }
      else
      {
        for (u32 i = 0; i < count; ++i, out += stride)
        {
          const u8* const p = fetch.Next();
          const u32 u = static_cast<u16>(static_cast<s16>(static_cast<T>(p[0])));
          const u32 v = two ? static_cast<u16>(static_cast<s16>(static_cast<T>(p[1]))) : 0;
          Store32(out, u | (v << 16));
        }
      }
    });
  });
}

// Remembers where the last vertex of a draw has its normal. That is quick, and hardly any game
// needs more than that.
void VertexConverter::KeepLastNormal(const u8* last_vertex)
{
  if (m_normals[0].mode == VertexComponentFormat::NotPresent)
    return;
  m_last_normal_format = m_normals[0];
  if (m_normals[0].mode == VertexComponentFormat::Direct)
  {
    // The FIFO's data won't stay.
    const u32 size = 3 * GetElementSize(static_cast<ComponentFormat>(m_normals[0].format));
    for (u32 i = 0; i < 3; ++i)
    {
      const Attribute& attribute = m_normals[i];
      m_last_normal[i] = nullptr;
      if (attribute.mode == VertexComponentFormat::NotPresent)
        continue;
      u8* const copy = m_last_direct_normal.data() + i * size;
      std::memcpy(copy, last_vertex + attribute.offset, size);
      m_last_normal[i] = copy;
    }
    return;
  }
  for (u32 i = 0; i < 3; ++i)
  {
    const Attribute& attribute = m_normals[i];
    m_last_normal[i] = nullptr;
    if (attribute.mode == VertexComponentFormat::NotPresent)
      continue;
    WithFetch(attribute, last_vertex, 0, [&](auto fetch) { m_last_normal[i] = fetch.Next(); });
  }
}

void VertexConverter::StoreLastNormal()
{
  std::array<float, 4>* const caches[3] = {&VertexLoaderManager::normal_cache,
                                           &VertexLoaderManager::tangent_cache,
                                           &VertexLoaderManager::binormal_cache};
  for (u32 i = 0; i < 3; ++i)
  {
    const u8* const data = std::exchange(m_last_normal[i], nullptr);
    if (!data)
      continue;
    WithComponentType(m_last_normal_format.format, [&](auto type) {
      using T = decltype(type);
      for (u32 c = 0; c < 3; ++c)
        (*caches[i])[c] = ReadScaled<T>(data + c * sizeof(T), m_last_normal_format.scale);
    });
  }
}

void VertexConverter::GetColors(const u8* src, u32 count, u32* colors)
{
  while (count != 0)
  {
    const u32 n = std::min(count, BLOCK);
    StartBlock(src, n);
    WriteComputedColors(reinterpret_cast<u8*>(colors), sizeof(u32));
    src += n * m_src_stride;
    colors += n;
    count -= n;
  }
}

void VertexConverter::GetClipPositions(const u8* src, u32 count, float (*positions)[4])
{
  while (count != 0)
  {
    const u32 n = std::min(count, BLOCK);
    StartBlock(src, n);
    NeedViewPositions();
    for (u32 i = 0; i < n; ++i)
    {
      const float* const view = m_block.view[i];
      for (int row = 0; row < 4; ++row)
      {
        const float* const m = m_view_to_clip[row];
        positions[i][row] = m[0] * view[0] + m[1] * view[1] + m[2] * view[2] + m[3];
      }
    }
    src += n * m_src_stride;
    positions += n;
    count -= n;
  }
}

VertexConverter::Counts VertexConverter::Convert(Primitive primitive, u32 count, const u8* src,
                                                 u8* vertices, u16* indices, u32 first_index)
{
  if (m_position.mode == VertexComponentFormat::NotPresent)
    return {0, 0};
  if (m_position.mode != VertexComponentFormat::Direct)
    count = RemoveSkipped(&src, count);
  if (count == 0)
    return {0, 0};
  KeepLastNormal(src + (count - 1) * m_src_stride);

  if (primitive == Primitive::GX_DRAW_LINES || primitive == Primitive::GX_DRAW_LINE_STRIP)
  {
    return ConvertLines(primitive == Primitive::GX_DRAW_LINE_STRIP, count, src, vertices, indices,
                        first_index);
  }
  if (primitive == Primitive::GX_DRAW_POINTS)
    return ConvertPoints(count, src, vertices, indices, first_index);

  const u32 stride = m_layout.Stride();
  u8* out = vertices;
  for (u32 done = 0; done < count;)
  {
    const u32 n = std::min(count - done, BLOCK);
    StartBlock(src, n);
    if (!WritePositions(out, stride)) [[unlikely]]
      return {0, 0};
    if (m_layout.matrix_indices)
      WriteMatrixIndices(out + m_layout.MatrixIndicesOffset(), stride);
    if (m_layout.color)
      WriteColors(out + m_layout.ColorOffset(), stride);
    if (m_layout.normal != NormalType::None)
      WriteNormals(out + m_layout.NormalOffset(), stride);
    for (int unit = 0; unit < NUM_UNITS; ++unit)
      WriteCoords(unit, out + m_layout.CoordOffset(unit), stride);
    done += n;
    src += n * m_src_stride;
    out += n * stride;
  }
  const u16* const end = WriteIndices(primitive, count, first_index, indices);
  return {count, static_cast<u32>(end - indices)};
}

void VertexConverter::Release()
{
  m_last_normal = {};
  m_copy_format = {};
  m_copy_code = {};
  ForgetCopyCode();
}

// Finds the arrays that the vertices' indices are for. Returns false if a wrong index could lead
// out of the memory.
bool VertexConverter::FindCopiedArrays(CopyArrays* arrays) const
{
  // The largest attribute has 12 bytes.
  constexpr u32 MAX_READ = 16;
  auto out = arrays->begin();
  for (u32 i = 0; i < m_copy_format.num_attributes; ++i)
  {
    const CopiedAttribute& attribute = m_copy_format.attributes[i];
    if (!attribute.IsIndexed())
      continue;
    const u8* const base = VertexLoaderManager::cached_arraybases[m_copied_arrays[i]];
    if (m_memory_end - base < static_cast<ptrdiff_t>(0xFFFF * attribute.array_stride + MAX_READ))
      return false;
    *out++ = base;
  }
  return true;
}

bool VertexConverter::GetCopySource(CopySource* source) const
{
  source->code_id = m_copy_code.id;
  return m_copy_code.code && FindCopiedArrays(&source->arrays);
}

u32 VertexConverter::FindArrayParts(const u8* const command, const u8* const end,
                                    ArrayParts* parts) const
{
  // The largest attribute has this many bytes.
  constexpr u32 MAX_SIZE = 12;
  u32 num_parts = 0;
  for (u32 i = 0; i < m_copy_format.num_attributes; ++i)
  {
    const CopiedAttribute& attribute = m_copy_format.attributes[i];
    if (!attribute.IsIndexed())
      continue;
    u32 first = 0xFFFF;
    u32 last = 0;
    for (const u8* draw = command; draw != end;)
    {
      const u8* const vertices = GetVertices(draw);
      draw = vertices + GetVertexCount(draw) * m_src_stride;
      for (const u8* index = vertices + attribute.offset; index < draw; index += m_src_stride)
      {
        const u32 value = attribute.index_size == 1 ? *index : Common::swap16(index);
        first = std::min(first, value);
        last = std::max(last, value);
      }
    }
    if (first > last)
      continue;
    const u8* const base = VertexLoaderManager::cached_arraybases[m_copied_arrays[i]];
    (*parts)[num_parts++] = {.begin = base + first * attribute.array_stride,
                             .end = base + last * attribute.array_stride + MAX_SIZE};
  }
  return num_parts;
}

const u8* VertexConverter::CopyDraws(const u8* command, const u8* end, VertexOutput* output)
{
  CopyArrays arrays;
  if (!m_copy_code.code || !FindCopiedArrays(&arrays))
    return command;

  const void* const code = m_copy_code.code;
  const u32 src_stride = m_src_stride;
  VertexOutput out = *output;
  const u8* const first_command = command;
  while (command != end)
  {
    const u32 count = GetVertexCount(command);
    // (Convert() keeps the normals of draws that are too small for a triangle.)
    if (count < 3 || count > out.max_vertices - out.num_vertices ||
        static_cast<ptrdiff_t>(count * 3) > out.indices_end - out.indices)
    {
      break;
    }
    const u8* const vertices = GetVertices(command);
    const u8* const vertices_end = vertices + count * src_stride;
    u8* const next = CopyVertices(code, vertices, vertices_end, out.vertices, arrays);
    if (!next)
      break;
    out.vertices = next;
    out.indices = WriteIndices(GetPrimitive(command), count, out.num_vertices, out.indices);
    out.num_vertices += count;
    command = vertices_end;
  }
  if (command != first_command)
    KeepLastNormal(command - src_stride);
  *output = out;
  return command;
}

// ---- Lines and points ----

struct VertexConverter::ExpandedVertex
{
  float clip[4];
  u32 color;
  float coords[NUM_UNITS][2];
  float inverse_q[NUM_UNITS];
};

void VertexConverter::ReadExpanded(const u8* src, u32 count, ExpandedVertex* out)
{
  StartBlock(src, count);
  const float(*in)[3];
  if (IsSkinned())
  {
    NeedViewPositions();
    in = m_block.view;
  }
  else
  {
    NeedObjectPositions();
    in = m_block.object;
  }
  for (u32 i = 0; i < count; ++i)
  {
    for (int row = 0; row < 4; ++row)
    {
      const float* const m = m_expand_position_matrix[row];
      out[i].clip[row] = m[0] * in[i][0] + m[1] * in[i][1] + m[2] * in[i][2] + m[3];
    }
  }
  WriteColors(reinterpret_cast<u8*>(&out[0].color), sizeof(ExpandedVertex));
  for (int unit = 0; unit < NUM_UNITS; ++unit)
  {
    if (m_coord_origin[unit] == Origin::None)
      continue;
    WriteCoords(unit, reinterpret_cast<u8*>(out[0].coords[unit]), sizeof(ExpandedVertex));
    const float(*const coords)[3] = m_block.coords[m_needs.coord[unit]];
    for (u32 i = 0; i < count; ++i)
      out[i].inverse_q[unit] = InverseQ(coords[i][2]);
  }
}

namespace
{
// How far the texture coordinates of a wide line's or point's far side move, in 3DS coordinates.
float ExpandOffset(u32 setting, bool enabled, u32 size_minus_1, float scale)
{
  return enabled ? LINE_POINT_OFFSETS[setting & 7] * static_cast<float>(size_minus_1 + 1) * scale :
                   0.0f;
}
}  // namespace

VertexConverter::Counts VertexConverter::ConvertLines(bool strip, u32 count, const u8* src,
                                                      u8* vertices, u16* indices, u32 first_index)
{
  float offsets[NUM_UNITS] = {};
  for (int unit = 0; unit < NUM_UNITS; ++unit)
  {
    if (m_coord_origin[unit] == Origin::None)
      continue;
    const auto& size = bpmem.texcoords[m_needs.coord[unit]].s;
    offsets[unit] = ExpandOffset(bpmem.lineptwidth.lineoff, size.line_offset, size.scale_minus_1,
                                 m_needs.scale[unit][0]);
  }

  u8* out = vertices;
  u16* index = indices;
  u32 next = first_index;
  const auto put = [&](const ExpandedVertex& v, float x, float y, bool far_side) {
    StoreFloat(out, v.clip[0] + x);
    StoreFloat(out + 4, v.clip[1] + y);
    StoreFloat(out + 8, v.clip[2]);
    Store32(out + 12, v.color);
    out += 16;
    for (int unit = 0; unit < NUM_UNITS; ++unit)
    {
      if (m_coord_origin[unit] == Origin::None)
        continue;
      StoreFloat(out, v.coords[unit][0] + (far_side ? offsets[unit] * v.inverse_q[unit] : 0.0f));
      StoreFloat(out + 4, v.coords[unit][1]);
      out += 8;
    }
  };

  const auto draw = [&](const ExpandedVertex& v0, const ExpandedVertex& v1) {
    // Cut off what is in front of the near plane (z < -w in the 3DS' clip space).
    const float distance0 = v0.clip[2] + v0.clip[3], distance1 = v1.clip[2] + v1.clip[3];
    const bool out0 = distance0 < 0, out1 = distance1 < 0;
    if (out0 && out1)
      return;
    ExpandedVertex ends[2] = {v0, v1};
    if (out0 || out1)
    {
      const float t = distance0 / (distance0 - distance1);
      ExpandedVertex& cut = ends[out0 ? 0 : 1];
      for (int i = 0; i < 4; ++i)
        cut.clip[i] = v0.clip[i] + (v1.clip[i] - v0.clip[i]) * t;
      for (int unit = 0; unit < NUM_UNITS; ++unit)
      {
        for (int i = 0; i < 2; ++i)
        {
          cut.coords[unit][i] = v0.coords[unit][i] + (v1.coords[unit][i] - v0.coords[unit][i]) * t;
        }
        cut.inverse_q[unit] = v0.inverse_q[unit] + (v1.inverse_q[unit] - v0.inverse_q[unit]) * t;
      }
    }
    for (ExpandedVertex& v : ends)
    {
      if (!(v.clip[3] > 1e-7f))
        return;
      const float scale = 1.0f / v.clip[3];
      for (int i = 0; i < 3; ++i)
      {
        v.clip[i] *= scale;
        if (!IsGpuFloat(v.clip[i]))
          return;
      }
    }
    // The GameCube makes lines wider either across or down, whichever suits their slope.
    const float dx = ends[1].clip[0] - ends[0].clip[0];
    const float dy = ends[1].clip[1] - ends[0].clip[1];
    float x = 0, y = 0;
    if (std::fabs(dx) > std::fabs(dy))
      y = dx > 0 ? m_line_radius : -m_line_radius;
    else
      x = dy < 0 ? m_line_radius : -m_line_radius;
    put(ends[0], x, y, false);
    put(ends[1], x, y, false);
    put(ends[1], -x, -y, true);
    put(ends[0], -x, -y, true);
    WriteTriangle(index, next, next + 1, next + 2);
    WriteTriangle(index, next, next + 2, next + 3);
    next += 4;
  };

  // Blocks overlap by a vertex in a strip.
  constexpr u32 LINE_BLOCK = 32;
  ExpandedVertex block[LINE_BLOCK];
  for (u32 done = 0; done + 2 <= count;)
  {
    const u32 n = std::min(count - done, LINE_BLOCK);
    ReadExpanded(src + done * m_src_stride, n, block);
    for (u32 i = 0; i + 2 <= n; i += strip ? 1 : 2)
      draw(block[i], block[i + 1]);
    done += strip ? n - 1 : n;
  }
  return {next - first_index, static_cast<u32>(index - indices)};
}

VertexConverter::Counts VertexConverter::ConvertPoints(u32 count, const u8* src, u8* vertices,
                                                       u16* indices, u32 first_index)
{
  float offsets[NUM_UNITS][2] = {};
  for (int unit = 0; unit < NUM_UNITS; ++unit)
  {
    if (m_coord_origin[unit] == Origin::None)
      continue;
    const auto& size = bpmem.texcoords[m_needs.coord[unit]];
    offsets[unit][0] = ExpandOffset(bpmem.lineptwidth.pointoff, size.s.point_offset,
                                    size.s.scale_minus_1, m_needs.scale[unit][0]);
    offsets[unit][1] = ExpandOffset(bpmem.lineptwidth.pointoff, size.s.point_offset,
                                    size.t.scale_minus_1, m_needs.scale[unit][1]);
  }

  u8* out = vertices;
  u16* index = indices;
  u32 next = first_index;
  constexpr u32 POINT_BLOCK = 32;
  ExpandedVertex block[POINT_BLOCK];
  for (u32 done = 0; done < count;)
  {
    const u32 n = std::min(count - done, POINT_BLOCK);
    ReadExpanded(src + done * m_src_stride, n, block);
    done += n;
    for (u32 i = 0; i < n; ++i)
    {
      const ExpandedVertex& v = block[i];
      if (v.clip[2] + v.clip[3] < 0 || !(v.clip[3] > 1e-7f))
        continue;
      const float scale = 1.0f / v.clip[3];
      if (!IsGpuFloat(v.clip[0] * scale) || !IsGpuFloat(v.clip[1] * scale) ||
          !IsGpuFloat(v.clip[2] * scale))
      {
        continue;
      }
      for (int corner = 0; corner < 4; ++corner)
      {
        const bool right = corner == 1 || corner == 2;
        const bool below = corner >= 2;
        StoreFloat(out, v.clip[0] * scale + (right ? m_point_radius : -m_point_radius));
        StoreFloat(out + 4, v.clip[1] * scale + (below ? -m_point_radius : m_point_radius));
        StoreFloat(out + 8, v.clip[2] * scale);
        Store32(out + 12, v.color);
        out += 16;
        for (int unit = 0; unit < NUM_UNITS; ++unit)
        {
          if (m_coord_origin[unit] == Origin::None)
            continue;
          const float inverse_q = v.inverse_q[unit];
          StoreFloat(out, v.coords[unit][0] + (right ? offsets[unit][0] * inverse_q : 0.0f));
          StoreFloat(out + 4, v.coords[unit][1] + (below ? offsets[unit][1] * inverse_q : 0.0f));
          out += 8;
        }
      }
      WriteTriangle(index, next, next + 1, next + 2);
      WriteTriangle(index, next, next + 2, next + 3);
      next += 4;
    }
  }
  return {next - first_index, static_cast<u32>(index - indices)};
}
}  // namespace SW::CTRGPU
