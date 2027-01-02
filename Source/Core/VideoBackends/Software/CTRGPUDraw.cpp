// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoBackends/Software/CTRGPUInternal.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include "Common/Assert.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/HW/Memmap.h"
#include "Core/System.h"
#include "VideoBackends/Software/CTRGPU.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/DirectDraw.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/FrameSkip.h"
#include "VideoCommon/VertexLoaderBase.h"
#include "VideoCommon/XFMemory.h"

namespace SW::CTRGPU
{
namespace
{
using OpcodeDecoder::Primitive;

constexpr VertexTarget MakeTarget(float x_offset, float y_offset)
{
  return {x_offset, y_offset, EFB_TO_TARGET * 2.0f / TARGET_SIZE};
}

// ---- State ----

VertexConverter s_converter;
// The vertex format that the converter is set up for.
const VertexLoaderBase* s_loader = nullptr;

// DirectDraw::StateDirty bits that the state below doesn't reflect yet, and the rows of the game's
// matrices that the converter hasn't seen.
u32 s_dirty = DirectDraw::DIRTY_ALL;
u64 s_dirty_rows = ~u64(0);
bool s_area_dirty = true;
bool s_logged_bad_matrix = false;
DrawArea s_area;
bool s_is_expanded = false;        // lines or points
int s_combiner_alpha = OWN_ALPHA;  // GetCombinerAlpha() for s_program
DepthEffect s_depth;
const PixelProgram* s_program = nullptr;
VertexNeeds s_needs;

constexpr u32 NUM_GROUPS = std::popcount(u32(ALL_UNIFORMS));
constexpr u32 PLAIN_UNIFORMS = UNIFORMS_TRANSFORM | UNIFORMS_COORDS;
constexpr u32 SHADE_UNIFORMS = PLAIN_UNIFORMS | UNIFORMS_MATERIAL;
constexpr u32 SKIN_UNIFORMS = SHADE_UNIFORMS | UNIFORMS_SELECTORS;

using UniformRow = float[4];
struct UniformGroup
{
  u32 first;  // rows
  u32 count;
  // The rows of the game's matrices that CTRGPUSkin.v.pica has in the same registers.
  u64 matrix_rows;
};
constexpr std::array<UniformGroup, NUM_GROUPS> UNIFORM_GROUPS = [] {
  std::array<UniformGroup, NUM_GROUPS> groups{};
  const auto set = [&groups](u32 bit, size_t begin, size_t end) {
    UniformGroup& group = groups[std::countr_zero(bit)];
    group.first = u32(begin / sizeof(UniformRow));
    group.count = u32((end - begin) / sizeof(UniformRow));
    constexpr size_t VIEW = offsetof(VertexUniforms, view);
    if (begin >= VIEW && begin < offsetof(VertexUniforms, selectors))
      group.matrix_rows = ((u64(1) << group.count) - 1) << (begin - VIEW) / sizeof(UniformRow);
  };
  set(UNIFORMS_TRANSFORM, offsetof(VertexUniforms, transform), offsetof(VertexUniforms, coords));
  set(UNIFORMS_COORDS, offsetof(VertexUniforms, coords), offsetof(VertexUniforms, material));
  set(UNIFORMS_MATERIAL, offsetof(VertexUniforms, material), offsetof(VertexUniforms, view));
  set(UNIFORMS_VIEW, offsetof(VertexUniforms, view), offsetof(VertexUniforms, lights));
  set(UNIFORMS_VECTORS, offsetof(VertexUniforms, vectors), offsetof(VertexUniforms, selectors));
  set(UNIFORMS_SELECTORS, offsetof(VertexUniforms, selectors), sizeof(VertexUniforms));
  for (u32 i = 0; i < MAX_SHADER_LIGHTS; ++i)
  {
    const size_t begin = offsetof(VertexUniforms, lights) + i * sizeof(VertexUniforms::Light);
    set(UNIFORMS_FIRST_LIGHT << i, begin, begin + sizeof(VertexUniforms::Light));
  }
  return groups;
}();

// What the GPU has, or will have with the next draw. All as bits of UniformGroups.
VertexUniforms s_uniforms;
u32 s_known_uniforms = 0;
u32 s_changed_uniforms = 0;  // since the last draw
// Where the converter may have something else by now.
u32 s_unchecked_uniforms = ALL_UNIFORMS;
VertexShading s_shading;
bool s_shading_known = false;
bool s_shading_changed = false;
// The same for the rows of the game's matrices.
UniformRow s_matrix_rows[NUM_MATRIX_ROWS];
u64 s_known_matrix_rows = 0;
u64 s_changed_matrix_rows = 0;
u64 s_unchecked_matrix_rows = ~u64(0);

// The vertex shader does the lighting.
bool s_gpu_shades = false;

// ---- Vertices ----

// The vertices since s_base all have the same layout, and are numbered from there.
bool s_base_known = false;
u32 s_base = 0;
u32 s_num_vertices = 0;
u32 s_max_vertices = 0;
VertexLayout s_layout;
u32 s_stride = 0;
// Where the GPU has been told to look for vertex 0.
const u8* s_vertices = nullptr;

// Indices have 16 bits.
constexpr u32 MAX_INDEXED = 0x10000;

// The indices of the draws that wait for more with the same state.
u32 s_first_index = 0;
u32 s_num_indices = 0;

// ---- Commands ----

// Writes GPU commands without going through citro3d, which checks all of its state at each draw.
// EnsureFrame() has made sure that there is room.
class CommandWriter
{
public:
  CommandWriter() : m_pos(gpuCmdBuf + gpuCmdBufOffset) {}
  ~CommandWriter() { gpuCmdBufOffset = u32(m_pos - gpuCmdBuf); }
  CommandWriter(const CommandWriter&) = delete;
  CommandWriter& operator=(const CommandWriter&) = delete;

  void Write(u32 reg, u32 value, u32 mask = 0xF)
  {
    m_pos[0] = value;
    m_pos[1] = GPUCMD_HEADER(0, mask, reg);
    m_pos += 2;
  }

  // Vertex shader uniforms, starting with register `first`.
  void WriteUniforms(int first, const UniformRow* rows, u32 count)
  {
    Write(GPUREG_VSH_FLOATUNIFORM_CONFIG, 0x80000000u | u32(first));
    // One value, the header, then the others. The GPU takes w first.
    ctru_u32* out = m_pos;
    const u32 size = count * 4;
    out[1] = GPUCMD_HEADER(0, 0xF, GPUREG_VSH_FLOATUNIFORM_DATA) | ((size - 1) << 20);
    for (u32 row = 0; row < count; ++row)
    {
      for (u32 i = 0; i < 4; ++i)
      {
        const u32 n = row * 4 + i;
        std::memcpy(&out[n == 0 ? 0 : n + 1], &rows[row][3 - i], sizeof(float));
      }
    }
    // Commands are aligned to two words: an even number of values plus the header needs one more.
    out[size + 1] = 0;
    m_pos += size + 2;
  }

private:
  ctru_u32* m_pos;
};

// The same as C3D_DrawElements() does, once nothing else has changed.
void WriteDraw(const u16* indices, u32 count)
{
  CommandWriter writer;
  writer.Write(GPUREG_PRIMITIVE_CONFIG, GPU_GEOMETRY_PRIM, 2);
  writer.Write(GPUREG_RESTART_PRIMITIVE, 1);
  writer.Write(GPUREG_INDEXBUFFER_CONFIG,
               GetBufferOffset(indices) | (u32(C3D_UNSIGNED_SHORT) << 31));
  writer.Write(GPUREG_NUMVERTICES, count);
  writer.Write(GPUREG_VERTEX_OFFSET, 0);
  writer.Write(GPUREG_GEOSTAGE_CONFIG, 0x100, 2);
  writer.Write(GPUREG_GEOSTAGE_CONFIG2, 0x100, 2);
  writer.Write(GPUREG_START_DRAW_FUNC0, 0, 1);
  writer.Write(GPUREG_DRAWELEMENTS, 1);
  writer.Write(GPUREG_START_DRAW_FUNC0, 1, 1);
  writer.Write(GPUREG_GEOSTAGE_CONFIG, 0, 2);
  writer.Write(GPUREG_GEOSTAGE_CONFIG2, 0, 2);
  writer.Write(GPUREG_VTX_FUNC, 1);
  writer.Write(GPUREG_PRIMITIVE_CONFIG, 0, 8);
  writer.Write(GPUREG_PRIMITIVE_CONFIG, 0, 8);
}

int GetRegister(const UniformGroup& group)
{
  if (group.first == offsetof(VertexUniforms, selectors) / sizeof(UniformRow))
    return SELECTORS_REGISTER;
  return GetUniformsRegister() + int(group.first);
}

UniformRow* GetRows(VertexUniforms* uniforms, const UniformGroup& group)
{
  return reinterpret_cast<UniformRow*>(uniforms) + group.first;
}

const UniformRow* GetRows(const VertexUniforms& uniforms, const UniformGroup& group)
{
  return reinterpret_cast<const UniformRow*>(&uniforms) + group.first;
}

void WriteChangedUniforms()
{
  CommandWriter writer;
  for (; s_changed_uniforms != 0; s_changed_uniforms &= s_changed_uniforms - 1)
  {
    const UniformGroup& group = UNIFORM_GROUPS[std::countr_zero(s_changed_uniforms)];
    writer.WriteUniforms(GetRegister(group), GetRows(s_uniforms, group), group.count);
  }
  while (s_changed_matrix_rows != 0)
  {
    // All that follow each other at once.
    const u32 first = std::countr_zero(s_changed_matrix_rows);
    const u32 count = std::countr_one(s_changed_matrix_rows >> first);
    writer.WriteUniforms(MATRICES_REGISTER + int(first), &s_matrix_rows[first], count);
    s_changed_matrix_rows &= s_changed_matrix_rows + (u64(1) << first);
  }
  if (!s_shading_changed)
    return;
  s_shading_changed = false;
  // citro3d writes its own copy of the switches after it has bound a program.
  C3D_BoolUnifs[GPU_VERTEX_SHADER] = u16(s_shading.switches);
  writer.Write(GPUREG_VSH_BOOLUNIFORM, 0x7FFF0000 | s_shading.switches);
  // How often the loops run (less one), where they start and their step, in rows.
  constexpr u32 STEP = sizeof(VertexUniforms::Light) / sizeof(UniformRow);
  const u32 num_spot = s_shading.num_spot_lights;
  const u32 num_specular = s_shading.num_specular_lights;
  if (num_spot != 0)
    writer.Write(GPUREG_VSH_INTUNIFORM_I0, (num_spot - 1) | STEP << 16);
  if (num_specular != 0)
  {
    writer.Write(GPUREG_VSH_INTUNIFORM_I0 + 1,
                 (num_specular - 1) | (num_spot * STEP) << 8 | STEP << 16);
  }
}

// ---- Updates ----

// Has the vertex shader give each vertex the depth that the game's Z texture gives to pixels.
void ApplyDepthEffect(float (&transform)[4][4])
{
  float(&z)[4] = transform[2];
  const float(&w)[4] = transform[3];
  for (int i = 0; i < 4; ++i)
  {
    if (s_depth.kind == DepthEffect::Kind::Replace)
      z[i] = DepthToClip(s_depth.value) * w[i];
    else if (s_depth.kind == DepthEffect::Kind::Add)
      z[i] += (DepthToClip(s_depth.value) - DepthToClip(0)) * w[i];
  }
}

void SetUniforms(const VertexUniforms& next, const VertexShading& shading)
{
  u32 needed = PLAIN_UNIFORMS;
  if (s_layout.matrix_indices)
  {
    needed = SKIN_UNIFORMS;
  }
  else if (s_gpu_shades)
  {
    needed = SHADE_UNIFORMS;
    if (shading.switches & IS_LIT)
    {
      const u32 num_lights = shading.num_spot_lights + shading.num_specular_lights;
      needed |= UNIFORMS_VIEW | UNIFORMS_FIRST_LIGHT * ((1u << num_lights) - 1);
    }
    if (shading.switches & (7 * NORMALIZES))
      needed |= UNIFORMS_VECTORS;
  }
  u32 changed = needed & ~s_known_uniforms;
  for (u32 rest = needed & s_known_uniforms & s_unchecked_uniforms; rest != 0; rest &= rest - 1)
  {
    const u32 index = std::countr_zero(rest);
    const UniformGroup& group = UNIFORM_GROUPS[index];
    if (std::memcmp(GetRows(next, group), GetRows(s_uniforms, group),
                    group.count * sizeof(UniformRow)) != 0)
    {
      changed |= 1u << index;
    }
  }
  s_unchecked_uniforms &= ~needed;
  const bool shading_changed = s_gpu_shades && (!s_shading_known || !(shading == s_shading));
  if (changed == 0 && !shading_changed)
    return;

  FlushPendingDraws();
  s_known_uniforms |= changed;
  s_changed_uniforms |= changed;
  for (; changed != 0; changed &= changed - 1)
  {
    const UniformGroup& group = UNIFORM_GROUPS[std::countr_zero(changed)];
    std::memcpy(GetRows(&s_uniforms, group), GetRows(next, group),
                group.count * sizeof(UniformRow));
    s_known_matrix_rows &= ~group.matrix_rows;
    s_changed_matrix_rows &= ~group.matrix_rows;
  }
  if (shading_changed)
  {
    s_shading = shading;
    s_shading_known = s_shading_changed = true;
  }
}

// Has the GPU take over rows of the game's matrices, for CTRGPUSkin.v.pica. `rows` has a bit for
// each one that may be different from what the GPU has.
void SetMatrixRows(const float* matrices, u64 rows)
{
  // Larger numbers could end in something that isn't finite in the shader, and that can make the
  // GPU hang. Games leave all kinds of things in matrices that they don't use.
  constexpr u32 LIMIT = std::bit_cast<u32>(0x1p30f) << 1;
  u64 changed = 0;
  for (rows |= ~s_known_matrix_rows; rows != 0; rows &= rows - 1)
  {
    const u32 row = std::countr_zero(rows);
    std::array<u32, 4> next;
    std::memcpy(next.data(), &matrices[row * 4], sizeof(next));
    for (u32& bits : next)
    {
      if ((bits << 1) >= LIMIT)
        bits = 0;
    }
    if ((s_known_matrix_rows >> row & 1) != 0 &&
        std::memcmp(s_matrix_rows[row], next.data(), sizeof(next)) == 0)
    {
      continue;
    }
    if (changed == 0)
      FlushPendingDraws();
    std::memcpy(s_matrix_rows[row], next.data(), sizeof(next));
    changed |= u64(1) << row;
  }
  if (changed == 0)
    return;

  s_known_matrix_rows |= changed;
  s_changed_matrix_rows |= changed;
  // What the other shaders had there is gone.
  for (u32 i = 0; i < NUM_GROUPS; ++i)
  {
    if ((UNIFORM_GROUPS[i].matrix_rows & changed) == 0)
      continue;
    s_known_uniforms &= ~(1u << i);
    s_changed_uniforms &= ~(1u << i);
  }
}

// Starts numbering vertices at 0 again, with another layout if need be.
void StartVertices(const VertexLayout& layout)
{
  FlushPendingDraws();
  g_draw_memory.vertex_pos = (g_draw_memory.vertex_pos + 15) & ~15u;
  s_base = g_draw_memory.vertex_pos;
  s_base_known = true;
  s_num_vertices = 0;
  s_layout = layout;
  s_stride = layout.Stride();
  s_max_vertices = std::min(MAX_INDEXED, (g_draw_memory.vertex_size - s_base) / s_stride);
  s_vertices = g_draw_memory.vertices + s_base;
  UseDrawPipeline(layout, s_vertices);
}

// Draws with the state that the last PrepareDraw() has set. `vertices` is where vertex 0 is.
void DrawTriangles(const u8* vertices, const u16* indices, u32 count)
{
  if (s_changed_uniforms != 0 || s_changed_matrix_rows != 0 || s_shading_changed)
    WriteChangedUniforms();
  if (vertices != s_vertices)
  {
    // citro3d has to know, too: it may write all of its state again at any time.
    s_vertices = vertices;
    const u32 offset = GetBufferOffset(vertices);
    C3D_GetBufInfo()->buffers[0].offset = offset;
    if (!g_context_changed)
      CommandWriter().Write(GPUREG_ATTRIBBUFFER0_OFFSET, offset);
  }
  if (g_context_changed)
    C3D_DrawElements(GPU_TRIANGLES, int(count), C3D_UNSIGNED_SHORT, indices);
  else
    WriteDraw(indices, count);
  g_context_changed = false;
  FrameSkip::Count(FrameSkip::s_batches);
  FrameSkip::Count(FrameSkip::s_vertices, count);
}

// Says once per game that there is something odd in the matrix for positions.
void LogBadMatrix()
{
  if (std::exchange(s_logged_bad_matrix, true))
    return;
  const u32 index = std::min<u32>(xfmem.MatrixIndexA.PosNormalMtxIdx, 61);
  WARN_LOG_FMT(VIDEO,
               "Left out a draw that has no valid position: matrix {} is {:g}, projection {:g}",
               index, fmt::join(std::span(xfmem.posMatrices).subspan(index * 4, 12), " "),
               fmt::join(xfmem.projection.rawProjection, " "));
}

// Brings the GPU's state up to date for the next draw. Returns false if the draw wouldn't show.
bool UpdateState(Primitive primitive, bool can_make_room = true)
{
  using namespace DirectDraw;
  const FrameSkip::PhaseScope phase(FrameSkip::Phase::State);
  if (s_area_dirty)
  {
    s_area = GetDrawArea();
    s_area_dirty = false;
  }
  const bool expanded = primitive >= Primitive::GX_DRAW_LINES;
  if (!s_area.visible || (!expanded && bpmem.genMode.cull_mode == CullMode::All))
    return false;

  SetTarget(Target::Efb);
  SetScissor(s_area.scissor);
  if (s_dirty & (DIRTY_TEV | DIRTY_TEXTURES | DIRTY_BLEND))
  {
    const DepthEffect depth = GetDepthEffect();
    if (depth != s_depth)
    {
      s_dirty |= DIRTY_BLEND;
      s_unchecked_uniforms |= UNIFORMS_TRANSFORM;
    }
    s_depth = depth;
  }
  if ((s_dirty & DIRTY_BLEND) || expanded != s_is_expanded)
    SetFragmentOps(GetFragmentOps(!expanded, s_depth));
  if (s_dirty & DIRTY_BLEND)
  {
    const int alpha = GetCombinerAlpha();
    if (alpha != s_combiner_alpha)
      s_dirty |= DIRTY_TEV;
    s_combiner_alpha = alpha;
  }
  s_is_expanded = expanded;
  if (s_dirty & DIRTY_TEV)
  {
    s_program = &GetPixelProgram();
    SetCombiners(s_program->combiners);
  }
  if ((s_dirty & (DIRTY_TEV | DIRTY_TEXTURES)) && !SetProgramTextures(*s_program, &s_needs) &&
      can_make_room)
  {
    MakeRoomForTextures();
    return UpdateState(primitive, false);
  }
  s_converter.Update(s_dirty, s_dirty_rows, s_needs, MakeTarget(s_area.x_offset, s_area.y_offset),
                     primitive);
  s_unchecked_uniforms |= s_converter.TakeChangedUniforms();
  if (!s_converter.IsVisible()) [[unlikely]]
  {
    LogBadMatrix();
    return false;
  }
  if (!s_base_known || !(s_converter.GetLayout() == s_layout))
    StartVertices(s_converter.GetLayout());
  if (s_depth.kind == DepthEffect::Kind::None)
  {
    SetUniforms(s_converter.GetUniforms(), s_converter.GetShading());
  }
  else
  {
    VertexUniforms uniforms = s_converter.GetUniforms();
    ApplyDepthEffect(uniforms.transform);
    SetUniforms(uniforms, s_converter.GetShading());
  }
  if (s_layout.matrix_indices)
    SetMatrixRows(xfmem.posMatrices, std::exchange(s_unchecked_matrix_rows, 0));
  s_dirty = 0;
  s_dirty_rows = 0;
  return true;
}

// Collects what has changed since the last draw. Returns false if the draw wouldn't show.
bool PrepareDraw(Primitive primitive)
{
  EnsureFrame();
  if (DirectDraw::s_dirty != 0)
  {
    s_dirty |= DirectDraw::s_dirty;
    if (DirectDraw::s_dirty & (DirectDraw::DIRTY_SCISSOR | DirectDraw::DIRTY_VIEWPORT))
      s_area_dirty = true;
    DirectDraw::s_dirty = 0;
    const u64 rows = std::exchange(DirectDraw::s_changed_matrix_rows, 0);
    s_dirty_rows |= rows;
    s_unchecked_matrix_rows |= rows;
  }
  if (s_dirty == 0 && (primitive >= Primitive::GX_DRAW_LINES) == s_is_expanded)
    return true;
  return UpdateState(primitive);
}

// Returns how many vertices the GPU gets.
u32 Draw(Primitive primitive, u32 count, const u8* src)
{
  if (!PrepareDraw(primitive))
    return 0;

  u32 max_vertices = VertexConverter::MaxVertices(primitive, count);
  if (max_vertices > MAX_INDEXED)
  {
    // Lines and points take up to four vertices each.
    count = MAX_INDEXED / 4;
    max_vertices = VertexConverter::MaxVertices(primitive, count);
  }
  const u32 max_indices = VertexConverter::MaxIndices(primitive, count);
  if (s_num_vertices + max_vertices > MAX_INDEXED)
    StartVertices(s_layout);
  if (g_draw_memory.vertex_pos + max_vertices * s_stride > g_draw_memory.vertex_size ||
      g_draw_memory.index_pos + max_indices > g_draw_memory.index_size)
  {
    // Let the GPU draw what there is, and start over.
    MakeRoomForVertices();
    if (!PrepareDraw(primitive) ||
        g_draw_memory.vertex_pos + max_vertices * s_stride > g_draw_memory.vertex_size ||
        g_draw_memory.index_pos + max_indices > g_draw_memory.index_size)
    {
      ERROR_LOG_FMT(VIDEO, "Left out a draw with {} vertices", count);
      return 0;
    }
  }

  if (s_num_indices == 0)
    s_first_index = g_draw_memory.index_pos;
  const VertexConverter::Counts added =
      s_converter.Convert(primitive, count, src, g_draw_memory.vertices + g_draw_memory.vertex_pos,
                          g_draw_memory.indices + g_draw_memory.index_pos, s_num_vertices);
  g_draw_memory.vertex_pos += added.vertices * s_stride;
  g_draw_memory.index_pos += added.indices;
  s_num_vertices += added.vertices;
  s_num_indices += added.indices;
  return added.vertices;
}

// Draws as many as possible of the commands in the fast way, after PrepareDraw(), and returns the
// first one that needs Draw().
const u8* CopyDraws(const u8* command, const u8* end)
{
  VertexOutput output{
      .vertices = g_draw_memory.vertices + g_draw_memory.vertex_pos,
      .indices = g_draw_memory.indices + g_draw_memory.index_pos,
      .num_vertices = s_num_vertices,
      .max_vertices = s_max_vertices,
      .indices_end = g_draw_memory.indices + g_draw_memory.index_size,
  };
  command = s_converter.CopyDraws(command, end, &output);

  if (s_num_indices == 0)
    s_first_index = g_draw_memory.index_pos;
  g_draw_memory.vertex_pos = u32(output.vertices - g_draw_memory.vertices);
  g_draw_memory.index_pos = u32(output.indices - g_draw_memory.indices);
  s_num_vertices = output.num_vertices;
  s_num_indices = g_draw_memory.index_pos - s_first_index;
  return command;
}

// Draws a run that comes again and again, if the GPU has its vertices already. Otherwise, the
// result says what else to do with them.
KeptState DrawKept(const DirectDraw::Draws& draws)
{
  VertexConverter::CopySource source;
  if (!s_converter.GetCopySource(&source))
    return KeptState::Unknown;
  KeptVertices kept;
  const KeptState state = FindKept(draws.id, source, &kept);
  if (state != KeptState::Kept)
    return state;
  FlushPendingDraws();
  if (kept.num_indices != 0)
    DrawTriangles(kept.vertices, kept.indices, kept.num_indices);
  g_kept_part_size += kept.size;
  s_converter.SkipDraws(draws.end);
  FrameSkip::Count(FrameSkip::s_kept_draws, draws.num_draws);
  return state;
}

// The same as CopyDraws() for the whole run, but its vertices are to be kept or compared.
const u8* CopyRun(const DirectDraw::Draws& draws, KeptState state)
{
  const u32 first_vertex = s_num_vertices;
  const u32 first_index = g_draw_memory.index_pos;
  const u8* const vertices = g_draw_memory.vertices + g_draw_memory.vertex_pos;
  const u8* const command = CopyDraws(draws.begin, draws.end);
  if (command != draws.end)
  {
    if (state == KeptState::ToKeep)
      OnNotConverted();
    return command;
  }
  const ConvertedVertices converted{
      .vertices = vertices,
      .num_vertices = s_num_vertices - first_vertex,
      .stride = s_stride,
      .indices = g_draw_memory.indices + first_index,
      .num_indices = g_draw_memory.index_pos - first_index,
      .first_number = first_vertex,
  };
  if (state == KeptState::ToKeep)
    Keep(draws, s_converter, converted);
  else
    CompareKept(draws, converted);
  return command;
}

// Tells the FIFO about some of the data that the draws read from the game's arrays. A few bytes
// are enough to notice when the game changes them.
void ReportArrayReads(const DirectDraw::Draws& draws, u32 src_stride)
{
  auto& fifo = Core::System::GetInstance().GetFifo();
  if (!fifo.IsGameAhead())
    return;
  constexpr u32 STEP = 8;
  u32 number = 0;
  for (const u8* command = draws.begin; command != draws.end;
       command =
           DirectDraw::GetVertices(command) + DirectDraw::GetVertexCount(command) * src_stride)
  {
    if (number++ % STEP != 0)
      continue;
    if (const u8* const data = s_converter.FindArrayData(DirectDraw::GetVertices(command)))
      fifo.OnRamRead(data, 4, Fifo::LateReadCheck::Kind::Vertices);
  }
}

// Draws a command on its own, and describes it if there's to be a report.
void DrawCommand(const TVtxDesc& desc, const VAT& vat, const u8* command)
{
  const u32 count = DirectDraw::GetVertexCount(command);
  const u8* const src = DirectDraw::GetVertices(command);
  if (count == 0)
    return;
  const u32 num_vertices = Draw(DirectDraw::GetPrimitive(command), count, src);
  if (!g_is_reporting || !s_program) [[likely]]
    return;
  const u32 num_described = num_vertices != 0 ? count : 0;
  std::vector<u32> colors(num_described);
  s_converter.GetColors(src, num_described, colors.data());
  const auto positions = std::make_unique<float[][4]>(num_described);
  s_converter.GetClipPositions(src, num_described, positions.get());
  ReportDraw({.desc = desc,
              .vat = vat,
              .program = *s_program,
              .depth = s_depth,
              .num_vertices = num_vertices,
              .layout = s_layout,
              .shading = s_converter.GetShading(),
              .colors = colors,
              .positions = std::span(positions.get(), num_described)});
}

// The end of the memory that has the game's arrays: all of emulated RAM is in one block.
const u8* GetMemoryEnd()
{
  auto& memory = Core::System::GetInstance().GetMemory();
  if (const u8* const exram = memory.GetEXRAM())
    return exram + memory.GetExRamSize();
  if (const u8* const fake_vmem = memory.GetFakeVMEM())
    return fake_vmem + memory.GetFakeVMemSize();
  return memory.GetRAM() + memory.GetRamSize();
}

// ---- Test ----

// Each shape goes into a cell of its own, along the EFB's first rows.
constexpr u32 CELL_SIZE = 16;

struct TestShape
{
  const char* name;
  u32 cell;
  VertexLayout layout;
  GPU_TEVSRC source;  // where the pixels get their colour
  GPU_CULLMODE cull;
  float depth;
  float w;
  u8 color[4];
  u32 expected;  // in the EFB: red in the high byte, then green and blue
  // What the vertex shader is to do, if that is more than to pass everything on.
  void (*set_up)(VertexUniforms* uniforms, VertexShading* shading) = nullptr;
  float normal_z = 1;
};
// Models that bend have a matrix for each corner of the shape.
constexpr u8 CORNER_MATRICES[4] = {0, 3, 27, 57};
constexpr u8 NORMAL_MATRIX = 30;
constexpr u8 OTHER_NORMAL_MATRIX = 48;
constexpr u8 WRONG_MATRIX = 12;

constexpr u32 TEST_CLEAR_COLOR = 0x203040;
constexpr VertexLayout SHORT_LAYOUT{.position = PositionType::Short, .color = true};
constexpr VertexLayout FLOAT_LAYOUT{.position = PositionType::Float, .color = true};
constexpr VertexLayout SHORT_COORDS{
    .position = PositionType::Short, .color = true, .coords = {CoordType::Short}};
constexpr VertexLayout FLOAT_COORDS{
    .position = PositionType::Float, .color = true, .coords = {CoordType::Float, CoordType::Short}};

// For both vertex shaders.
constexpr TestShape PLAIN_SHAPES[] = {
    {"short positions",
     0,
     SHORT_LAYOUT,
     GPU_PRIMARY_COLOR,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {200, 100, 50, 255},
     0xC86432},
    // The same state with another matrix: this one doesn't go through citro3d.
    {"second matrix",
     1,
     SHORT_LAYOUT,
     GPU_PRIMARY_COLOR,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {200, 100, 50, 255},
     0xC86432},
    {"float positions",
     2,
     FLOAT_LAYOUT,
     GPU_PRIMARY_COLOR,
     GPU_CULL_NONE,
     0.5f,
     2.0f,
     {10, 220, 130, 255},
     0x0ADC82},
    {"short coordinates",
     3,
     SHORT_COORDS,
     GPU_TEXTURE0,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {255, 255, 255, 255},
     0x4080C0},
    {"float coordinates",
     4,
     FLOAT_COORDS,
     GPU_TEXTURE0,
     GPU_CULL_NONE,
     0.5f,
     4.0f,
     {255, 255, 255, 255},
     0x4080C0},
    {"second texture",
     5,
     FLOAT_COORDS,
     GPU_TEXTURE1,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {255, 255, 255, 255},
     0x4080C0},
    // They go clockwise on the screen.
    {"front side",
     6,
     SHORT_LAYOUT,
     GPU_PRIMARY_COLOR,
     GPU_CULL_FRONT_CCW,
     0.5f,
     1.0f,
     {30, 60, 90, 255},
     0x1E3C5A},
    {"back side",
     7,
     SHORT_LAYOUT,
     GPU_PRIMARY_COLOR,
     GPU_CULL_BACK_CCW,
     0.5f,
     1.0f,
     {30, 60, 90, 255},
     TEST_CLEAR_COLOR},
    {"near",
     8,
     SHORT_LAYOUT,
     GPU_PRIMARY_COLOR,
     GPU_CULL_NONE,
     0.25f,
     1.0f,
     {90, 60, 30, 255},
     0x5A3C1E},
    {"far behind near",
     8,
     SHORT_LAYOUT,
     GPU_PRIMARY_COLOR,
     GPU_CULL_NONE,
     0.75f,
     1.0f,
     {255, 0, 0, 255},
     0x5A3C1E},
    {"nearest",
     9,
     FLOAT_LAYOUT,
     GPU_PRIMARY_COLOR,
     GPU_CULL_NONE,
     0.0f,
     1.0f,
     {80, 160, 240, 255},
     0x50A0F0},
    {"farthest",
     10,
     FLOAT_LAYOUT,
     GPU_PRIMARY_COLOR,
     GPU_CULL_NONE,
     1.0f,
     1.0f,
     {240, 160, 80, 255},
     0xF0A050},
};

// A light above the middle of a shape, 10 away from all of its corners. A normal towards it gives
// 3/8 of its colour.
VertexUniforms::Light MakeTestLight(float red, float green, float blue)
{
  return {.position = {5.0f, 5.0f, 7.0710678f},
          .diffuse_factor = 1.4142136f,
          .axis = {0.0f, 0.0f, 1.0f},
          .diffuse_constant = 0.0f,
          .cos_attenuation = {0.25f, 0.35355339f, 0.5f},
          .diffuse_minimum = 0.0f,
          .distance_attenuation = {0.5f, 0.1f, 0.005f},
          .unused = 0.0f,
          .color = {red, green, blue, 0.0f}};
}

// The same for a shiny material. If the normal points away from it, that gives 1/4 of its colour.
VertexUniforms::Light MakeTestHighlight(float red, float green, float blue)
{
  return {.position = {5.0f, 5.0f, 7.0710678f},
          .diffuse_factor = 0.0f,
          .axis = {0.0f, 0.0f, 0.5f},
          .diffuse_constant = 1.0f,
          .cos_attenuation = {0.25f, 0.5f, 1.0f},
          .diffuse_minimum = 1.0f,
          .distance_attenuation = {1.0f, 1.0f, 2.0f},
          .unused = 0.0f,
          .color = {red, green, blue, 0.0f}};
}

void SetTestLights(VertexUniforms* uniforms, VertexShading* shading,
                   std::span<const VertexUniforms::Light> lights,
                   std::span<const VertexUniforms::Light> highlights)
{
  shading->switches = IS_LIT;
  if (!lights.empty())
    shading->switches |= HAS_SPOT_LIGHTS;
  if (!highlights.empty())
    shading->switches |= HAS_SPECULAR_LIGHTS;
  shading->num_spot_lights = u32(lights.size());
  shading->num_specular_lights = u32(highlights.size());
  std::ranges::copy(highlights, std::ranges::copy(lights, uniforms->lights).out);
  uniforms->ambient[1][3] = 1.0f;
  for (int i = 0; i < 3; ++i)
    uniforms->view[i][i] = uniforms->normals[i][i] = 1.0f;
}

constexpr VertexLayout NO_COLOR{.position = PositionType::Short};
constexpr VertexLayout BYTE_NORMALS{
    .position = PositionType::Short, .color = true, .normal = NormalType::Byte};
constexpr VertexLayout SHORT_NORMALS{.position = PositionType::Float, .normal = NormalType::Short};
constexpr VertexLayout FLOAT_NORMALS{.position = PositionType::Short,
                                     .color = true,
                                     .normal = NormalType::Float,
                                     .coords = {CoordType::Short}};
constexpr VertexLayout THIRD_COORDS{
    .position = PositionType::Float,
    .color = true,
    .normal = NormalType::Byte,
    .coords = {CoordType::None, CoordType::Float, CoordType::Short}};
constexpr VertexLayout BYTE_COORDS{
    .position = PositionType::Short, .color = true, .coords = {CoordType::Bytes}};

// What makes u and v out of a vertex' four numbers, and what is added to them. The numbers below
// are such that a shape gets another colour if one of them is missing or in another one's place.
void SetTestCoords(VertexUniforms* uniforms, int unit, const std::array<float, 4>& u,
                   const std::array<float, 4>& v, const std::array<float, 2>& offsets)
{
  std::ranges::copy(u, uniforms->coords[unit][0]);
  std::ranges::copy(v, uniforms->coords[unit][1]);
  std::ranges::copy(offsets, uniforms->offsets[unit]);
}

// For those that DrawTestShape() writes as bytes.
void SetTestByteCoords(VertexUniforms* uniforms)
{
  SetTestCoords(uniforms, 0, {-2.3f / 128, -2.3f / 128, 0, 0}, {0, 0, 1.0f / 128, 1.0f / 128},
                {0.7f, 1.2f});
}

// For (30.15, 0, 40.2), after it has been made (0.6, 0, 0.8).
void SetTestNormalizedCoords(VertexUniforms* uniforms, int unit)
{
  SetTestCoords(uniforms, unit, {1, 0, 0, 0}, {0, 0, 0.25f, 0}, {0.2f, 0.5f});
}

// For CTRGPUShade.v.pica.
constexpr TestShape SHADE_SHAPES[] = {
    {"material",
     0,
     NO_COLOR,
     GPU_PRIMARY_COLOR,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {},
     0xC86432,
     [](VertexUniforms* uniforms, VertexShading*) {
       constexpr float COLOR[4] = {200 / 255.0f, 100 / 255.0f, 50 / 255.0f, 1.0f};
       std::ranges::copy(COLOR, uniforms->material[1]);
     }},
    {"ambient light",
     1,
     BYTE_NORMALS,
     GPU_PRIMARY_COLOR,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {200, 100, 60, 255},
     0x643214,
     [](VertexUniforms* uniforms, VertexShading* shading) {
       SetTestLights(uniforms, shading, {}, {});
       uniforms->ambient[1][0] = 0.5f;
       uniforms->ambient[1][1] = 0.25f;
       uniforms->ambient[0][1] = 0.25f / 100;
       uniforms->ambient[0][2] = 1.0f / 180;
     }},
    {"light",
     2,
     BYTE_NORMALS,
     GPU_PRIMARY_COLOR,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {255, 255, 255, 255},
     0x603018,
     [](VertexUniforms* uniforms, VertexShading* shading) {
       const VertexUniforms::Light lights[] = {MakeTestLight(1.0f, 0.5f, 0.25f)};
       SetTestLights(uniforms, shading, lights, {});
     }},
    {"light from behind",
     3,
     BYTE_NORMALS,
     GPU_PRIMARY_COLOR,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {255, 255, 255, 255},
     0x334C66,
     [](VertexUniforms* uniforms, VertexShading* shading) {
       const VertexUniforms::Light lights[] = {MakeTestLight(1.0f, 0.5f, 0.25f)};
       SetTestLights(uniforms, shading, lights, {});
       constexpr float AMBIENT[4] = {0.2f, 0.3f, 0.4f, 1.0f};
       std::ranges::copy(AMBIENT, uniforms->ambient[1]);
     },
     -1},
    {"two lights",
     4,
     SHORT_NORMALS,
     GPU_PRIMARY_COLOR,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {},
     0x8F6048,
     [](VertexUniforms* uniforms, VertexShading* shading) {
       const VertexUniforms::Light lights[] = {MakeTestLight(1.0f, 0.5f, 0.25f),
                                               MakeTestLight(0.5f, 0.5f, 0.5f)};
       SetTestLights(uniforms, shading, lights, {});
       std::ranges::fill(uniforms->material[1], 1.0f);
     }},
    {"eight lights",
     5,
     FLOAT_NORMALS,
     GPU_PRIMARY_COLOR,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {255, 255, 255, 255},
     0xBF6030,
     [](VertexUniforms* uniforms, VertexShading* shading) {
       std::array<VertexUniforms::Light, MAX_SHADER_LIGHTS> lights;
       lights.fill(MakeTestLight(0.25f, 0.125f, 0.0625f));
       SetTestLights(uniforms, shading, lights, {});
     }},
    {"highlight",
     6,
     FLOAT_NORMALS,
     GPU_PRIMARY_COLOR,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {255, 255, 255, 255},
     0x603018,
     [](VertexUniforms* uniforms, VertexShading* shading) {
       const VertexUniforms::Light highlights[] = {MakeTestHighlight(1.0f, 0.5f, 0.25f)};
       SetTestLights(uniforms, shading, {}, highlights);
     }},
    {"highlight from behind",
     7,
     SHORT_NORMALS,
     GPU_PRIMARY_COLOR,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {},
     0x402010,
     [](VertexUniforms* uniforms, VertexShading* shading) {
       const VertexUniforms::Light highlights[] = {MakeTestHighlight(1.0f, 0.5f, 0.25f)};
       SetTestLights(uniforms, shading, {}, highlights);
       std::ranges::fill(uniforms->material[1], 1.0f);
     },
     -1},
    // More light than there can be in red.
    {"lights and highlights",
     8,
     FLOAT_NORMALS,
     GPU_PRIMARY_COLOR,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {200, 255, 255, 255},
     0xC8BF60,
     [](VertexUniforms* uniforms, VertexShading* shading) {
       const VertexUniforms::Light lights[] = {MakeTestLight(1.0f, 0.5f, 0.0f),
                                               MakeTestLight(1.0f, 0.5f, 0.0f),
                                               MakeTestLight(1.0f, 0.5f, 0.0f)};
       const VertexUniforms::Light highlights[] = {MakeTestHighlight(1.0f, 0.25f, 0.5f),
                                                   MakeTestHighlight(1.0f, 0.25f, 0.5f)};
       SetTestLights(uniforms, shading, lights, highlights);
     }},
    // These have the wrong colour if the shader takes the vertex' own coordinates.
    {"position as coordinates",
     9,
     FLOAT_COORDS,
     GPU_TEXTURE0,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {255, 255, 255, 255},
     0x4080C0,
     [](VertexUniforms* uniforms, VertexShading* shading) {
       shading->switches = USES_POSITION;
       for (int row = 0; row < 2; ++row)
       {
         uniforms->coords[0][row][row] = 0.025f;
         uniforms->coords[0][row][3] = 0.6f;
       }
     }},
    {"normal as coordinates",
     10,
     THIRD_COORDS,
     GPU_TEXTURE1,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {255, 255, 255, 255},
     0x4080C0,
     [](VertexUniforms* uniforms, VertexShading* shading) {
       shading->switches = USES_NORMAL << 1;
       for (int row = 0; row < 2; ++row)
       {
         uniforms->coords[1][row][row] = 0.0f;
         uniforms->coords[1][row][2] = 0.01f;
       }
     }},
    {"divided coordinates",
     11,
     THIRD_COORDS,
     GPU_TEXTURE2,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {255, 255, 255, 255},
     0x4080C0,
     [](VertexUniforms* uniforms, VertexShading* shading) {
       shading->switches = DIVIDES << 2;
       for (int row = 0; row < 2; ++row)
         uniforms->coords[2][row][row] *= 1.5f;
       uniforms->divisors[2][3] = 1.5f;
     }},
    {"normalized vector",
     12,
     THIRD_COORDS,
     GPU_TEXTURE1,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {255, 255, 255, 255},
     0x4080C0,
     [](VertexUniforms* uniforms, VertexShading* shading) {
       shading->switches = (USES_NORMAL | NORMALIZES) << 1;
       uniforms->vectors[1][0][2] = 0.402f;
       uniforms->vectors[1][2][3] = 40.2f;
       SetTestNormalizedCoords(uniforms, 1);
     }},
    {"coordinates in bytes",
     13,
     BYTE_COORDS,
     GPU_TEXTURE0,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {255, 255, 255, 255},
     0x4080C0,
     [](VertexUniforms* uniforms, VertexShading*) { SetTestByteCoords(uniforms); }},
};

// For CTRGPUSkin.v.pica.
constexpr TestShape SKIN_SHAPES[] = {
    {"own matrices",
     0,
     {.position = PositionType::Short, .matrix_indices = true, .color = true},
     GPU_PRIMARY_COLOR,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {200, 100, 50, 255},
     0xC86432},
    {"own matrices for float positions",
     1,
     {.position = PositionType::Float, .matrix_indices = true},
     GPU_PRIMARY_COLOR,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {},
     0x643219,
     [](VertexUniforms* uniforms, VertexShading*) {
       constexpr float COLOR[4] = {100 / 255.0f, 50 / 255.0f, 25 / 255.0f, 1.0f};
       std::ranges::copy(COLOR, uniforms->material[1]);
     }},
    {"coordinates in bytes with own matrices",
     2,
     {.position = PositionType::Short, .matrix_indices = true, .coords = {CoordType::Bytes}},
     GPU_TEXTURE0,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {},
     0x4080C0,
     [](VertexUniforms* uniforms, VertexShading*) { SetTestByteCoords(uniforms); }},
    // The third of the vertex' four indices is for its normal.
    {"normal with an own matrix",
     3,
     {.position = PositionType::Short, .matrix_indices = true, .normal = NormalType::Short},
     GPU_TEXTURE1,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {},
     0x4080C0,
     [](VertexUniforms* uniforms, VertexShading* shading) {
       shading->switches = USES_NORMAL << 1;
       uniforms->selectors[1][2] = 1.0f;
       uniforms->selectors[1][3] = 0.0f;
       SetTestCoords(uniforms, 1, {-1, 0, 0.5f, 0}, {0.5f, -1, 0.5f, 0}, {0.2f, 0.75f});
     }},
    // Here, it's the same matrix for all of them.
    {"normalized normal",
     4,
     {.position = PositionType::Float,
      .matrix_indices = true,
      .color = true,
      .normal = NormalType::Byte,
      .coords = {CoordType::None, CoordType::Short}},
     GPU_TEXTURE2,
     GPU_CULL_NONE,
     0.5f,
     1.0f,
     {255, 255, 255, 255},
     0x4080C0,
     [](VertexUniforms* uniforms, VertexShading* shading) {
       shading->switches = (USES_NORMAL | NORMALIZES) << 2;
       uniforms->selectors[2][3] = OTHER_NORMAL_MATRIX;
       SetTestNormalizedCoords(uniforms, 2);
     }},
};

// What SKIN_SHAPES have in the place of the game's matrices.
std::array<float, NUM_MATRIX_ROWS * 4> MakeTestMatrices()
{
  std::array<float, NUM_MATRIX_ROWS * 4> matrices{};
  const auto set = [&matrices](u32 matrix, const std::array<float, 12>& rows) {
    std::ranges::copy(rows, matrices.begin() + matrix * 4);
  };
  // DrawTestShape() has all four corners at (40, 40) and has the shader multiply that by a quarter.
  // z becomes 1.
  set(CORNER_MATRICES[0], {1, 0, 0, -10, 0, 1, 0, -10, 0, 0, 1, 1});
  set(CORNER_MATRICES[1], {1, 0, 0, 0, 0, 1, 0, -10, 0, 0, 1, 1});
  set(CORNER_MATRICES[2], {0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 1, 1});
  set(CORNER_MATRICES[3], {0, 1, 0, -10, 1, 0, 0, 0, 0, 0, 1, 1});
  // The normal is (0, 0, 75). This makes (0.1, 0.4, 1) of it,
  set(NORMAL_MATRIX, {0, 0, 0.004f, -0.2f, 0, 0, 0.008f, -0.2f, 0, 0, 0.004f, 0.7f});
  // this (30.15, 0, 40.2),
  set(OTHER_NORMAL_MATRIX, {0, 0, 0.402f, 0, 0, 0, 0, 0, 0, 0, 0, 40.2f});
  // and this something with which no shape gets the right colour.
  set(WRONG_MATRIX, {0, 0, 0, 0.1f, 0, 0, 0, 0.1f, 0, 0, 0, 1});
  return matrices;
}

// Sets everything for a shape but its vertices.
void PrepareTestShape(const TestShape& shape, const float* matrices)
{
  FragmentOps ops;
  ops.depth_test = true;
  ops.depth_func = GPU_GREATER;
  ops.write_mask = GPU_WRITE_ALL;
  ops.cull = shape.cull;
  SetFragmentOps(ops);
  SetCombiners(MakeSimpleCombiners(shape.source, 0xFFFFFFFF));
  if (!s_base_known || !(shape.layout == s_layout))
    StartVertices(shape.layout);

  // Positions go from 0 to 10, texture coordinates from 40 to 60 of 64.
  constexpr float TO_CLIP = 2.0f / TARGET_SIZE;
  constexpr float SCALE = CELL_SIZE / 10.0f * TO_CLIP;
  VertexUniforms uniforms{};
  auto& m = uniforms.transform;
  m[0][0] = SCALE * shape.w;
  m[0][3] = (shape.cell * CELL_SIZE * TO_CLIP - 1.0f) * shape.w;
  m[1][1] = -SCALE * shape.w;
  m[1][3] = shape.w;
  m[2][3] = DepthToClip(shape.depth) * shape.w;
  m[3][3] = shape.w;
  for (auto& matrix : uniforms.coords)
    matrix[0][0] = matrix[1][1] = 1.0f / 64;
  std::ranges::fill(uniforms.material[0], 1.0f / 255);
  if (shape.layout.matrix_indices)
  {
    // The place of the cell comes from the matrices' z.
    std::swap(m[0][2], m[0][3]);
    for (auto& selector : uniforms.selectors)
      selector[3] = WRONG_MATRIX;
    uniforms.scales[0] = 0.25f;
    uniforms.scales[1] = 1.0f;
  }
  VertexShading shading;
  if (shape.set_up)
    shape.set_up(&uniforms, &shading);
  s_unchecked_uniforms = ALL_UNIFORMS;
  SetUniforms(uniforms, shading);
  if (shape.layout.matrix_indices)
    SetMatrixRows(matrices, 0);
  FlushPendingDraws();
}

void DrawTestShape(const TestShape& shape, const float* matrices)
{
  PrepareTestShape(shape, matrices);

  constexpr int CORNERS[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
  u8* out = g_draw_memory.vertices + g_draw_memory.vertex_pos;
  const auto write = [&out](const auto& values) {
    std::memcpy(out, &values, sizeof(values));
    out += sizeof(values);
  };
  const int normal = int(75 * shape.normal_z);
  for (u32 i = 0; i < 4; ++i)
  {
    const auto& corner = CORNERS[i];
    const bool matrix_indices = shape.layout.matrix_indices;
    const int x = matrix_indices ? 40 : corner[0] * 10;
    const int y = matrix_indices ? 40 : corner[1] * 10;
    if (shape.layout.position == PositionType::Short)
      write(std::array<s16, 4>{s16(x), s16(y), 0, 1});
    else
      write(std::array<float, 3>{float(x), float(y), 0.0f});
    if (matrix_indices)
      write(std::array<u8, 4>{CORNER_MATRICES[i], WRONG_MATRIX, NORMAL_MATRIX, 1});
    if (shape.layout.color)
      write(shape.color);
    if (shape.layout.normal == NormalType::Byte)
      write(std::array<s8, 4>{0, 0, s8(normal), 0});
    else if (shape.layout.normal == NormalType::Short)
      write(std::array<s16, 4>{0, 0, s16(normal), 0});
    else if (shape.layout.normal == NormalType::Float)
      write(std::array<float, 3>{0, 0, float(normal)});
    for (const CoordType coord : shape.layout.coords)
    {
      const int u = 40 + corner[0] * 20, v = 40 + corner[1] * 20;
      if (coord == CoordType::Short)
        write(std::array<s16, 2>{s16(u), s16(v)});
      else if (coord == CoordType::Bytes)
        write(std::array<u8, 4>{u8(u - 20), 20, u8(v - 20), 20});
      else if (coord == CoordType::Float)
        write(std::array<float, 2>{float(u), float(v)});
    }
  }
  s_first_index = g_draw_memory.index_pos;
  for (const u32 index : {0u, 1u, 2u, 0u, 2u, 3u})
    g_draw_memory.indices[g_draw_memory.index_pos++] = u16(s_num_vertices + index);
  g_draw_memory.vertex_pos += 4 * s_stride;
  s_num_vertices += 4;
  s_num_indices = 6;
}

bool AreShapesRight(const C3D_Tex& texture, std::span<const TestShape> shapes)
{
  const u32 num_cells = std::ranges::max(shapes, {}, &TestShape::cell).cell + 1;
  ReserveQuads(1);
  SetTarget(Target::Efb);
  SetScissor(nullptr);
  FragmentOps clear;
  clear.depth_test = true;
  clear.write_mask = GPU_WRITE_ALL;
  SetFragmentOps(clear);
  for (int unit = 0; unit < NUM_UNITS; ++unit)
    SetTexture(unit, texture);
  SetCombiners(MakeSimpleCombiners(GPU_CONSTANT, 0xFF403020));
  const float right = num_cells * CELL_SIZE * 2.0f / TARGET_SIZE - 1.0f;
  constexpr float BOTTOM = 1.0f - CELL_SIZE * 2.0f / TARGET_SIZE;
  // Farther than anything else.
  DrawQuad(-1.0f, 1.0f, right, BOTTOM, 0.0f, 0, 0, 0, 0);
  const auto matrices = MakeTestMatrices();
  for (const TestShape& shape : shapes)
    DrawTestShape(shape, matrices.data());
  SyncGpu();

  bool ok = true;
  const ctru_u32* const pixels = static_cast<const ctru_u32*>(GetEfbTexture().data);
  const u32 width = GetTargetWidth();
  GSPGPU_InvalidateDataCache(pixels, CELL_SIZE * width * sizeof(u32));
  for (const TestShape& shape : shapes)
  {
    const u32 x = (shape.cell * CELL_SIZE + CELL_SIZE / 2) * g_columns_per_position;
    const u32 pixel = pixels[TiledIndex(x, CELL_SIZE / 2, width)] >> 8;
    bool same = true;
    for (int shift = 0; shift < 24; shift += 8)
      same &= std::abs(int((pixel >> shift) & 0xFF) - int((shape.expected >> shift) & 0xFF)) <= 2;
    if (same)
      continue;
    ERROR_LOG_FMT(VIDEO, "3DS GPU test \"{}\": {:06x} instead of {:06x}", shape.name, pixel,
                  shape.expected);
    ok = false;
  }
  return ok;
}

bool RunTest(DrawProgram program)
{
  // One quarter of the texture, where u and v are above a half, has the colour that the shapes with
  // a texture should get.
  C3D_Tex texture;
  if (!C3D_TexInit(&texture, 8, 8, GPU_RGBA8))
    return false;
  C3D_TexSetFilter(&texture, GPU_NEAREST, GPU_NEAREST);
  C3D_TexSetWrap(&texture, GPU_REPEAT, GPU_REPEAT);
  for (u32 y = 0; y < 8; ++y)
  {
    for (u32 x = 0; x < 8; ++x)
    {
      // v goes up while the rows in memory go down.
      const bool inside = x >= 4 && y < 4;
      static_cast<ctru_u32*>(texture.data)[TiledIndex(x, y, 8)] = inside ? 0x4080C0FF : 0xFF0000FF;
    }
  }
  FlushMemory(texture.data, texture.size);

  SetDrawProgram(program);
  s_gpu_shades = program != DrawProgram::Plain;
  bool ok = true;
  if (program == DrawProgram::Skin)
  {
    ok &= AreShapesRight(texture, SKIN_SHAPES);
  }
  else
  {
    ok &= AreShapesRight(texture, PLAIN_SHAPES);
    if (program == DrawProgram::Shade)
      ok &= AreShapesRight(texture, SHADE_SHAPES);
  }
  RetireTexture(texture);
  ForgetTextures();
  ForgetDrawState();
  return ok;
}

// ---- How the GPU reads vertices ----

// The lowest byte of GPUREG_POST_VERTEX_CACHE_NUM decides how it does that. It isn't documented.
// The GPU starts with 4, and with 16 it reads vertices in main memory faster, which is known from
// Cemu3DS's tests on a New 3DS. So this tries it, and only uses it if that's true here, too.
enum class VertexReading : u8
{
  Normal = 4,
  Fast = 16,
};

void WriteVertexReading(VertexReading reading)
{
  CommandWriter().Write(GPUREG_POST_VERTEX_CACHE_NUM, u32(reading), 1);
}

// A grid of points, each with a colour of its own. In one of them, neighbours follow each other in
// memory, like in most models, and in the other one they are far apart.
constexpr u32 GRID_SIZE = 48;
constexpr u32 NUM_GRID_POINTS = GRID_SIZE * GRID_SIZE;
constexpr u32 NUM_GRID_INDICES = (GRID_SIZE - 1) * (GRID_SIZE - 1) * 6;
constexpr u32 GRID_STEPS[] = {1, 1009};  // Nothing that NUM_GRID_POINTS can be divided by.
constexpr u32 GRID_ROUNDS = 4;

void DrawTestGrid(u32 step)
{
  constexpr TestShape SHAPE{.name = "grid",
                            .cell = 0,
                            .layout = SHORT_LAYOUT,
                            .source = GPU_PRIMARY_COLOR,
                            .cull = GPU_CULL_NONE,
                            .depth = 0.5f,
                            .w = 1.0f,
                            .set_up = [](VertexUniforms* uniforms, VertexShading*) {
                              // The whole grid is as large as two cells.
                              for (int row = 0; row < 2; ++row)
                                uniforms->transform[row][row] *= 20.0f / (GRID_SIZE - 1);
                            }};
  PrepareTestShape(SHAPE, nullptr);

  struct Point
  {
    s16 position[4];
    u8 color[4];
  };
  Point* const points = reinterpret_cast<Point*>(g_draw_memory.vertices + g_draw_memory.vertex_pos);
  ASSERT(s_stride == sizeof(Point));
  const auto place = [step](u32 x, u32 y) { return (y * GRID_SIZE + x) * step % NUM_GRID_POINTS; };
  for (u32 y = 0; y < GRID_SIZE; ++y)
  {
    for (u32 x = 0; x < GRID_SIZE; ++x)
      points[place(x, y)] = {{s16(x), s16(y), 0, 1}, {u8(x * 5), u8(y * 5), u8(x * y), 255}};
  }
  g_draw_memory.vertex_pos += NUM_GRID_POINTS * sizeof(Point);
  const u32 first_index = g_draw_memory.index_pos;
  const u32 first_point = s_num_vertices;
  for (u32 y = 0; y + 1 < GRID_SIZE; ++y)
  {
    for (u32 x = 0; x + 1 < GRID_SIZE; ++x)
    {
      const u32 corners[] = {place(x, y), place(x + 1, y), place(x + 1, y + 1), place(x, y + 1)};
      for (const u32 corner : {0, 1, 2, 0, 2, 3})
        g_draw_memory.indices[g_draw_memory.index_pos++] = u16(first_point + corners[corner]);
    }
  }
  s_num_vertices += NUM_GRID_POINTS;
  for (u32 round = 0; round < GRID_ROUNDS; ++round)
  {
    DrawTriangles(g_draw_memory.vertices + s_base, g_draw_memory.indices + first_index,
                  NUM_GRID_INDICES);
  }
}

struct ReadingResult
{
  u64 ticks = std::numeric_limits<u64>::max();
  std::array<u32, std::size(GRID_STEPS)> pictures{};  // checksums
};

// How long the grids take. Interrupts only make it longer, so the shortest time counts.
ReadingResult MeasureVertexReading(VertexReading reading)
{
  ReadingResult result;
  constexpr int TURNS = 3;
  for (int turn = 0; turn < TURNS; ++turn)
  {
    u64 ticks = 0;
    for (size_t i = 0; i < std::size(GRID_STEPS); ++i)
    {
      // The GPU must have nothing else to do when this changes.
      SyncGpu();
      WriteVertexReading(reading);
      ReserveQuads(1);
      SetTarget(Target::Efb);
      SetScissor(nullptr);
      DrawTestGrid(GRID_STEPS[i]);
      const u64 start = svcGetSystemTick();
      SyncGpu();
      ticks += svcGetSystemTick() - start;

      const u32 size = 2 * CELL_SIZE * GetTargetWidth() * sizeof(u32);
      const void* const pixels = GetEfbTexture().data;
      GSPGPU_InvalidateDataCache(pixels, size);
      const u32 picture = HashMemory(static_cast<const u8*>(pixels), size);
      if (turn == 0)
        result.pictures[i] = picture;
      else if (picture != result.pictures[i])
        return {};  // It isn't even the same each time.
    }
    result.ticks = std::min(result.ticks, ticks);
  }
  return result;
}

// Returns whether the faster way draws the same and is worth it.
bool IsFastReadingBetter(DrawProgram program)
{
  const ReadingResult normal = MeasureVertexReading(VertexReading::Normal);
  const u32 resets = g_num_gpu_resets;
  const ReadingResult fast = MeasureVertexReading(VertexReading::Fast);
  const bool is_right =
      fast.pictures == normal.pictures && RunTest(program) && resets == g_num_gpu_resets;
  // A little less could be chance.
  const bool is_better = is_right && fast.ticks < normal.ticks / 100 * 97;
  const auto to_us = [](u64 ticks) { return ticks * 1'000'000 / SYSCLOCK_ARM11; };
  NOTICE_LOG_FMT(VIDEO,
                 "Reading vertices: {} us in the usual way, {} us in the faster way{}. It uses the "
                 "{} one",
                 to_us(normal.ticks), to_us(fast.ticks), is_right ? "" : ", which draws mistakes",
                 is_better ? "faster" : "usual");
  return is_better;
}

// This file is there while a test runs. If the GPU hangs, so does the program, and it stays.
std::string GetReadingTestFile()
{
  return File::GetUserPath(D_CONFIG_IDX) + "Dolphin3DS.gpu-reading";
}

std::string GetTestFile(DrawProgram program)
{
  static constexpr const char* NAMES[] = {"Dolphin3DS.gpu-test", "Dolphin3DS.gpu-lights",
                                          "Dolphin3DS.gpu-models"};
  return File::GetUserPath(D_CONFIG_IDX) + NAMES[int(program)];
}

bool TestProgram(DrawProgram program, std::string_view purpose)
{
  const std::string test_file = GetTestFile(program);
  if (File::Exists(test_file))
  {
    ERROR_LOG_FMT(VIDEO, "The 3DS GPU test for {} didn't finish last time: the CPU does that",
                  purpose);
    return false;
  }
  File::CreateEmptyFile(test_file);
  // The first picture is incomplete if the HOME Menu opens at that moment.
  const bool ok = RunTest(program) || RunTest(program);
  File::Delete(test_file);
  if (ok)
    NOTICE_LOG_FMT(VIDEO, "3DS GPU test passed: {} on the GPU", purpose);
  else
    ERROR_LOG_FMT(VIDEO, "The 3DS GPU test for {} failed: the CPU does that", purpose);
  return ok;
}
}  // namespace

void UseUsualVertexReading()
{
  WriteVertexReading(VertexReading::Normal);
}

void ChooseVertexReading(DrawProgram program)
{
  // What the GPU has been told stays until the app ends.
  static bool s_was_tried = false;
  const bool is_allowed = Config::Get(Config::GFX_SW_GPU_FAST_READING);
  if (std::exchange(s_was_tried, is_allowed) == is_allowed)
    return;
  const std::string test_file = GetReadingTestFile();
  bool is_better = false;
  if (is_allowed && File::Exists(test_file))
  {
    ERROR_LOG_FMT(VIDEO, "The test of the faster way to read vertices didn't finish last time");
  }
  else if (is_allowed)
  {
    File::CreateEmptyFile(test_file);
    is_better = IsFastReadingBetter(program);
    File::Delete(test_file);
  }
  SyncGpu();
  WriteVertexReading(is_better ? VertexReading::Fast : VertexReading::Normal);
}

bool TestDraws()
{
  if (!TestProgram(DrawProgram::Plain, "vertices"))
    return false;
  DrawProgram program = DrawProgram::Plain;
  if (TestProgram(DrawProgram::Shade, "lights"))
  {
    program =
        TestProgram(DrawProgram::Skin, "models that bend") ? DrawProgram::Skin : DrawProgram::Shade;
  }
  SetDrawProgram(program);
  s_gpu_shades = program != DrawProgram::Plain;
  s_converter.SetShaderCanShade(s_gpu_shades);
  s_converter.SetShaderCanSkin(program == DrawProgram::Skin);
  s_converter.SetMemoryEnd(GetMemoryEnd());
  ChooseVertexReading(program);
  return true;
}

void AllowGpuVertexTest()
{
  for (const DrawProgram program : {DrawProgram::Plain, DrawProgram::Shade, DrawProgram::Skin})
    File::Delete(GetTestFile(program), File::IfAbsentBehavior::NoConsoleWarning);
  File::Delete(GetReadingTestFile(), File::IfAbsentBehavior::NoConsoleWarning);
}

void DrawVertices(const VertexLoaderBase& loader, const TVtxDesc& desc, const VAT& vat,
                  const DirectDraw::Draws& draws)
{
  const FrameSkip::PhaseScope phase(FrameSkip::Phase::Vertices);
  FrameSkip::Count(FrameSkip::s_draws, draws.num_draws);
  if (&loader != s_loader)
  {
    s_loader = &loader;
    s_converter.SetFormat(desc, vat);
    s_dirty |= DirectDraw::DIRTY_FORMAT;
  }
  const u32 src_stride = loader.m_vertex_size;
  const u8* command = draws.begin;
  auto state = KeptState::Unknown;
  if (draws.id != 0 && !g_is_reporting)
  {
    if (!PrepareDraw(DirectDraw::GetPrimitive(command)))
      return;
    state = DrawKept(draws);
    if (state == KeptState::Kept)
      return;
  }
  ReportArrayReads(draws, src_stride);
  if (state != KeptState::Unknown)
  {
    command = CopyRun(draws, state);
    if (command == draws.end)
      return;
  }

  while (true)
  {
    if (!g_is_reporting) [[likely]]
    {
      if (!PrepareDraw(DirectDraw::GetPrimitive(command)))
        return;
      command = CopyDraws(command, draws.end);
      if (command == draws.end)
        return;
    }
    DrawCommand(desc, vat, command);
    command = DirectDraw::GetVertices(command) + DirectDraw::GetVertexCount(command) * src_stride;
    if (command == draws.end)
      return;
  }
}

void FlushPendingDraws()
{
  const u32 count = std::exchange(s_num_indices, 0);
  if (count != 0)
    DrawTriangles(g_draw_memory.vertices + s_base, g_draw_memory.indices + s_first_index, count);
}

void ForgetDrawState()
{
  s_loader = nullptr;
  s_dirty = DirectDraw::DIRTY_ALL;
  s_area_dirty = true;
  s_base_known = false;
  s_known_uniforms = 0;
  s_known_matrix_rows = 0;
  s_shading_known = false;
}

void ReleaseDraws()
{
  s_logged_bad_matrix = false;
  ForgetDrawState();
  s_converter.Release();
  ReleaseKept();
}
}  // namespace SW::CTRGPU
