// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoBackends/Software/CTRGPU.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>
#include <vector>

#include "Common/CTR/Assistant.h"
#include "Common/CTR/Firm.h"
#include "Common/Logging/Log.h"
#include "Core/Config/GraphicsSettings.h"
#include "VideoBackends/Software/CTRGPUInternal.h"
#include "VideoBackends/Software/NativeVertexFormat.h"
#include "VideoBackends/Software/SWCTRPresent.h"
#include "VideoBackends/Software/SWEfbInterface.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/DirectDraw.h"
#include "VideoCommon/FrameSkip.h"
#include "VideoCommon/VideoCommon.h"

namespace SW::CTRGPU
{
namespace
{
// Four vertex shaders: CTRGPU.v.pica takes vertices that are already in clip space, the others the
// game's (see DrawProgram). Assembled together with picasso, so that they share the GPU's program
// memory, and uniforms with the same name have the same place.
alignas(4) u8 s_shader_bin[] = {
#include "VideoBackends/Software/CTRGPUShader.inc"
};
enum ProgramIndex : u32
{
  PROGRAM_SIMPLE,
  PROGRAM_PLAIN,
  PROGRAM_SHADE,
  PROGRAM_SKIN,
  NUM_PROGRAMS,
};

// citro3d makes two command lists of this. A model that bends can take 300 words for a few
// triangles.
constexpr size_t CMDBUF_SIZE = 0x100000;
constexpr u32 VERTEX_BYTES = 0x180000;
constexpr u32 MAX_VERTEX_BYTES = 0x380000;
constexpr u32 INDEX_COUNT = 0x40000;

// The GPU gets a picture in parts, so that it draws while the rest is still being prepared: another
// one each time it has nothing left to do. Each part is some work of its own (handing it over, and
// an interrupt at its end), so there are only about this many, unless a picture has much more in it
// than the last one.
constexpr u32 PARTS_PER_PICTURE = 16;
// The queue has room for this many commands. After that, libctru stops the program.
constexpr u32 QUEUE_SIZE = 32;
static_assert(MAX_PARTS + 4 <= QUEUE_SIZE);

constexpr u32 DISPLAY_TRANSFER_FLAGS =
    GX_TRANSFER_FLIP_VERT(0) | GX_TRANSFER_OUT_TILED(0) | GX_TRANSFER_RAW_COPY(0) |
    GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGBA8) |
    GX_TRANSFER_SCALING(GX_TRANSFER_SCALE_NO);

// A vertex in clip space.
struct SimpleVertex
{
  float position[4];
  u8 color[4];
  float coords[NUM_UNITS][2];
};
static_assert(sizeof(SimpleVertex) == 44);

enum class Pipeline
{
  None,
  Simple,
  Draw,
};

// The shaders' input registers.
enum Attribute
{
  ATTRIBUTE_POSITION,
  ATTRIBUTE_COLOR,
  ATTRIBUTE_COORD0,
  ATTRIBUTE_NORMAL = ATTRIBUTE_COORD0 + NUM_UNITS,
  ATTRIBUTE_MATRIX_INDICES,  // only for PROGRAM_SKIN
  NUM_ATTRIBUTES,
};

bool s_tried = false;
bool s_ok = false;
std::atomic<bool> s_running{false};
std::atomic<bool> s_drawing_vertices{false};
std::atomic<u32> s_frames{0};

bool s_c3d = false;
DVLB_s* s_dvlb = nullptr;
std::array<shaderProgram_s, NUM_PROGRAMS> s_programs{};
u32 s_num_programs = 0;  // that have been set up
DrawProgram s_draw_program = DrawProgram::Plain;
ProgramIndex s_bound_program = PROGRAM_SIMPLE;  // for the game's vertices
int s_projection_register = -1;
int s_uniforms_register = -1;
C3D_Mtx s_identity, s_screen_projection;

C3D_Tex s_efb_texture;
bool s_efb_texture_ok = false;
C3D_RenderTarget* s_efb_target = nullptr;
C3D_RenderTarget* s_screen_target = nullptr;
C3D_Tex s_white;
bool s_white_ok = false;
C3D_Tex s_depth_texture;  // shares the EFB's depth buffer

bool s_in_frame = false;
// In the .firm, commands start as soon as the GPU gets them, so that a copy to the top screen in
// the same queue would take a picture that isn't finished. There, the copy has to wait until the
// GPU has done everything else: either until the next frame starts, or until the main thread
// notices. The lock is for that, and while it's held, no other thread waits for the GPU.
std::mutex s_show_lock;
bool s_has_picture_to_show = false;
bool s_flush_everything = false;  // at the end of the next frame
// What the GPU has already got of the current frame.
struct Submitted
{
  u32 num_parts = 0;
  // Up to where in g_draw_memory.
  u32 vertex_pos = 0;
  u32 index_pos = 0;
};
Submitted s_submitted;
// The next part has to have at least this size.
constexpr u32 NO_MORE_PARTS = std::numeric_limits<u32>::max();
u32 s_min_part_size = NO_MORE_PARTS;
// Commands and vertices, in bytes.
u32 s_picture_size = 0;
u32 s_last_picture_size = 0;
// The GPU got stuck for good.
bool s_is_dead = false;
Target s_target = Target::None;
Pipeline s_pipeline = Pipeline::None;
bool s_projection_is_screen = false;
u32 s_sync = 1;
u32 s_picture = 0;
std::vector<C3D_Tex> s_retired;  // freed after the next wait for the GPU

// Triangles from the software pipeline.
bool s_batch_skip = false;
u32 s_batch_first = 0;
u32 s_batch_count = 0;
VertexNeeds s_batch_needs;
DepthEffect s_batch_depth;
float s_batch_x_offset = 0, s_batch_y_offset = 0;

void LogInit(const char* what)
{
  ERROR_LOG_FMT(VIDEO, "3DS GPU renderer: {} failed, using the software renderer", what);
}

// How much there is that the GPU hasn't got yet, in bytes.
u32 GetPartSize()
{
  return gpuCmdBufOffset * sizeof(ctru_u32) + g_draw_memory.vertex_pos - s_submitted.vertex_pos +
         g_kept_part_size;
}

// Gets everything ready for C3D_FrameSplit() or C3D_FrameEnd().
void FinishPart()
{
  OnPartEnd(s_submitted.num_parts == 0);
  s_picture_size += GetPartSize();
  FlushMemory(g_draw_memory.vertices + s_submitted.vertex_pos,
              g_draw_memory.vertex_pos - s_submitted.vertex_pos);
  FlushMemory(g_draw_memory.indices + s_submitted.index_pos,
              (g_draw_memory.index_pos - s_submitted.index_pos) * sizeof(u16));
  FlushKept();
  g_kept_part_size = 0;
  s_submitted = {.num_parts = s_submitted.num_parts + 1,
                 .vertex_pos = g_draw_memory.vertex_pos,
                 .index_pos = g_draw_memory.index_pos};
  FrameSkip::Count(FrameSkip::s_gpu_parts);
}

// Lets the GPU start with what there is of the frame so far.
void SubmitPart()
{
  const FrameSkip::PhaseScope phase(FrameSkip::Phase::GpuWait);
  FlushPendingDraws();
  if (gpuCmdBufOffset == 0)
    return;
  if (!TryLockGpu())
  {
    s_min_part_size = NO_MORE_PARTS;
    return;
  }
  FinishPart();
  C3D_FrameSplit(GX_CMDLIST_FLUSH);
  // Once it's running, the queue takes everything that comes after this on its own.
  if (s_submitted.num_parts == 1)
    gxCmdQueueRun(&__C3D_Context);
  UnlockGpu();
  if (s_submitted.num_parts == MAX_PARTS)
    s_min_part_size = NO_MORE_PARTS;
  // citro3d only lets the GPU write its caches to the target if it knows of draws since then. It
  // doesn't know of WriteDraw()'s.
  g_context_changed = true;
}

void EndFrame()
{
  if (!s_in_frame)
    return;
  FlushPendingDraws();
  if (!s_is_dead)
  {
    FinishPart();
    LockGpu();
    // Without this flag, citro3d flushes all 16 MB that the GPU can read. That takes milliseconds,
    // and then the L2 cache is empty for all cores.
    C3D_FrameEnd(s_flush_everything ? 0 : GX_CMDLIST_FLUSH);
    UnlockGpu();
    s_flush_everything = false;
  }
  s_in_frame = false;
}

// Needs s_show_lock, and a GPU that's done with everything.
void ShowPicture()
{
  if (!std::exchange(s_has_picture_to_show, false))
    return;
  gxCmdQueue_s* const queue = &__C3D_Context;
  // (The last command counts as done a moment before the queue does.)
  gxCmdQueueWait(queue, -1);
  gxCmdQueueStop(queue);
  gxCmdQueueClear(queue);
  C3D_FrameBufTransfer(&s_screen_target->frameBuf, GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);
  gxCmdQueueRun(queue);
  // It takes less than a millisecond. If it doesn't end at all, whoever starts the next frame
  // notices that.
  constexpr u64 MAX_TIME = SYSCLOCK_ARM11 / 20;
  const u64 start = svcGetSystemTick();
  while (!IsGpuIdle() && svcGetSystemTick() - start < MAX_TIME)
    svcSleepThread(100'000);
  gfxScreenSwapBuffers(GFX_TOP, false);
}

// Whether the GPU can get this frame in parts.
bool CanSubmitParts()
{
  // The flush of everything has to come before the first part, but it's at the end of the frame.
  if (s_is_dead || s_flush_everything)
    return false;
  // Another version of citro3d may have something else there.
  return __C3D_Context.maxEntries == QUEUE_SIZE && __C3D_Context.numEntries == 0 &&
         __C3D_Context.entries && __C3D_Context.callback;
}

void StopDrawingVertices()
{
  DirectDraw::s_draw = nullptr;
  s_drawing_vertices.store(false, std::memory_order_relaxed);
}

// From the next draw on, the software renderer does everything.
void StopUsingGpu()
{
  StopDrawingVertices();
  s_is_dead = true;
  s_ok = false;
  s_running.store(false, std::memory_order_relaxed);
  FrameSkip::s_gpu_renderer.store(false, std::memory_order_relaxed);
}

void FreeRetired()
{
  for (C3D_Tex& texture : s_retired)
    C3D_TexDelete(&texture);
  s_retired.clear();
}

bool InitPrograms()
{
  s_dvlb = DVLB_ParseFile(reinterpret_cast<ctru_u32*>(s_shader_bin), sizeof(s_shader_bin));
  if (!s_dvlb || s_dvlb->numDVLE != NUM_PROGRAMS)
    return false;
  for (shaderProgram_s& program : s_programs)
  {
    shaderProgramInit(&program);
    if (R_FAILED(shaderProgramSetVsh(&program, &s_dvlb->DVLE[s_num_programs])))
      return false;
    ++s_num_programs;
  }

  const auto find = [](ProgramIndex program, const char* name) -> int {
    return shaderInstanceGetUniformLocation(s_programs[program].vertexShader, name);
  };
  s_projection_register = find(PROGRAM_SIMPLE, "projection");
  s_uniforms_register = find(PROGRAM_SHADE, "transform");
  // The shaders have to agree with VertexUniforms.
  const auto get_register = [&](size_t offset) {
    return s_uniforms_register + int(offset / sizeof(float[4]));
  };
  const auto is_at = [&](ProgramIndex program, const char* name, size_t offset) {
    return find(program, name) == get_register(offset);
  };
  return s_projection_register >= 0 && s_uniforms_register >= 0 &&
         is_at(PROGRAM_PLAIN, "transform", offsetof(VertexUniforms, transform)) &&
         is_at(PROGRAM_PLAIN, "coords", offsetof(VertexUniforms, coords)) &&
         is_at(PROGRAM_SHADE, "coords", offsetof(VertexUniforms, coords)) &&
         is_at(PROGRAM_SHADE, "divisors", offsetof(VertexUniforms, divisors)) &&
         is_at(PROGRAM_SHADE, "offsets", offsetof(VertexUniforms, offsets)) &&
         is_at(PROGRAM_SHADE, "material", offsetof(VertexUniforms, material)) &&
         is_at(PROGRAM_SHADE, "ambient", offsetof(VertexUniforms, ambient)) &&
         is_at(PROGRAM_SHADE, "view", offsetof(VertexUniforms, view)) &&
         is_at(PROGRAM_SHADE, "normals", offsetof(VertexUniforms, normals)) &&
         is_at(PROGRAM_SHADE, "lights", offsetof(VertexUniforms, lights)) &&
         is_at(PROGRAM_SHADE, "vectors", offsetof(VertexUniforms, vectors)) &&
         is_at(PROGRAM_SKIN, "transform", offsetof(VertexUniforms, transform)) &&
         is_at(PROGRAM_SKIN, "coords", offsetof(VertexUniforms, coords)) &&
         is_at(PROGRAM_SKIN, "divisors", offsetof(VertexUniforms, divisors)) &&
         is_at(PROGRAM_SKIN, "offsets", offsetof(VertexUniforms, offsets)) &&
         is_at(PROGRAM_SKIN, "material", offsetof(VertexUniforms, material)) &&
         get_register(offsetof(VertexUniforms, view)) == MATRICES_REGISTER;
}

bool AllocateDrawMemory(u32 vertex_size)
{
  u8* const memory = static_cast<u8*>(linearAlloc(vertex_size + INDEX_COUNT * sizeof(u16)));
  if (!memory)
    return false;
  if (g_draw_memory.vertices)
    linearFree(g_draw_memory.vertices);
  g_draw_memory = DrawMemory{
      .vertices = memory,
      .vertex_size = vertex_size,
      .indices = reinterpret_cast<u16*>(memory + vertex_size),
      .index_size = INDEX_COUNT,
  };
  return true;
}

// Textures and models that stay in memory don't have to be converted again.
void SetMemoryLimits()
{
  constexpr u32 MIN_FOR_MORE = 36 << 20;
  if (linearSpaceFree() < MIN_FOR_MORE)
    return;
  g_texture_budget = 32 << 20;
  g_kept_limits.max_blocks = KeptLimits::MOST_BLOCKS;
}

bool Init()
{
  SetMemoryLimits();
  if (!C3D_Init(CMDBUF_SIZE))
  {
    LogInit("C3D_Init");
    return false;
  }
  s_c3d = true;
  StartWatchdog();

  if (!InitPrograms())
  {
    LogInit("shaders");
    return false;
  }

  g_columns_per_position = gfxIsWide() ? 2 : 1;
  const u32 target_bytes = GetTargetWidth() * TARGET_ROWS * sizeof(u32);
  s_efb_texture = {};
  s_efb_texture.data = vramAlloc(target_bytes);
  if (!s_efb_texture.data)
  {
    LogInit("EFB texture");
    return false;
  }
  s_efb_texture_ok = true;
  s_efb_texture.fmt = GPU_RGBA8;
  s_efb_texture.size = target_bytes;
  s_efb_texture.width = GetTargetWidth();
  s_efb_texture.height = TARGET_SIZE;
  s_efb_texture.param = GPU_TEXTURE_MODE(GPU_TEX_2D);
  C3D_TexSetFilter(&s_efb_texture, GPU_LINEAR, GPU_LINEAR);
  C3D_TexSetWrap(&s_efb_texture, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
  s_efb_target =
      C3D_RenderTargetCreateFromTex(&s_efb_texture, GPU_TEXFACE_2D, 0, C3D_DEPTHTYPE(-1));
  // The GPU is faster if this is in the other half of the video memory.
  const bool is_in_second_half = static_cast<u8*>(s_efb_texture.data) >=
                                 reinterpret_cast<u8*>(OS_VRAM_VADDR + OS_VRAM_SIZE / 2);
  void* depth_buffer = vramAllocAt(target_bytes, is_in_second_half ? VRAM_ALLOC_A : VRAM_ALLOC_B);
  if (!depth_buffer)
    depth_buffer = vramAlloc(target_bytes);
  if (s_efb_target && depth_buffer)
  {
    C3D_FrameBufDepth(&s_efb_target->frameBuf, depth_buffer, GPU_RB_DEPTH24_STENCIL8);
    s_efb_target->ownsDepth = true;
  }
  else
  {
    if (depth_buffer)
      vramFree(depth_buffer);
    LogInit("EFB render target");
    return false;
  }
  s_screen_target =
      C3D_RenderTargetCreate(240, 400 * g_columns_per_position, GPU_RB_RGBA8, C3D_DEPTHTYPE(-1));
  if (!s_screen_target)
  {
    LogInit("screen target");
    return false;
  }
  // (See s_has_picture_to_show.)
  if (!Common::CTR::Firm::IsBareMetal())
    C3D_RenderTargetSetOutput(s_screen_target, GFX_TOP, GFX_LEFT, DISPLAY_TRANSFER_FLAGS);

  s_depth_texture = s_efb_texture;
  s_depth_texture.data = s_efb_target->frameBuf.depthBuf;
  C3D_TexSetFilter(&s_depth_texture, GPU_NEAREST, GPU_NEAREST);

  if (!AllocateDrawMemory(VERTEX_BYTES))
  {
    LogInit("vertex memory");
    return false;
  }

  if (!C3D_TexInit(&s_white, 8, 8, GPU_RGBA8))
  {
    LogInit("white texture");
    return false;
  }
  s_white_ok = true;
  std::memset(s_white.data, 0xFF, s_white.size);
  // What the CPU has written to the screen so far mustn't end up in the GPU's pictures later.
  s_flush_everything = true;

  Mtx_Identity(&s_identity);
  Mtx_OrthoTilt(&s_screen_projection, 0.0f, 400.0f, 240.0f, 0.0f, 0.0f, 1.0f, true);

  s_target = Target::None;
  s_pipeline = Pipeline::None;
  g_context_changed = true;
  ResetState();
  ForgetDrawState();
  C3D_TexEnvBufColor(0);
  C3D_DepthMap(true, -1.0f, 0.0f);

  // Under the 3DS's own system, the other cores have enough to do. It also doesn't say whether
  // flushing memory includes what another core has written.
  if (Common::CTR::Firm::IsBareMetal())
    Common::CTR::Assistant::Start();
  return true;
}

void ReleaseAll()
{
  EndFrame();
  {
    std::lock_guard lock(s_show_lock);
    s_has_picture_to_show = false;
  }
  if (s_c3d && !s_is_dead)
  {
    // Let the GPU finish before its buffers go away.
    if (BeginFrame([] {}) == FrameStart::Dead)
      s_is_dead = true;
    else
      C3D_FrameEnd(0);
  }
  // It may still use them.
  if (s_is_dead)
    return;
  FreeRetired();
  ReleaseTextures();
  ReleaseCopies();
  ResetState();
  ReleaseDraws();
  if (s_white_ok)
    C3D_TexDelete(&s_white);
  s_white_ok = false;
  if (g_draw_memory.vertices)
    linearFree(g_draw_memory.vertices);
  g_draw_memory = DrawMemory();
  if (s_screen_target)
    C3D_RenderTargetDelete(s_screen_target);
  s_screen_target = nullptr;
  if (s_efb_target)
    C3D_RenderTargetDelete(s_efb_target);
  s_efb_target = nullptr;
  if (s_efb_texture_ok)
    C3D_TexDelete(&s_efb_texture);
  s_efb_texture_ok = false;
  for (; s_num_programs != 0; --s_num_programs)
    shaderProgramFree(&s_programs[s_num_programs - 1]);
  if (s_dvlb)
    DVLB_Free(s_dvlb);
  s_dvlb = nullptr;
  if (s_c3d)
  {
    StopWatchdog();
    C3D_Fini();
  }
  s_c3d = false;
}

void BeforeChange()
{
  FlushPendingDraws();
  g_context_changed = true;
}

// Tells citro3d where the vertices are, all in one buffer.
void SetVertexBuffer(const void* vertices, u32 stride, int num_attributes, u64 permutation)
{
  C3D_BufInfo* const buffers = C3D_GetBufInfo();
  BufInfo_Init(buffers);
  buffers->base_paddr = osConvertVirtToPhys(reinterpret_cast<const void*>(__ctru_linear_heap));
  BufInfo_Add(buffers, vertices, stride, num_attributes, permutation);
}

// Switches to vertices in clip space (in pixels for the screen).
void UseSimplePipeline()
{
  const bool screen = s_target == Target::Screen;
  if (s_pipeline == Pipeline::Simple && screen == s_projection_is_screen)
    return;
  BeforeChange();
  if (s_pipeline != Pipeline::Simple)
  {
    s_pipeline = Pipeline::Simple;
    ForgetDrawState();
    C3D_BindProgram(&s_programs[PROGRAM_SIMPLE]);
    C3D_AttrInfo* const attributes = C3D_GetAttrInfo();
    AttrInfo_Init(attributes);
    AttrInfo_AddLoader(attributes, ATTRIBUTE_POSITION, GPU_FLOAT, 4);
    AttrInfo_AddLoader(attributes, ATTRIBUTE_COLOR, GPU_UNSIGNED_BYTE, 4);
    for (int unit = 0; unit < NUM_UNITS; ++unit)
      AttrInfo_AddLoader(attributes, ATTRIBUTE_COORD0 + unit, GPU_FLOAT, 2);
    SetVertexBuffer(g_draw_memory.vertices, sizeof(SimpleVertex), 5, 0x43210);
  }
  s_projection_is_screen = screen;
  C3D_FVUnifMtx4x4(GPU_VERTEX_SHADER, s_projection_register,
                   screen ? &s_screen_projection : &s_identity);
}

// Memory for vertices in clip space, or null when it is full. `first` is the number of the first
// one.
SimpleVertex* AllocateSimpleVertices(u32 count, u32* first)
{
  const u32 index = (g_draw_memory.vertex_pos + sizeof(SimpleVertex) - 1) / sizeof(SimpleVertex);
  const u32 end = (index + count) * sizeof(SimpleVertex);
  if (end > g_draw_memory.vertex_size)
    return nullptr;
  g_draw_memory.vertex_pos = end;
  *first = index;
  return reinterpret_cast<SimpleVertex*>(g_draw_memory.vertices) + index;
}

void DrawSimpleVertices(u32 first, u32 count)
{
  C3D_DrawArrays(GPU_TRIANGLES, int(first), int(count));
  g_context_changed = false;
}

// From EFB pixels to clip space.
float ToClipX(float x)
{
  return x * (EFB_TO_TARGET * 2.0f / TARGET_SIZE) - 1.0f;
}

float ToClipY(float y)
{
  return 1.0f - y * (EFB_TO_TARGET * 2.0f / TARGET_SIZE);
}

void FlushBatch()
{
  if (s_batch_count != 0)
    DrawSimpleVertices(s_batch_first, s_batch_count);
  s_batch_count = 0;
}
}  // namespace

// ---- Command lists and targets ----

void EnsureFrame()
{
  // citro3d stops the program if a command list runs over.
  constexpr u32 MIN_FREE_WORDS = 0x2000;
  if (s_in_frame && GetPartSize() >= s_min_part_size && IsGpuIdle())
    SubmitPart();
  if (s_in_frame && gpuCmdBufOffset + MIN_FREE_WORDS > gpuCmdBufSize)
    EndFrame();
  if (s_in_frame)
    return;
  if (!s_is_dead)
  {
    // Waits for the GPU to finish everything submitted so far.
    const FrameSkip::PhaseScope phase(FrameSkip::Phase::GpuWait);
    std::lock_guard lock(s_show_lock);
    const FrameStart start = BeginFrame(ShowPicture);
    if (start == FrameStart::Dead || (start == FrameStart::StuckOften && !DirectDraw::s_draw))
    {
      StopUsingGpu();
    }
    else if (start == FrameStart::StuckOften)
    {
      ERROR_LOG_FMT(VIDEO, "It gets stuck again and again: now the CPU works on all vertices");
      StopDrawingVertices();
    }
  }
  if (s_is_dead)
  {
    // What is being drawn right now still writes commands. They stay in memory of their own.
    static std::array<ctru_u32, 2 * MIN_FREE_WORDS> s_unused_commands;
    GPUCMD_SetBuffer(s_unused_commands.data(), s_unused_commands.size(), 0);
  }
  s_in_frame = true;
  s_target = Target::None;
  s_pipeline = Pipeline::None;
  g_context_changed = true;
  g_draw_memory.vertex_pos = 0;
  g_draw_memory.index_pos = 0;
  s_submitted = {};
  s_min_part_size = CanSubmitParts() ?
                        std::max(g_min_part_size, s_last_picture_size / PARTS_PER_PICTURE) :
                        NO_MORE_PARTS;
  ++s_sync;
  // In case the faster way to read vertices was the reason.
  static u32 s_known_resets = 0;
  if (std::exchange(s_known_resets, g_num_gpu_resets) != g_num_gpu_resets && !s_is_dead)
    UseUsualVertexReading();
  FreeRetired();
  ForgetTextures();
  ForgetDrawState();
}

void SyncGpu()
{
  EndFrame();
  EnsureFrame();
}

void MakeRoomForVertices()
{
  SyncGpu();
  if (s_is_dead)
    return;
  FreeKeptMemory(true);
  // Textures need some of what is left, too.
  constexpr u32 STEP = 0x80000;
  constexpr u32 MIN_LEFT = 0x400000;
  const u32 size = g_draw_memory.vertex_size + STEP;
  if (size > MAX_VERTEX_BYTES || linearSpaceFree() < size + INDEX_COUNT * sizeof(u16) + MIN_LEFT ||
      !AllocateDrawMemory(size))
  {
    return;
  }
  NOTICE_LOG_FMT(VIDEO, "A picture has more vertices than usual: {} KiB for them now", size >> 10);
}

u32 GetSyncCount()
{
  return s_sync;
}

u32 GetPictureCount()
{
  return s_picture;
}

void SetTarget(Target target)
{
  if (s_target == target)
    return;
  BeforeChange();
  C3D_FrameDrawOn(target == Target::Efb ? s_efb_target : s_screen_target);
  s_target = target;
  OnTargetChanged();
}

void SetCopyTarget(C3D_Tex* texture)
{
  BeforeChange();
  C3D_FrameBuf frame_buffer{};
  C3D_FrameBufTex(&frame_buffer, texture, GPU_TEXFACE_2D, 0);
  C3D_SetFrameBuf(&frame_buffer);
  C3D_SetViewport(0, 0, texture->width, texture->height);
  s_target = Target::Copy;
  OnTargetChanged();
}

void RetireTexture(const C3D_Tex& texture)
{
  s_retired.push_back(texture);
}

void FlushMemory(const void* data, u32 size)
{
  if (size != 0)
    GSPGPU_FlushDataCache(data, size);
}

const C3D_Tex& GetWhiteTexture()
{
  return s_white;
}

const C3D_Tex& GetEfbTexture()
{
  return s_efb_texture;
}

const C3D_Tex& GetDepthTexture()
{
  return s_depth_texture;
}

void ReserveQuads(u32 count)
{
  EnsureFrame();
  if (g_draw_memory.vertex_pos + (count * 6 + 1) * sizeof(SimpleVertex) > g_draw_memory.vertex_size)
    SyncGpu();
}

void DrawQuad(float x0, float y0, float x1, float y1, float z, float u0, float v0, float u1,
              float v1)
{
  UseSimplePipeline();
  u32 first;
  SimpleVertex* out = AllocateSimpleVertices(6, &first);
  if (!out)
    return;
  const auto put = [&out, z](float x, float y, float u, float v) {
    *out = SimpleVertex{
        .position = {x, y, z, 1.0f},
        .color = {255, 255, 255, 255},
        .coords = {{u, v}, {u, v}, {u, v}},
    };
    ++out;
  };
  put(x0, y0, u0, v0);
  put(x0, y1, u0, v1);
  put(x1, y0, u1, v0);
  put(x1, y0, u1, v0);
  put(x0, y1, u0, v1);
  put(x1, y1, u1, v1);
  DrawSimpleVertices(first, 6);
}

void UseDrawPipeline(const VertexLayout& layout, const u8* vertices)
{
  BeforeChange();
  const ProgramIndex program = layout.matrix_indices                ? PROGRAM_SKIN :
                               s_draw_program == DrawProgram::Plain ? PROGRAM_PLAIN :
                                                                      PROGRAM_SHADE;
  if (s_pipeline != Pipeline::Draw || program != s_bound_program)
  {
    s_pipeline = Pipeline::Draw;
    s_bound_program = program;
    C3D_BindProgram(&s_programs[program]);
  }

  // The attributes that a vertex has, in the order in which it has them, as one hexadecimal digit
  // each.
  u64 permutation = 0;
  int num_attributes = 0;
  const auto add_to_vertex = [&](int attribute) {
    permutation |= u64(attribute) << (num_attributes * 4);
    ++num_attributes;
  };
  add_to_vertex(ATTRIBUTE_POSITION);
  if (layout.matrix_indices)
    add_to_vertex(ATTRIBUTE_MATRIX_INDICES);
  if (layout.color)
    add_to_vertex(ATTRIBUTE_COLOR);
  if (layout.normal != NormalType::None)
    add_to_vertex(ATTRIBUTE_NORMAL);
  for (int unit = 0; unit < NUM_UNITS; ++unit)
  {
    if (layout.coords[unit] != CoordType::None)
      add_to_vertex(ATTRIBUTE_COORD0 + unit);
  }

  C3D_AttrInfo* const attributes = C3D_GetAttrInfo();
  AttrInfo_Init(attributes);
  // What the shaders get for something that the vertices don't have. The GPU forgets it when
  // vertices do have it, so it's set again each time.
  const auto add_fixed = [&](int attribute) {
    AttrInfo_AddFixed(attributes, attribute);
    C3D_FixedAttribSet(attribute, 0.0f, 0.0f, 0.0f, 1.0f);
  };
  if (layout.position == PositionType::Short)
    AttrInfo_AddLoader(attributes, ATTRIBUTE_POSITION, GPU_SHORT, 4);
  else
    AttrInfo_AddLoader(attributes, ATTRIBUTE_POSITION, GPU_FLOAT, 3);
  if (layout.color)
    AttrInfo_AddLoader(attributes, ATTRIBUTE_COLOR, GPU_UNSIGNED_BYTE, 4);
  else
    add_fixed(ATTRIBUTE_COLOR);
  for (int unit = 0; unit < NUM_UNITS; ++unit)
  {
    const int attribute = ATTRIBUTE_COORD0 + unit;
    if (layout.coords[unit] == CoordType::None)
      add_fixed(attribute);
    else if (layout.coords[unit] == CoordType::Short)
      AttrInfo_AddLoader(attributes, attribute, GPU_SHORT, 2);
    else if (layout.coords[unit] == CoordType::Bytes)
      AttrInfo_AddLoader(attributes, attribute, GPU_UNSIGNED_BYTE, 4);
    else
      AttrInfo_AddLoader(attributes, attribute, GPU_FLOAT, 2);
  }
  switch (layout.normal)
  {
  case NormalType::None:
    add_fixed(ATTRIBUTE_NORMAL);
    break;
  case NormalType::Byte:
    AttrInfo_AddLoader(attributes, ATTRIBUTE_NORMAL, GPU_BYTE, 4);
    break;
  case NormalType::Short:
    AttrInfo_AddLoader(attributes, ATTRIBUTE_NORMAL, GPU_SHORT, 4);
    break;
  case NormalType::Float:
    AttrInfo_AddLoader(attributes, ATTRIBUTE_NORMAL, GPU_FLOAT, 3);
    break;
  }
  if (layout.matrix_indices)
    AttrInfo_AddLoader(attributes, ATTRIBUTE_MATRIX_INDICES, GPU_UNSIGNED_BYTE, 4);
  SetVertexBuffer(vertices, layout.Stride(), num_attributes, permutation);
}

void SetDrawProgram(DrawProgram program)
{
  if (s_pipeline == Pipeline::Draw && program != s_draw_program)
  {
    BeforeChange();
    s_pipeline = Pipeline::None;
    ForgetDrawState();
  }
  s_draw_program = program;
}

int GetUniformsRegister()
{
  return s_uniforms_register;
}

// ---- Interface to the software renderer ----

bool IsActive()
{
  if (!s_tried)
  {
    s_tried = true;
    s_ok = !s_is_dead && Config::Get(Config::GFX_SW_USE_GPU) && Init();
    if (!s_ok)
      ReleaseAll();
    else if (Config::Get(Config::GFX_SW_GPU_VERTICES) && TestDraws())
      DirectDraw::s_draw = DrawVertices;
    s_running.store(s_ok, std::memory_order_relaxed);
    s_drawing_vertices.store(DirectDraw::s_draw != nullptr, std::memory_order_relaxed);
    FrameSkip::s_gpu_renderer.store(s_ok, std::memory_order_relaxed);
  }
  return s_ok;
}

bool IsRunning()
{
  return s_running.load(std::memory_order_relaxed);
}

bool IsDrawingVertices()
{
  return s_drawing_vertices.load(std::memory_order_relaxed);
}

void ShowFinishedPicture()
{
  std::unique_lock lock(s_show_lock, std::try_to_lock);
  // (If it's locked, the video thread does that itself.)
  if (lock && s_has_picture_to_show && IsGpuIdle())
    ShowPicture();
}

u32 GetFrameCount()
{
  return s_frames.load(std::memory_order_relaxed);
}

void Shutdown()
{
  Common::CTR::Assistant::Stop();
  DirectDraw::s_draw = nullptr;
  if (s_ok)
    ReleaseAll();
  s_ok = false;
  s_tried = false;
  s_running.store(false, std::memory_order_relaxed);
  s_drawing_vertices.store(false, std::memory_order_relaxed);
  FrameSkip::s_gpu_renderer.store(false, std::memory_order_relaxed);
  CancelReport();
}

void BeginBatch()
{
  EnsureFrame();
  const DrawArea area = GetDrawArea();
  s_batch_skip = !area.visible;
  if (s_batch_skip)
    return;
  s_batch_x_offset = area.x_offset;
  s_batch_y_offset = area.y_offset;
  const PixelProgram& program = GetPixelProgram();
  SetTarget(Target::Efb);
  SetScissor(area.scissor);
  if (!SetProgramTextures(program, &s_batch_needs))
  {
    MakeRoomForTextures();
    SetTarget(Target::Efb);
    SetProgramTextures(program, &s_batch_needs);
  }
  SetCombiners(program.combiners);
  s_batch_depth = GetDepthEffect();
  // The software pipeline has already left out what isn't to be seen.
  SetFragmentOps(GetFragmentOps(false, s_batch_depth));
  UseSimplePipeline();
  s_batch_count = 0;
}

void AddTriangle(const OutputVertexData* v0, const OutputVertexData* v1, const OutputVertexData* v2)
{
  if (s_batch_skip)
    return;
  u32 first;
  SimpleVertex* out = AllocateSimpleVertices(3, &first);
  if (!out)
  {
    FlushBatch();
    SyncGpu();
    BeginBatch();
    out = AllocateSimpleVertices(3, &first);
    if (!out)
      return;
  }

  bool is_visible = true;
  for (const OutputVertexData* const v : {v0, v1, v2})
  {
    const float w = std::max(v->projectedPosition.w, 1e-7f);
    float depth = v->screenPosition.z * (1.0f / 16777216.0f);
    if (s_batch_depth.kind == DepthEffect::Kind::Replace)
      depth = s_batch_depth.value;
    else if (s_batch_depth.kind == DepthEffect::Kind::Add)
      depth += s_batch_depth.value;
    out->position[0] = ToClipX(v->screenPosition.x - s_batch_x_offset) * w;
    out->position[1] = ToClipY(v->screenPosition.y - s_batch_y_offset) * w;
    out->position[2] = DepthToClip(std::clamp(depth, 0.0f, 1.0f)) * w;
    out->position[3] = w;
    is_visible &= std::ranges::all_of(out->position, IsGpuFloat);
    u32 colors[2];
    static_assert(sizeof(colors) == sizeof(v->color));
    std::memcpy(colors, v->color.data(), sizeof(colors));
    const u32 color = MixChannels(s_batch_needs, colors[0], colors[1]);
    std::memcpy(out->color, &color, sizeof(out->color));
    for (int unit = 0; unit < NUM_UNITS; ++unit)
    {
      const u32 coord = s_batch_needs.coord[unit];
      if (unit >= s_batch_needs.num_units || coord >= bpmem.genMode.numtexgens)
      {
        out->coords[unit][0] = out->coords[unit][1] = 0;
        continue;
      }
      const auto& t = v->texCoords[coord];
      const float q = (std::fabs(t.z) > 1e-6f) ? 1.0f / t.z : 1.0f;
      const float u = t.x * q * s_batch_needs.scale[unit][0];
      const float v = t.y * q * s_batch_needs.scale[unit][1];
      out->coords[unit][0] = IsGpuFloat(u) ? u : 0;
      out->coords[unit][1] = IsGpuFloat(v) ? v : 0;
    }
    ++out;
  }
  if (!is_visible)
  {
    g_draw_memory.vertex_pos = first * sizeof(SimpleVertex);
    return;
  }
  if (s_batch_count == 0)
    s_batch_first = first;
  s_batch_count += 3;
}

void EndBatch()
{
  if (!s_batch_skip)
    FlushBatch();
}

void ClearEfb(const MathUtil::Rectangle<int>& rc, bool color, bool alpha, bool z, u32 color_argb,
              u32 z24)
{
  if (!color && !alpha && !z)
    return;
  if (g_is_reporting)
    ReportClear(rc, color, alpha, z, color_argb, z24);
  ReserveQuads(1);
  SetTarget(Target::Efb);
  // The clear covers its rectangle whatever the scissor says.
  SetScissor(nullptr);
  FragmentOps ops;
  ops.depth_test = true;
  ops.write_mask = (color ? GPU_WRITE_RED | GPU_WRITE_GREEN | GPU_WRITE_BLUE : 0) |
                   (alpha ? GPU_WRITE_ALPHA : 0) | (z ? GPU_WRITE_DEPTH : 0);
  SetFragmentOps(ops);
  // citro3d can't unbind units 1 and 2 (it reads the texture's type): use a white texture.
  for (int unit = 0; unit < NUM_UNITS; ++unit)
    SetTexture(unit, s_white);
  const float right = float(std::min(rc.right, int(EFB_WIDTH)));
  const float bottom = float(std::min(rc.bottom, int(EFB_HEIGHT)));
  const u32 abgr =
      (color_argb & 0xFF00FF00u) | ((color_argb >> 16) & 0xFF) | ((color_argb & 0xFF) << 16);
  SetCombiners(MakeSimpleCombiners(GPU_CONSTANT, abgr));
  const float depth = std::clamp(float(z24) / 16777216.0f, 0.0f, 1.0f);
  DrawQuad(ToClipX(float(rc.left)), ToClipY(float(rc.top)), ToClipX(right), ToClipY(bottom),
           DepthToClip(depth), 0, 0, 0, 0);
}

void ReadbackEfb(const MathUtil::Rectangle<int>& rc, bool depth)
{
  // Runs the queued draws and waits for them, then reads VRAM directly.
  SyncGpu();
  OnTexturesMayHaveChanged();
  const int x0 = std::clamp(rc.left, 0, int(EFB_WIDTH));
  const int x1 = std::clamp(rc.right, x0, int(EFB_WIDTH));
  const int y0 = std::clamp(rc.top, 0, int(EFB_HEIGHT));
  const int y1 = std::clamp(rc.bottom, y0, int(EFB_HEIGHT));
  if (x0 == x1 || y0 == y1)
    return;
  const u32* base =
      static_cast<const u32*>(depth ? s_efb_target->frameBuf.depthBuf : s_efb_texture.data);
  // The CPU may still have old pixels in its cache.
  const u32 first_tile_row = u32(y0) >> 4, end_tile_row = (u32(y1 - 1) >> 4) + 1;
  const u32 width = GetTargetWidth();
  GSPGPU_InvalidateDataCache(base + first_tile_row * 8 * width,
                             (end_tile_row - first_tile_row) * 8 * width * sizeof(u32));
  // Each pixel in VRAM stands for up to 2x2 EFB pixels, or for 1x2.
  const int last_column_bit = 2 - g_columns_per_position;
  for (int y = y0; y < y1; y = (y | 1) + 1)
  {
    const int end_y = std::min((y | 1) + 1, y1);
    for (int x = x0; x < x1; x = (x | last_column_bit) + 1)
    {
      const int end_x = std::min((x | last_column_bit) + 1, x1);
      const u32 pixel = base[TiledIndex(u32(x) >> last_column_bit, u32(y) >> 1, width)];
      // The depth buffer holds 1 - depth.
      const u32 depth_value = ~pixel & 0xFFFFFF;
      // VRAM holds A, B, G, R: the order the software EFB takes.
      u8 color[4];
      std::memcpy(color, &pixel, sizeof(color));
      for (int py = y; py < end_y; ++py)
      {
        for (int px = x; px < end_x; ++px)
        {
          if (depth)
            EfbInterface::SetRawDepth(u16(px), u16(py), depth_value);
          else
            EfbInterface::SetRawColor(u16(px), u16(py), color);
        }
      }
    }
  }
}

void PresentEfb(const MathUtil::Rectangle<int>& rc)
{
  ReserveQuads(2);
  SetTarget(Target::Screen);
  SetScissor(nullptr);
  SetFragmentOps(FragmentOps());
  ForgetTextures();
  for (int unit = 0; unit < NUM_UNITS; ++unit)
    SetTexture(unit, s_white);

  // Black over the whole screen, then the picture.
  SetCombiners(MakeSimpleCombiners(GPU_CONSTANT, 0xFF000000u));
  DrawQuad(0, 0, 400, 240, 0.5f, 0, 0, 0, 0);

  SetTexture(0, s_efb_texture);
  SetCombiners(MakeSimpleCombiners(GPU_TEXTURE0, 0xFFFFFFFFu));
  const float l = std::clamp(rc.left, 0, int(EFB_WIDTH)) * EFB_TO_TARGET;
  const float r = std::clamp(rc.right, 0, int(EFB_WIDTH)) * EFB_TO_TARGET;
  const float t = std::clamp(rc.top, 0, int(EFB_HEIGHT)) * EFB_TO_TARGET;
  const float b = std::clamp(rc.bottom, 0, int(EFB_HEIGHT)) * EFB_TO_TARGET;
  const SW::CTR::PictureArea area = SW::CTR::GetPictureArea();
  DrawQuad(area.left, area.top, area.right, area.bottom, 0.5f, l / TARGET_SIZE,
           1.0f - t / TARGET_SIZE, r / TARGET_SIZE, 1.0f - b / TARGET_SIZE);

  EndFrame();
  if (Common::CTR::Firm::IsBareMetal() && !s_is_dead)
  {
    std::lock_guard lock(s_show_lock);
    s_has_picture_to_show = true;
  }
  s_last_picture_size = std::exchange(s_picture_size, 0);
  OnTexturesMayHaveChanged();
  OnKeptPictureEnd();
  ++s_picture;
  s_frames.fetch_add(1, std::memory_order_relaxed);
  OnPictureShown();
}
}  // namespace SW::CTRGPU
