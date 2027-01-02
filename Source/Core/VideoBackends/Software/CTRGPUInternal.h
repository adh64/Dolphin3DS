// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What the parts of the 3DS GPU renderer share:
//   CTRGPU.cpp          command lists, targets, clears, showing the picture, and draws that
//                       Dolphin's software pipeline has already transformed
//   CTRGPUCopies.cpp    EFB copies
//   CTRGPUDraw.cpp      draws straight from the game's vertices
//   CTRGPUKept.cpp      keeps vertices for as long as the game's stay the same
//   CTRGPUReport.cpp    describes a picture in the log
//   CTRGPUState.cpp     combiners, textures, depth, blending and scissor
//   CTRGPUTextures.cpp  textures from emulated RAM
//   CTRGPUWatchdog.cpp  gets the GPU going again when it's stuck, or the HOME Menu has had it
// All of it runs on the video thread.

#pragma once

#include <array>
#include <optional>
#include <span>

#define DOLPHIN_CTR_WANT_CITRO3D
#include "Common/CTR/CTRInclude.h"
#include "Common/CommonTypes.h"
#include "Common/MathUtil.h"
#include "VideoBackends/Software/CTRGPUTev.h"
#include "VideoBackends/Software/CTRVertex.h"
#include "VideoCommon/TextureDecoder.h"
#include "VideoCommon/VideoCommon.h"

struct FramebufferCopyResolvedData;

// The queue of what the GPU still has to do is the first thing in citro3d's context. citro3d has no
// functions for it, because it only lets the GPU start at the end of a frame.
extern "C" gxCmdQueue_s __C3D_Context;
// Where linear memory starts. libctru's headers don't have it.
extern "C" ctru_u32 __ctru_linear_heap;

namespace SW::CTRGPU
{
// ---- Command lists and targets (CTRGPU.cpp) ----

// The EFB (640x528) is drawn at half resolution into a 512x512 texture in VRAM. EFB row 0 is
// memory row 0, which is what the 3DS GPU calls the top (y = +1) of its render target. The rows
// behind the EFB have no memory.
constexpr int TARGET_SIZE = 512;
constexpr float EFB_TO_TARGET = 0.5f;
constexpr int TARGET_ROWS = EFB_HEIGHT / 2;
// If the top screen shows 800 pixels in a line, the texture has twice as many columns, one for each
// of the EFB's. All positions are still counted as if it were 512x512, except in the scissor
// rectangle and in memory.
inline int g_columns_per_position = 1;
inline int GetTargetWidth()
{
  return TARGET_SIZE * g_columns_per_position;
}

enum class Target
{
  None,
  Efb,
  Screen,
  Copy,
};

// The memory for vertices and indices. Each frame of citro3d's fills it from the start.
struct DrawMemory
{
  u8* vertices = nullptr;
  u32 vertex_size = 0;  // in bytes
  u32 vertex_pos = 0;
  u16* indices = nullptr;
  u32 index_size = 0;  // number of indices
  u32 index_pos = 0;
};
inline DrawMemory g_draw_memory;
// How many bytes the draws of this part of the frame take from elsewhere (CTRGPUKept.cpp).
inline u32 g_kept_part_size = 0;

// The GPU's vertex and index buffers are counted from the start of linear memory. An offset has 28
// bits, and with citro3d's usual base that isn't enough for all of a New 3DS' memory.
inline u32 GetBufferOffset(const void* data)
{
  return static_cast<u32>(reinterpret_cast<uintptr_t>(data) - __ctru_linear_heap);
}

// citro3d has been told something since its last draw.
inline bool g_context_changed = true;

// Starts a frame of citro3d's (the GPU is done with the last one then), or a new one when there's
// hardly any room left for commands. Now and then, it lets the GPU have a part of the frame.
void EnsureFrame();
// In bytes of commands and vertices. A test has other ones.
inline u32 g_min_part_size = 0x2000;
// Runs everything queued so far and waits for it.
void SyncGpu();
// The same for when there's no room left in g_draw_memory. Makes more of it, if there's enough.
void MakeRoomForVertices();
// Goes up with each wait for the GPU: whatever was queued before the last one is done.
u32 GetSyncCount();
// Goes up with each picture shown.
u32 GetPictureCount();
void SetTarget(Target target);
// Draws to `texture` until the next SetTarget().
void SetCopyTarget(C3D_Tex* texture);
// Frees a texture as soon as the GPU is done with the draws queued so far.
void RetireTexture(const C3D_Tex& texture);
// The GPU doesn't see what is only in the CPU's caches. This writes it to memory. To be called for
// everything that the CPU writes for the GPU, except commands, vertices and indices: they are
// written when the GPU gets them.
void FlushMemory(const void* data, u32 size);

const C3D_Tex& GetWhiteTexture();
const C3D_Tex& GetEfbTexture();
// The EFB's depth buffer as an RGBA8 texture: green, blue and alpha are the high, middle and low
// byte of the depth.
const C3D_Tex& GetDepthTexture();

// Makes sure that `count` rectangles fit into the vertex memory. To be called before anything is
// set for them, because this can start a new command list.
void ReserveQuads(u32 count);
// A rectangle from (x0, y0) to (x1, y1) in the target's space (clip space for the EFB and copies,
// pixels for the screen) at depth z (-1 near, 0 far), with texture coordinates u0..u1, v0..v1.
void DrawQuad(float x0, float y0, float x1, float y1, float z, float u0, float v0, float u1,
              float v1);

// What the vertex shaders do with the game's vertices.
enum class DrawProgram
{
  Plain,  // CTRGPUDraw.v.pica: positions and texture coordinates, the rest is up to the CPU
  Shade,  // CTRGPUShade.v.pica: lights and more kinds of texture coordinates as well
  Skin,   // the same, and CTRGPUSkin.v.pica for vertices that have matrices of their own
};
void SetDrawProgram(DrawProgram program);
// Switches to the shader for this layout. `vertices` is where vertex 0 is.
void UseDrawPipeline(const VertexLayout& layout, const u8* vertices);
// Where all of them have their uniforms, which are those of VertexUniforms (the first ones for
// Plain).
int GetUniformsRegister();
// CTRGPUSkin.v.pica has the rows of the game's matrices where the others have `view` and what
// follows it, and then VertexUniforms::selectors and `scales`.
constexpr u32 NUM_MATRIX_ROWS = 64;
constexpr int MATRICES_REGISTER = 24;
constexpr int SELECTORS_REGISTER = MATRICES_REGISTER + NUM_MATRIX_ROWS;

// ---- State (CTRGPUState.cpp) ----
// The setters compare with what citro3d has already been told. When something is different, they
// send the draws that are waiting for their turn first.

struct FragmentOps
{
  bool depth_test = false;
  GPU_TESTFUNC depth_func = GPU_ALWAYS;
  u32 write_mask = GPU_WRITE_COLOR;
  bool alpha_test = false;
  GPU_TESTFUNC alpha_func = GPU_ALWAYS;
  int alpha_ref = 0;
  bool logic = false;
  GPU_LOGICOP logic_op = GPU_LOGICOP_COPY;
  GPU_BLENDEQUATION rgb_equation = GPU_BLEND_ADD;
  GPU_BLENDFACTOR src_rgb = GPU_ONE, dst_rgb = GPU_ZERO;
  GPU_BLENDEQUATION alpha_equation = GPU_BLEND_ADD;
  GPU_BLENDFACTOR src_alpha = GPU_ONE, dst_alpha = GPU_ZERO;
  u32 constant_alpha = 0;  // for GPU_CONSTANT_ALPHA
  GPU_CULLMODE cull = GPU_CULL_NONE;

  bool operator==(const FragmentOps&) const = default;
};

struct Combiners
{
  std::array<C3D_TexEnv, 6> stages;
  u8 buffer_update_rgb = 0;
  u8 buffer_update_alpha = 0;
};

// What the game's combiners need.
struct PixelProgram
{
  Combiners combiners;
  int num_units = 0;
  std::array<u8, NUM_UNITS> texmap{};
  std::array<u8, NUM_UNITS> coord{};
  ColorSource rgb = ColorSource::None;
  ColorSource alpha = ColorSource::None;
  bool exact = true;  // false: the 3DS can only do something similar
};

// What the last stage's texture does to the depth of a draw, if the game has it do anything (a
// "Z texture"). Many games clear the depth buffer by drawing a quad with such a texture, which has
// the same value everywhere.
struct DepthEffect
{
  enum class Kind : u8
  {
    None,
    Replace,  // all pixels get `value`
    Add,      // `value` is added to their own depth
    Varies,   // each pixel gets another depth, and the 3DS GPU can't do that
  };
  Kind kind = Kind::None;
  float value = 0;  // 1 is the whole range

  bool operator==(const DepthEffect&) const = default;
};

// The part of the EFB that the game draws to.
struct DrawArea
{
  bool visible = false;
  u32 scissor[4] = {0, 0, 0, 0};  // left, top, right, bottom for C3D_SetScissor
  float x_offset = 0;
  float y_offset = 0;
};

void SetFragmentOps(const FragmentOps& ops);
void SetCombiners(const Combiners& combiners);
void SetTexture(int unit, const C3D_Tex& texture);
// `rectangle` is left, top, right, bottom; null switches the scissor off.
void SetScissor(const u32* rectangle);

// A new target has no scissor.
void OnTargetChanged();
// The GPU's texture cache may hold old texels: bind all textures again.
void ForgetTextures();
void ResetState();

Combiners MakeCombiners(const PicaTevConfig& config);
// One combiner stage: `source` for the colour (`color` when it is GPU_CONSTANT), `color`'s alpha.
Combiners MakeSimpleCombiners(GPU_TEVSRC source, u32 color);

// From the game's registers.
bool EfbHasAlpha();
DepthEffect GetDepthEffect();
FragmentOps GetFragmentOps(bool cull, const DepthEffect& depth);
// Which alpha the combiners have to give: the pixels' own, any at all if nothing depends on it, or
// (from 0 on) a fixed one. Games can have such a one written to the EFB instead of the pixels' own.
constexpr int OWN_ALPHA = -1;
constexpr int ANY_ALPHA = -2;
int GetCombinerAlpha();
const PixelProgram& GetPixelProgram();
DrawArea GetDrawArea();
// Sets the textures of a program, and fills in what the vertices need for them. Returns false if
// there was no room for one of them.
bool SetProgramTextures(const PixelProgram& program, VertexNeeds* needs);

// ---- Textures (CTRGPUTextures.cpp) ----

constexpr int MAX_TEXTURE_SIZE = 512;

// The smallest texture size for `size` texels.
u32 NextPow2(u32 size);
// Where a texel is in a texture that is `width` texels wide.
u32 TiledIndex(u32 x, u32 memory_row, u32 width);
// Tells whether something in emulated RAM is still the same. `data` is aligned to 4 bytes, and
// `size` is a multiple of 16.
u32 HashMemory(const u8* data, u32 size);

// The GPU texture for the game's texture map `texmap`, or null if it can't be used. `scale` turns
// the game's texels into texture coordinates.
const C3D_Tex* LoadTexture(u32 texmap, float (&scale)[2]);
// Whether LoadTexture didn't find room for a texture since the last call of this.
bool HasRunOutOfTextureMemory();
// Lets the GPU finish all draws so far, as their textures can't be thrown out before that. The next
// draw has to set everything again.
void MakeRoomForTextures();
// The colour (0xAABBGGRR) of the game's texture map `texmap`, if it's a small one that has the same
// everywhere.
std::optional<u32> GetOnlyTexel(u32 texmap);
// Textures in emulated RAM may have changed.
void OnTexturesMayHaveChanged();
// This part of emulated RAM is different now, mostly because the video core itself has written
// there: `rows` pieces of `row_size` bytes that are `stride` bytes apart.
void OnTextureMemoryWritten(u32 address, u32 row_size, u32 stride, u32 rows);
void ReleaseTextures();
// How many bytes of the linear heap textures usually take at most.
inline size_t g_texture_budget = 19u << 19;

// ---- EFB copies (CTRGPUCopies.cpp) ----

// The EFB copy for a texture that the game has in RAM, or null if there is none.
const C3D_Tex* FindCopyTexture(u32 address, u32 size, TextureFormat format, u32 width, u32 height,
                               float (&scale)[2]);
void ReleaseCopies();

// ---- The game's draws (CTRGPUDraw.cpp) ----

// Takes draws straight from the game (DirectDraw::s_draw).
void DrawVertices(const VertexLoaderBase& loader, const TVtxDesc& desc, const VAT& vat,
                  const DirectDraw::Draws& draws);
// Draws a few small shapes in that way and looks at the pixels. Returns false if they aren't right.
bool TestDraws();
// The GPU is told to read vertices as it usually does. To be called at the start of a frame.
void UseUsualVertexReading();
// Sends the draws that are waiting for more of the same kind.
void FlushPendingDraws();
// Something else has used the GPU: the next draw sets everything again.
void ForgetDrawState();
// The game ends.
void ReleaseDraws();

// ---- Vertices that stay (CTRGPUKept.cpp) ----

// The memory for them. (The PC tests use less.)
struct KeptLimits
{
  static constexpr u32 MOST_BLOCKS = 30;

  // The runs in a block follow each other, and only go away together.
  u32 block_size = 0x40000;
  u32 max_blocks = 14;
  // How much there has to be left for textures and the other vertices.
  u32 min_left = 0x180000;
};
inline KeptLimits g_kept_limits;

// Those of a run of draws, for the GPU.
struct KeptVertices
{
  const u8* vertices = nullptr;
  const u16* indices = nullptr;
  u32 num_indices = 0;
  u32 size = 0;  // of all that, in bytes
};

// Those of a run that has just been converted in the usual way.
struct ConvertedVertices
{
  const u8* vertices;
  u32 num_vertices;
  u32 stride;
  const u16* indices;
  u32 num_indices;
  u32 first_number;  // what the indices have for the first vertex
};

enum class KeptState
{
  Unknown,
  // Here are its vertices.
  Kept,
  // The same, but it should be converted nevertheless, for CompareKept().
  ToCompare,
  // It should be converted, for Keep().
  ToKeep,
};
// Looks for a run of draws with this number (DirectDraw::Draws::id).
KeptState FindKept(u32 id, const VertexConverter::CopySource& source, KeptVertices* vertices);
// These are for the run that FindKept() was last asked about, and only after what it said.
void Keep(const DirectDraw::Draws& draws, const VertexConverter& converter,
          const ConvertedVertices& converted);
void CompareKept(const DirectDraw::Draws& draws, const ConvertedVertices& converted);
// To be called instead of Keep() if the converter can't do it, at least not all at once.
void OnNotConverted();

// To be called before the GPU gets a part of a frame.
void FlushKept();
void OnKeptPictureEnd();
// Gives back some of the memory, when the GPU is done with everything: what hasn't been used for
// some pictures, and otherwise also at least half of the rest.
void FreeKeptMemory(bool only_unused);
void ReleaseKept();

// ---- Watchdog (CTRGPUWatchdog.cpp) ----

// To be called after C3D_Init(), and before C3D_Fini().
void StartWatchdog();
void StopWatchdog();

// How many parts of a frame the GPU can get before C3D_FrameEnd().
constexpr u32 MAX_PARTS = 24;
// To be called before each C3D_FrameSplit() and C3D_FrameEnd(), and then one of the next two.
void OnPartEnd(bool is_first);

// The HOME Menu can't take the GPU away from the program between these and UnlockGpu(). It leaves
// another state behind than the one that the rest of a frame was made for.
// This returns false if it has the GPU, or has had it since the start of the frame.
bool TryLockGpu();
// This waits until the HOME Menu is closed. If it has had the GPU since the start of the frame, the
// last part of the frame does nothing any more.
void LockGpu();
void UnlockGpu();

enum class FrameStart
{
  Good,
  // The same, but the GPU has got stuck and been reset a few times in the last seconds.
  StuckOften,
  // The GPU doesn't work any more. Citro3d can't start a frame, and waits forever if it's asked to
  // release something.
  Dead,
};
// How often it has got stuck.
inline u32 g_num_gpu_resets = 0;
// Waits for the GPU and starts a frame, like C3D_FrameBegin(0). Between the two it calls this,
// unless the GPU doesn't work any more.
FrameStart BeginFrame(void (*while_idle)());
// Whether it's done with everything that it has got so far.
bool IsGpuIdle();

// ---- Report (CTRGPUReport.cpp) ----

// The current picture is to be described in the log.
inline bool g_is_reporting = false;

struct ReportedDraw
{
  const TVtxDesc& desc;
  const VAT& vat;
  const PixelProgram& program;
  const DepthEffect& depth;
  // How many vertices the GPU gets. None if the draw is out of sight.
  u32 num_vertices;
  const VertexLayout& layout;
  const VertexShading& shading;
  // The colours of the game's vertices, and where they are in the 3DS' clip space.
  std::span<const u32> colors;
  std::span<const float[4]> positions;
};
// To be called for everything in the picture while g_is_reporting is set.
void ReportDraw(const ReportedDraw& draw);
void ReportCopy(const FramebufferCopyResolvedData& copy);
void ReportClear(const MathUtil::Rectangle<int>& rc, bool color, bool alpha, bool z, u32 color_argb,
                 u32 z24);
// To be called after each picture.
void OnPictureShown();
void CancelReport();
}  // namespace SW::CTRGPU
