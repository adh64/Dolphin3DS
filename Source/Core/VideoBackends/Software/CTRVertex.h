// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Turns GameCube vertices (straight from the FIFO and the vertex arrays) into vertices for the 3DS
// GPU. Its vertex shaders do the matrices, the lights and most generated texture coordinates, so
// most attributes only need their bytes swapped here. What the shaders can't do (lights on vertices
// that have matrices of their own, two colour channels at once, and a few others) is worked out on
// the CPU, a small block of vertices at a time.
//
// Plain C++ with no 3DS dependency, so it can be checked on a PC against Dolphin's own code.

#pragma once

#include <array>
#include <cmath>
#include <utility>

#include "Common/CommonTypes.h"
#include "VideoBackends/Software/CTRVertexCopy.h"
#include "VideoCommon/CPMemory.h"
#include "VideoCommon/DirectDraw.h"
#include "VideoCommon/OpcodeDecoding.h"
#include "VideoCommon/XFMemory.h"

namespace SW::CTRGPU
{
// Texture units of the 3DS GPU.
constexpr int NUM_UNITS = 3;

enum class PositionType : u8
{
  Short,  // s16 x, y, z and one that isn't used
  Float,  // float x, y, z
};

enum class NormalType : u8
{
  None,
  Byte,   // s8 x, y, z and a byte that isn't used
  Short,  // s16 x, y, z and one that isn't used
  Float,  // float x, y, z
};

enum class CoordType : u8
{
  None,
  Short,  // s16 u, v
  Bytes,  // u16 u, v, each as two bytes, the upper one first: the GPU has no such numbers
  Float,  // float u, v
};

// The 3DS vertex: position, matrix indices, colour (r, g, b, a bytes), normal, then the used
// texture units.
struct VertexLayout
{
  PositionType position = PositionType::Short;
  // Four bytes: which of the game's matrices it takes. Its shader is CTRGPUSkin.v.pica.
  bool matrix_indices = false;
  bool color = false;
  NormalType normal = NormalType::None;
  CoordType coords[NUM_UNITS] = {CoordType::None, CoordType::None, CoordType::None};

  u32 Stride() const;
  u32 MatrixIndicesOffset() const;
  u32 ColorOffset() const;
  u32 NormalOffset() const;
  u32 CoordOffset(int unit) const;
  bool operator==(const VertexLayout&) const = default;
};
constexpr u32 MAX_VERTEX_STRIDE = 12 + 4 + 4 + 12 + NUM_UNITS * 8;

// The most lights that the vertex shader takes. (One that is different for colour and alpha counts
// twice.)
constexpr int MAX_SHADER_LIGHTS = 8;

// The vertex shaders' uniforms, in their order. See CTRGPUShade.v.pica for what they do.
struct VertexUniforms
{
  struct Light
  {
    float position[3], diffuse_factor;
    float axis[3], diffuse_constant;
    float cos_attenuation[3], diffuse_minimum;
    float distance_attenuation[3], unused;
    float color[4];
  };

  float transform[4][4];
  float coords[NUM_UNITS][2][4];  // rows for u and v of each unit
  // From here on, not for CTRGPUDraw.v.pica.
  float divisors[NUM_UNITS][4];
  float offsets[NUM_UNITS][4];
  float material[2][4];
  // Only for CTRGPUShade.v.pica.
  float ambient[2][4];
  float view[3][4];
  float normals[3][4];
  Light lights[MAX_SHADER_LIGHTS];
  float vectors[NUM_UNITS][3][4];
  // Only for CTRGPUSkin.v.pica, which has the game's matrices (xfmem.posMatrices) in front of them.
  float selectors[NUM_UNITS][4];
  float scales[4];
};

// The parts of them that change together, as bits.
enum UniformGroups : u32
{
  UNIFORMS_TRANSFORM = 1u << 0,
  UNIFORMS_COORDS = 1u << 1,    // with the divisors and the offsets
  UNIFORMS_MATERIAL = 1u << 2,  // with the ambient light
  UNIFORMS_VIEW = 1u << 3,      // with the normals' matrix
  UNIFORMS_VECTORS = 1u << 4,
  UNIFORMS_SELECTORS = 1u << 5,  // with the scales
  // Each light is a group of its own.
  UNIFORMS_FIRST_LIGHT = 1u << 6,
  ALL_UNIFORMS = (UNIFORMS_FIRST_LIGHT << MAX_SHADER_LIGHTS) - 1,
};

// The vertex shaders' switches, in their order.
enum VertexSwitch : u32
{
  IS_LIT = 1u << 0,
  HAS_SPOT_LIGHTS = 1u << 1,
  HAS_SPECULAR_LIGHTS = 1u << 2,
  USES_POSITION = 1u << 3,  // and 1 << 4, 1 << 5 for the other units
  USES_NORMAL = 1u << 6,    // up to 1 << 8
  DIVIDES = 1u << 9,        // up to 1 << 11
  NORMALIZES = 1u << 12,    // up to 1 << 14
};

struct VertexShading
{
  u32 switches = 0;
  // Lights of both kinds. The specular ones come after the others.
  u32 num_spot_lights = 0;
  u32 num_specular_lights = 0;

  bool operator==(const VertexShading&) const = default;
};

// The GameCube has two lit colours per vertex, the 3DS only one. Where that one comes from:
enum class ColorSource : u8
{
  None,  // it isn't used
  Channel0,
  Channel1,
  // Both are used, one after the other. These are close to what the game's combiners do with them.
  Sum,
  Product,
};

// What the pixel side takes from the vertices.
struct VertexNeeds
{
  int num_units = 0;
  u8 coord[NUM_UNITS] = {0, 0, 0};  // GameCube texture coordinate used by each unit
  // From GameCube texels to 3DS texture coordinates.
  float scale[NUM_UNITS][2] = {{1, 1}, {1, 1}, {1, 1}};
  // The texture repeats in this direction, so whole (pairs of) repeats can be left out.
  bool repeats[NUM_UNITS][2] = {};
  ColorSource rgb = ColorSource::Channel0;
  ColorSource alpha = ColorSource::Channel0;

  bool HasSingleChannel() const { return rgb == alpha && rgb <= ColorSource::Channel1; }
  bool UsesChannel(int channel) const
  {
    const auto uses = [channel](ColorSource source) {
      return source >= ColorSource::Sum || int(source) - int(ColorSource::Channel0) == channel;
    };
    return uses(rgb) || uses(alpha);
  }

  bool operator==(const VertexNeeds&) const = default;
};
// The colour for the 3DS from those of the two channels (0xAABBGGRR).
u32 MixChannels(const VertexNeeds& needs, u32 color0, u32 color1);

// Where the picture goes: 3DS clip space x = (screen x - x_offset) * scale - 1, and y the other
// way up.
struct VertexTarget
{
  float x_offset = 0;
  float y_offset = 0;
  float scale = 1;
};

// The 3DS' depth buffer holds 1 - depth: the shader's numbers have only 16 bits of mantissa, and
// like this the most precise ones, near zero, are used for what is far away, where a perspective
// projection needs them. Depth 0..1 also goes to a slightly smaller range, so that rounding in the
// vertex shader doesn't push things that lie exactly on the near or far plane outside, where the
// GPU cuts them off.
constexpr float DEPTH_MARGIN = 1.0f / 4096;
constexpr float DepthToBuffer(float depth)
{
  return (1.0f - depth) * (1.0f - 2 * DEPTH_MARGIN) + DEPTH_MARGIN;
}
// The same as a coordinate in the 3DS' clip space (for w = 1), which goes from -1 (near) to 0.
constexpr float DepthToClip(float depth)
{
  return -DepthToBuffer(depth);
}

// The GPU works with 24-bit floats, which go up to 2^64, and it can hang when it gets something
// that isn't a number. Games do have such things in their matrices and vertices now and then. With
// this limit, multiplying a vertex by a matrix can't end in one either.
constexpr float MAX_GPU_FLOAT = 0x1p31f;
// False if it isn't a number, too.
inline bool IsGpuFloat(float v)
{
  return std::fabs(v) < MAX_GPU_FLOAT;
}

// Where the vertices and the triangles' indices of the next draws go.
struct VertexOutput
{
  u8* vertices;
  u16* indices;
  u32 num_vertices;  // so far: the next one gets this number
  u32 max_vertices;
  const u16* indices_end;
};

class VertexConverter
{
public:
  VertexConverter();

  // Where the memory ends that has the game's arrays. Without this, CopyDraws() does nothing.
  void SetMemoryEnd(const u8* end) { m_memory_end = end; }

  // Whether the vertex shader is CTRGPUShade.v.pica, which does more than multiply by matrices.
  // Everything has to be updated after this.
  void SetShaderCanShade(bool can_shade) { m_shader_can_shade = can_shade; }

  // Whether there's CTRGPUSkin.v.pica, too, for vertices that have matrices of their own. Needs
  // the other one, and everything has to be updated after this.
  void SetShaderCanSkin(bool can_skin) { m_shader_can_skin = can_skin; }

  // The vertex format of the next draw.
  void SetFormat(const TVtxDesc& desc, const VAT& vat);

  // Works out how to convert the vertices of the next draw. `dirty` (DirectDraw::StateDirty) says
  // what may have changed, and `dirty_rows` which rows of the game's matrices
  // (DirectDraw::s_changed_matrix_rows). `needs` can only be new if the pixels' part is dirty (its
  // combiners or textures), and `target` if the scissor rectangle or the viewport is.
  void Update(u32 dirty, u64 dirty_rows, const VertexNeeds& needs, const VertexTarget& target,
              OpcodeDecoder::Primitive primitive);

  // Results of Update().
  // False if there's nothing to see, because the matrix for the positions has something in it that
  // isn't a number. The rest isn't valid then.
  bool IsVisible() const { return m_is_visible; }
  const VertexLayout& GetLayout() const { return m_layout; }
  const VertexUniforms& GetUniforms() const { return m_uniforms; }
  const VertexShading& GetShading() const { return m_shading; }

  // Which UniformGroups may be different from what they were at the last call of this.
  u32 TakeChangedUniforms() { return std::exchange(m_changed_uniforms, 0); }

  // The most vertices and indices `count` GameCube vertices can turn into.
  static u32 MaxVertices(OpcodeDecoder::Primitive primitive, u32 count);
  static u32 MaxIndices(OpcodeDecoder::Primitive primitive, u32 count);

  // Converts `count` vertices to `vertices`, and writes the triangles' indices, starting at
  // `first_index`, to `indices`. Leaves everything out if a position isn't a number.
  struct Counts
  {
    u32 vertices;
    u32 indices;
  };
  Counts Convert(OpcodeDecoder::Primitive primitive, u32 count, const u8* src, u8* vertices,
                 u16* indices, u32 first_index);

  // Does the same as Convert(), many times faster, for draw commands from `command` on. Returns
  // the first one that it has left for Convert(): most games' vertices only have to be copied, but
  // some need more than that. There may also be no room for all of them.
  const u8* CopyDraws(const u8* command, const u8* end, VertexOutput* output);

  // What CopyDraws() makes of the commands depends on nothing but this, and on what is in the
  // game's arrays.
  struct CopySource
  {
    u32 code_id = 0;
    CopyArrays arrays{};

    bool operator==(const CopySource&) const = default;
  };
  // Returns false if CopyDraws() would leave everything for Convert().
  bool GetCopySource(CopySource* source) const;

  // The part of an array that some vertices are from.
  struct ArrayPart
  {
    const u8* begin;
    const u8* end;
  };
  using ArrayParts = std::array<ArrayPart, VertexCopyFormat::MAX_ATTRIBUTES>;
  // Finds those that CopyDraws() reads for all of these commands. Returns how many there are.
  u32 FindArrayParts(const u8* command, const u8* end, ArrayParts* parts) const;

  // To be called instead of CopyDraws() for commands that end here and are drawn without it.
  void SkipDraws(const u8* end) { KeepLastNormal(end - m_src_stride); }

  // Where the vertex at `src` has its position or, if that isn't in an array, its normal in
  // emulated RAM. Null if neither is.
  const u8* FindArrayData(const u8* src) const;

  // Works out the colours that `count` vertices at `src` have in the end, and where they are in the
  // 3DS' clip space, for the report.
  void GetColors(const u8* src, u32 count, u32* colors);
  void GetClipPositions(const u8* src, u32 count, float (*positions)[4]);

  // Draws without normals use the last one of an earlier draw ("LIT" has lit text like that). This
  // writes it to where VertexLoaderManager keeps it.
  void StoreLastNormal();

  // The game ends: its memory goes away, and the next one may be drawn on another core.
  void Release();

private:
  static constexpr u32 BLOCK = 64;

  struct Attribute
  {
    VertexComponentFormat mode = VertexComponentFormat::NotPresent;
    u8 format = 0;    // ComponentFormat or ColorFormat
    u8 elements = 0;  // components
    u8 skip = 0;      // bytes from the indexed element to the first component
    u32 offset = 0;   // in the FIFO vertex
    CPArray array = CPArray::Position;
    float scale = 1;
  };

  struct PreparedLight
  {
    float position[3];
    float direction[3];
    float cos_attenuation[3];
    float distance_attenuation[3];
    float color[4];  // r, g, b, a
  };

  // How a light's attenuation is worked out.
  enum class Attenuation : u8
  {
    None,         // full strength from its position
    Directional,  // full strength, and so far away that its direction is the same everywhere
    Specular,
    Spot,
  };

  // One lighting pass: a light, and which of red/green/blue and alpha it adds to.
  struct LightPass
  {
    PreparedLight light;
    Attenuation attenuation;
    DiffuseFunc diffuse;
    bool rgb;
    bool alpha;
  };

  // How a colour channel is worked out.
  struct ChannelPlan
  {
    bool valid = false;
    bool lit = false;
    bool uses_vertex_color = false;
    bool needs_normal = false;
    bool needs_view_position = false;
    // Unlit: (vertex colour & vertex_mask) | constant.
    u32 vertex_mask = 0;
    u32 constant = 0;
    // Lit: start value per component = ambient + (vertex colour if its flag is set), then the
    // passes, then multiplied by the material colour.
    float ambient[4] = {};
    bool ambient_vertex[2] = {};    // rgb, alpha
    bool lighting_enabled[2] = {};  // rgb, alpha
    int num_passes = 0;
    LightPass passes[16];
  };

  // Where the 3DS vertices get their colour or texture coordinates from.
  enum class Origin : u8
  {
    None,      // they don't have any
    Raw,       // from the GameCube vertex; the shader does the rest
    Computed,  // worked out here
  };

  // What has been worked out for the current block of vertices.
  enum BlockValid : u32
  {
    VALID_OBJECT = 1u << 0,
    VALID_VIEW = 1u << 1,
    VALID_NORMALS = 1u << 2,       // source normal
    VALID_TANGENTS = 1u << 3,      // source tangent and binormal
    VALID_VIEW_NORMALS = 1u << 4,  // transformed and normalised
    VALID_VIEW_TANGENTS = 1u << 5,
    VALID_VERTEX_COLOR = 1u << 6,  // and 1 << 7
    VALID_CHANNEL = 1u << 8,       // and 1 << 9
    VALID_COORD = 1u << 16,        // and up to 1 << 23
  };

  struct Block
  {
    const u8* src;
    u32 count;
    u32 valid;
    u8 position_index[BLOCK];
    float object[BLOCK][3];
    float view[BLOCK][3];
    float normals[3][BLOCK][3];
    float view_normals[3][BLOCK][3];
    u32 vertex_color[2][BLOCK];
    u32 channel[2][BLOCK];
    float light[BLOCK][4];
    float coords[8][BLOCK][3];
  };

  bool HasOwnMatrices() const { return m_position_index_offset >= 0; }
  // They have matrices of their own, and are moved to view space here.
  bool IsSkinned() const { return HasOwnMatrices() && !m_shader_skins; }

  bool CanShaderSkin() const;
  void PlanView(const VertexTarget& target);
  void PlanPosition(const VertexTarget& target);
  void PlanChannel(int channel);
  void PlanCoords(const VertexNeeds& needs);
  bool PlanShaderCoord(int unit, const VertexNeeds& needs);
  void PlanMatrixIndices(const VertexNeeds& needs);
  bool PlanSelector(int unit, int coord);
  void PlanColors();
  bool PlanShaderLights(const ChannelPlan& plan);
  void PlanNormals();
  void PlanCopy();
  bool DescribeCopy(VertexCopyFormat* format);
  bool FindCopiedArrays(CopyArrays* arrays) const;

  u32 RemoveSkipped(const u8** src, u32 count);
  void StartBlock(const u8* src, u32 count);

  void NeedObjectPositions();
  void NeedViewPositions();
  void NeedNormals(bool tangents);
  void NeedViewNormals();
  void NeedViewTangents();
  void NeedVertexColor(int channel);
  void NeedChannel(int channel);
  void NeedCoord(int coord);

  void ReadVec3(const Attribute& attribute, float (*out)[3]) const;
  void AddLight(const LightPass& pass);

  // Returns false if one isn't for the GPU (IsGpuFloat).
  bool WritePositions(u8* out, u32 stride);
  void WriteMatrixIndices(u8* out, u32 stride);
  void WriteColors(u8* out, u32 stride);
  void WriteComputedColors(u8* out, u32 stride);
  void WriteNormals(u8* out, u32 stride);
  void WriteCoords(int unit, u8* out, u32 stride);
  void KeepLastNormal(const u8* last_vertex);

  Counts ConvertLines(bool strip, u32 count, const u8* src, u8* vertices, u16* indices,
                      u32 first_index);
  Counts ConvertPoints(u32 count, const u8* src, u8* vertices, u16* indices, u32 first_index);
  struct ExpandedVertex;
  void ReadExpanded(const u8* src, u32 count, ExpandedVertex* out);

  // Vertex format.
  u32 m_src_stride = 0;
  int m_position_index_offset = -1;
  std::array<int, 8> m_coord_index_offset{};
  Attribute m_position;
  std::array<Attribute, 3> m_normals;
  std::array<Attribute, 2> m_colors;
  std::array<Attribute, 8> m_coords;

  // Where the last vertex with a normal has it: x, y, z, and the same for the tangent and the
  // binormal, if it has them. All of them are of the first one's format.
  std::array<const u8*, 3> m_last_normal{};
  std::array<u8, 36> m_last_direct_normal{};
  Attribute m_last_normal_format;

  bool m_shader_can_shade = false;
  bool m_shader_can_skin = false;

  // Results of Update().
  VertexNeeds m_needs;
  VertexLayout m_layout;
  VertexUniforms m_uniforms{};
  u32 m_changed_uniforms = ALL_UNIFORMS;
  VertexShading m_shading;
  bool m_is_visible = false;
  bool m_expand = false;  // lines and points become triangles here
  bool m_shader_skins = false;
  // The vertices' fourth matrix index is a 1 instead: what units with the same matrix for all
  // vertices multiply by.
  bool m_has_index_one = false;
  float m_expand_position_matrix[4][4] = {};
  float m_view_to_clip[4][4] = {};
  float m_line_radius = 0, m_point_radius = 0;  // in 3DS clip space
  std::array<ChannelPlan, 2> m_channels;
  Origin m_color_origin = Origin::None;
  bool m_lights_need_normal = false;  // in the shader
  // The rows of the game's matrices that the shader's texture coordinates depend on.
  u64 m_coord_rows = 0;
  std::array<Origin, NUM_UNITS> m_coord_origin{};
  std::array<u8, NUM_UNITS> m_raw_coord{};  // vertex attribute copied by Raw
  // How CopyDraws() does it, if it can.
  VertexCopyFormat m_copy_format;
  std::array<CPArray, VertexCopyFormat::MAX_ATTRIBUTES> m_copied_arrays{};
  CopyCode m_copy_code;
  const u8* m_memory_end = nullptr;

  Block m_block;
};
}  // namespace SW::CTRGPU
