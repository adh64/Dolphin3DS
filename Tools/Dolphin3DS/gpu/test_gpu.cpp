// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Checks the 3DS GPU renderer (CTRGPU*.cpp) on a PC. The renderer runs with the real citro3d; its
// command lists go to the model in pica.cpp.
//
//   gpu self                          the renderer's own test at the first start of a game
//   gpu watchdog                      what happens when the GPU gets stuck
//   gpu broken                        the same if it can't be helped
//   gpu interruptions CASES [SEED]    a stuck GPU and the HOME Menu in the middle of pictures
//   gpu state CASES [SEED]            only sending what changed = sending everything for each draw
//   gpu room CASES [SEED]             the same with hardly any memory for textures
//   gpu scenes CASES [SEED]           vertices that are kept = converting them for each draw
//   gpu kept CASES [SEED]             the same when the game changes them, noticed or not
//   gpu compare CASES [SEED] [SHOW]   pictures with vertices from the GPU = with Dolphin's vertices
//   gpu numbers CASES [SEED]          infinite and huge numbers from the game never reach the GPU
//   gpu textures CASES [SEED]         converted textures = Dolphin's texture decoder
//   gpu changes CASES [SEED]          the same when parts of a texture change
//   gpu atlas CASES [SEED]            copies of the EFB that are parts of a larger texture
//   gpu pixels CASES [SEED] [SHOW]    colours of flat quads = Dolphin's TEV and blending
//   gpu depth CASES [SEED] [SHOW]     the same for depth from textures
//   gpu materials SAMPLES < LOG       the colours of a real game's materials
//
// Settings (environment variables): ONLY=n for one case, INFO=n to see more of it, COPY=0 without
// the generated code for copying vertices, STOCK=1 without Luma3DS' extra system calls, ROOM=n for
// n KB of textures.
#define main vtx_main
#include "vertices/test_vertices.cpp"
#undef main

#define DOLPHIN_CTR_WANT_CITRO3D
#include "pica.h"

#include <atomic>
#include <bit>
#include <chrono>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>

#include "Common/CTR/Assistant.h"
#include "Common/CTR/Cores.h"
#include "Common/CTR/Firm.h"
#include "Common/FileUtil.h"
#include "Common/Timer.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/HW/MemoryChanges.h"
#include "Core/System.h"
#include "VideoBackends/Software/CTRGPU.h"
#include "VideoBackends/Software/CTRGPUInternal.h"
#include "VideoCommon/DirectDraw.h"
#include "VideoCommon/FrameSkip.h"
#include "VideoCommon/PixelShaderManager.h"
#include "VideoCommon/TextureCacheBase.h"
#include "VideoCommon/TextureDecoder.h"

// To get at the counter for its stamps.
#include "VideoBackends/Software/CTRGPUCopies.cpp"
#include "VideoBackends/Software/SWCTRPresent.h"

// WIDE=1: the top screen shows 800 pixels in a line.
bool gfxIsWide()
{
  static const bool s_is_wide = getenv("WIDE") != nullptr;
  return s_is_wide;
}

SW::CTR::PictureArea SW::CTR::GetPictureArea()
{
  return {40, 0, 360, 240};
}

// How many pixels of the EFB's texture have memory.
static u32 GetNumPixels()
{
  return SW::CTRGPU::GetTargetWidth() * SW::CTRGPU::TARGET_ROWS;
}

// ---- Stand-ins for the rest of Dolphin ----

static Core::System* s_system;
static PixelShaderManager* s_pixel_shader_manager;
Core::System& Core::System::GetInstance()
{
  return *s_system;
}
PixelShaderManager& Core::System::GetPixelShaderManager()
{
  return *s_pixel_shader_manager;
}
static std::set<std::string> s_files;
namespace File
{
bool Exists(const std::string& path)
{
  return s_files.contains(path);
}
bool CreateEmptyFile(const std::string& path)
{
  return s_files.insert(path).second;
}
bool Delete(const std::string& path, IfAbsentBehavior)
{
  return s_files.erase(path) != 0;
}
const std::string& GetUserPath(unsigned int)
{
  static const std::string path = "/";
  return path;
}
}  // namespace File
u64 Common::Timer::NowUs()
{
  return 0;
}

// ---- State ----

static u32* Bp()
{
  return reinterpret_cast<u32*>(&bpmem);
}

struct Texture
{
  u32 address;
  u32 width, height;
  TextureFormat format;
};
static std::vector<Texture> s_textures;
static const TextureFormat FORMATS[] = {
    TextureFormat::I4,     TextureFormat::I8,     TextureFormat::IA4,   TextureFormat::IA8,
    TextureFormat::RGB565, TextureFormat::RGB5A3, TextureFormat::RGBA8, TextureFormat::C4,
    TextureFormat::C8,     TextureFormat::C14X2,  TextureFormat::CMPR};

static void MakeTextures(bool power_of_two, int size_of_all = 0)
{
  s_textures.clear();
  u8* const ram = Core::System::GetInstance().GetMemory().m_ram;
  u32 address = 0x100000;
  for (int i = 0; i < 16; ++i)
  {
    Texture t;
    t.address = address;
    t.width = power_of_two ? 8 << R(4) : 1 + R(70);
    t.height = power_of_two ? 8 << R(4) : 1 + R(70);
    t.format = FORMATS[R(std::size(FORMATS))];
    // Some as games use them to change the depth: small, with the same everywhere.
    const bool flat = !power_of_two && Chance(25);
    if (flat)
      t.width = t.height = 4;
    if (size_of_all != 0)
      t.width = t.height = size_of_all;
    const u32 size =
        TexDecoder_GetTextureSizeInBytes((t.width + 7) & ~7, (t.height + 7) & ~7, t.format);
    const u8 same = g_rng();
    for (u32 k = 0; k < size; ++k)
      ram[address + k] = flat ? same : g_rng();
    address += (size + 31) & ~31u;
    s_textures.push_back(t);
  }
  const auto tmem = TexDecoder_GetTmemSpan();
  for (size_t i = 0x80000; i < 0x90000; ++i)
    tmem[i] = g_rng();
}

static void SetTextureRegisters(int texmap, const Texture& t)
{
  TexImage0 image0{};
  image0.width = t.width - 1;
  image0.height = t.height - 1;
  image0.format = t.format;
  TexImage3 image3{};
  image3.image_base = t.address >> 5;
  TexMode0 mode0{};
  mode0.wrap_s = static_cast<WrapMode>(R(3));
  mode0.wrap_t = static_cast<WrapMode>(R(3));
  mode0.mag_filter = Chance(50) ? FilterMode::Linear : FilterMode::Near;
  mode0.min_filter = Chance(50) ? FilterMode::Linear : FilterMode::Near;
  TexTLUT tlut{};
  tlut.tmem_offset = 0x400 + R(16) * 8;
  tlut.tlut_format = static_cast<TLUTFormat>(R(3));
  const u32 bank = texmap < 4 ? 0x80 + texmap : 0xA0 + texmap - 4;
  Bp()[bank] = mode0.hex;
  Bp()[bank + 0x04] = 0;
  Bp()[bank + 0x08] = image0.hex;
  Bp()[bank + 0x0C] = 0;
  Bp()[bank + 0x10] = 0;
  Bp()[bank + 0x14] = image3.hex;
  Bp()[bank + 0x18] = tlut.hex;
}

// What the pixels go through. The rest of the state comes from MakeState().
static void MakePixelState()
{
  bpmem.genMode.numtexgens = u32(xfmem.numTexGen.numTexGens);
  bpmem.genMode.numcolchans = u32(xfmem.numChan.numColorChans);
  bpmem.genMode.numtevstages = Chance(70) ? R(2) : R(5);
  bpmem.genMode.cull_mode = static_cast<CullMode>(Chance(97) ? R(3) : 3);
  for (int i = 0; i < 8; ++i)
  {
    TwoTevStageOrders order{};
    order.texmap_even = R(Chance(80) ? 2 : 8);
    order.texcoord_even = R(std::max<u32>(1, Chance(90) ? u32(xfmem.numTexGen.numTexGens) : 8));
    order.enable_tex_even = Chance(75);
    order.colorchan_even = static_cast<RasColorChan>(Chance(80) ? R(2) : 7);
    order.texmap_odd = R(Chance(80) ? 2 : 8);
    order.texcoord_odd = R(std::max<u32>(1, Chance(90) ? u32(xfmem.numTexGen.numTexGens) : 8));
    order.enable_tex_odd = Chance(75);
    order.colorchan_odd = static_cast<RasColorChan>(Chance(80) ? R(2) : 7);
    bpmem.tevorders[i].hex = order.hex;
    bpmem.tevksel.ksel[i].hex = Chance(50) ? g_rng() & 0xFFFFF0 : 0;
    // The usual swap tables: r g b a in the first one.
    const u32 swap = i == 0 ? 0x4 : i == 1 ? 0xE : (Chance(80) ? (i & 1 ? 0xE : 0x4) : R(16));
    bpmem.tevksel.ksel[i].hex |= swap;
  }
  for (int i = 0; i < 16; ++i)
  {
    TevStageCombiner::ColorCombiner cc{};
    cc.hex = g_rng() & 0xFFFF;
    cc.bias = static_cast<TevBias>(Chance(80) ? 0 : R(3));
    cc.scale = static_cast<TevScale>(Chance(80) ? 0 : R(4));
    cc.clamp = true;
    cc.dest = static_cast<TevOutput>(Chance(80) ? 0 : R(4));
    TevStageCombiner::AlphaCombiner ac{};
    ac.hex = (g_rng() & 0xFFF) << 4;
    ac.bias = static_cast<TevBias>(Chance(80) ? 0 : R(3));
    ac.scale = static_cast<TevScale>(Chance(80) ? 0 : R(4));
    ac.clamp = true;
    ac.dest = static_cast<TevOutput>(Chance(80) ? 0 : R(4));
    bpmem.combiners[i].colorC.hex = cc.hex;
    bpmem.combiners[i].alphaC.hex = ac.hex;
  }
  BlendMode blend{};
  blend.blend_enable = Chance(40);
  blend.logic_op_enable = Chance(5);
  blend.color_update = Chance(95);
  blend.alpha_update = Chance(80);
  blend.dst_factor = static_cast<DstBlendFactor>(R(8));
  blend.src_factor = static_cast<SrcBlendFactor>(R(8));
  blend.subtract = Chance(5);
  blend.logic_mode = static_cast<LogicOp>(R(16));
  bpmem.blendmode.hex = blend.hex;
  bpmem.dstalpha.hex = 0;
  bpmem.dstalpha.enable = Chance(30);
  bpmem.dstalpha.alpha = Chance(40) ? 0 : R(256);
  ZMode zmode{};
  zmode.test_enable = Chance(85);
  zmode.func = Chance(70) ? CompareMode::LEqual : static_cast<CompareMode>(R(8));
  zmode.update_enable = Chance(80);
  bpmem.zmode.hex = zmode.hex;
  AlphaTest alpha{};
  alpha.comp0 = Chance(50) ? CompareMode::Always : static_cast<CompareMode>(R(8));
  alpha.comp1 = Chance(80) ? CompareMode::Always : static_cast<CompareMode>(R(8));
  alpha.ref0 = R(256);
  alpha.ref1 = R(256);
  alpha.logic = static_cast<AlphaTestOp>(Chance(80) ? 0 : R(4));
  bpmem.alpha_test.hex = alpha.hex;
  bpmem.zcontrol.pixel_format = Chance(60) ? PixelFormat::RGB8_Z24 : PixelFormat::RGBA6_Z24;
  bpmem.zcontrol.early_ztest = Chance(30);
  bpmem.ztex1.hex = Chance(50) ? 0 : g_rng() & 0xFFFFFF;
  bpmem.ztex2.hex = Chance(60) ? 0 : R(3) | R(3) << 2;

  const bool whole = Chance(60);
  const u32 x0 = whole ? 0 : R(300), y0 = whole ? 0 : R(250);
  const u32 x1 = whole ? 639 : x0 + R(640 - x0), y1 = whole ? 527 : y0 + R(528 - y0);
  bpmem.scissorTL.x = 342 + x0;
  bpmem.scissorTL.y = 342 + y0;
  bpmem.scissorBR.x = 342 + x1;
  bpmem.scissorBR.y = 342 + y1;
  bpmem.scissorOffset.x = 171;
  bpmem.scissorOffset.y = 171;
  for (int i = 0; i < 8; ++i)
    SetTextureRegisters(i, s_textures[R(s_textures.size())]);

  auto& constants = s_pixel_shader_manager->constants;
  for (int i = 0; i < 4; ++i)
  {
    for (int c = 0; c < 4; ++c)
    {
      constants.colors[i][c] = R(256);
      constants.kcolors[i][c] = R(256);
    }
  }
}

// ---- Drawing the way Dolphin's software renderer does ----

// A vertex was behind the eye, or beyond the near or far plane.
static bool g_depth_clipped;
// Whether textures are at slightly other places on purpose: the renderer divides coordinates by q
// at the vertices, and by w at the ends of a line, instead of at each pixel.
static bool g_textures_differ;

static void DrawWithDolphin(const Case& c)
{
  g_depth_clipped = false;
  if (bpmem.genMode.cull_mode == CullMode::All && c.primitive < Primitive::GX_DRAW_LINES)
    return;
  VertexLoader loader(c.desc, c.vat);
  const auto& decl = loader.m_native_vtx_decl;
  std::vector<u8> native(c.count * decl.stride + 256);
  const u32 loaded = loader.RunVertices(c.fifo.data(), native.data(), c.count);
  std::vector<OutputVertexData> out(loaded);
  for (u32 i = 0; i < loaded; ++i)
  {
    InputVertexData in;
    ParseVertex(&in, native.data() + i * decl.stride, decl);
    std::memset(static_cast<void*>(&out[i]), 0, sizeof(out[i]));
    TransformUnit::TransformPosition(&in, &out[i]);
    TransformUnit::TransformNormal(&in, &out[i]);
    TransformUnit::TransformColor(&in, &out[i]);
    TransformUnit::TransformTexCoord(&in, &out[i]);
    const auto& p = out[i].projectedPosition;
    g_depth_clipped |= !(p.w > 1e-6f && p.z <= 0 && p.z >= -p.w);
  }
  g_textures_differ = false;
  const auto is_same = [](float a, float b, float tolerance) {
    return std::fabs(a - b) <= tolerance * std::fabs(b);
  };
  for (const OutputVertexData& v : out)
  {
    for (int unit = 0; unit < c.needs.num_units; ++unit)
    {
      const u32 coord = c.needs.coord[unit];
      if (coord < xfmem.numTexGen.numTexGens)
        g_textures_differ |= !is_same(v.texCoords[coord].z, out[0].texCoords[coord].z, 1e-4f);
    }
    if (c.primitive == Primitive::GX_DRAW_LINES || c.primitive == Primitive::GX_DRAW_LINE_STRIP)
      g_textures_differ |= !is_same(v.projectedPosition.w, out[0].projectedPosition.w, 1e-3f);
  }
  static u16 indices[65536 * 3];
  static IndexGenerator generator;
  static bool initialised = false;
  if (!initialised)
  {
    generator.Init();
    Clipper::Init();
    initialised = true;
  }
  generator.Start(indices);
  generator.AddIndices(c.primitive, loaded);
  g_triangles.clear();
  const u32 n = generator.GetIndexLen();
  const auto copy = [&](u32 i) { return out[indices[i]]; };
  if (c.primitive < Primitive::GX_DRAW_LINES)
  {
    for (u32 i = 0; i + 3 <= n; i += 3)
    {
      OutputVertexData v[3] = {copy(i), copy(i + 1), copy(i + 2)};
      Clipper::ProcessTriangle(&v[0], &v[1], &v[2]);
    }
  }
  else if (c.primitive == Primitive::GX_DRAW_POINTS)
  {
    for (u32 i = 0; i < n; ++i)
    {
      OutputVertexData v = copy(i);
      Clipper::ProcessPoint(&v);
    }
  }
  else
  {
    for (u32 i = 0; i + 2 <= n; i += 2)
    {
      OutputVertexData v[2] = {copy(i), copy(i + 1)};
      Clipper::ProcessLine(&v[0], &v[1]);
    }
  }
  SW::CTRGPU::BeginBatch();
  for (const RefTriangle& t : g_triangles)
    SW::CTRGPU::AddTriangle(&t.v[0], &t.v[1], &t.v[2]);
  SW::CTRGPU::EndBatch();
}

// An index with all bits set stands for a vertex that isn't there. Those after it belong to other
// triangles or lines then, and to others again if the draw is split.
static bool HasMissingVertex(const Case& c, u32 stride)
{
  const VertexComponentFormat mode = c.desc.low.Position;
  if (!IsIndexed(mode))
    return false;
  const u32 matrix_indices = std::popcount(c.desc.low.Hex & 0x1FF);  // a byte for each
  for (u32 i = 0; i < c.count; ++i)
  {
    const u8* const index = c.fifo.data() + i * stride + matrix_indices;
    if (index[0] == 0xFF && (mode == VertexComponentFormat::Index8 || index[1] == 0xFF))
      return true;
  }
  return false;
}

// The renderer knows a format by its loader. Loaders stay where they are.
static const VertexLoader& GetLoader(const Case& c)
{
  static std::map<std::vector<u32>, std::unique_ptr<VertexLoader>> loaders;
  const std::vector<u32> key = {c.desc.low.Hex, c.desc.high.Hex, c.vat.g0.Hex, c.vat.g1.Hex,
                                c.vat.g2.Hex};
  auto& loader = loaders[key];
  if (!loader)
    loader = std::make_unique<VertexLoader>(c.desc, c.vat);
  return *loader;
}

static void DrawWithGpu(const Case& c)
{
  const VertexLoader& loader = GetLoader(c);
  // As draw commands that follow each other: an empty one, the vertices in one or two parts, and
  // one that is too small to draw anything.
  static std::vector<u8> fifo;
  fifo.clear();
  DirectDraw::Draws draws{};
  const u32 stride = loader.m_vertex_size;
  const auto put = [&](u32 first, u32 count) {
    fifo.push_back(u8(0x80 | u32(c.primitive) << 3));
    fifo.push_back(u8(count >> 8));
    fifo.push_back(u8(count));
    fifo.insert(fifo.end(), c.fifo.data() + first * stride,
                c.fifo.data() + (first + count) * stride);
    ++draws.num_draws;
    draws.num_vertices += count;
  };
  const u32 kind = HasMissingVertex(c, stride) ? 0 : c.fifo[0] % 4;
  static constexpr u32 STEPS[8] = {4, 4, 3, 0, 0, 2, 0, 1};
  const u32 step = STEPS[u32(c.primitive)];
  const u32 part = step != 0 && kind != 0 ? c.count / step / 2 * step : 0;
  if (kind == 1)
    put(0, 0);
  if (part != 0)
    put(0, part);
  put(part, c.count - part);
  if (kind == 2 && c.primitive < Primitive::GX_DRAW_LINES)
    put(0, std::min(c.count, 2u));
  const size_t size = fifo.size();
  fifo.resize(size + 32);
  draws.begin = fifo.data();
  draws.end = fifo.data() + size;
  DirectDraw::s_draw(loader, c.desc, c.vat, draws);
}

// ---- Tests ----

static bool Start(bool gpu_vertices)
{
  SW::CTRGPU::Shutdown();
  Config::GFX_SW_GPU_VERTICES = gpu_vertices;
  pica::ResetStats();
  if (!SW::CTRGPU::IsActive() || (DirectDraw::s_draw != nullptr) != gpu_vertices)
  {
    printf("the renderer didn't start as it should\n");
    return false;
  }
  return pica::g_errors == 0;
}

static int TestSelf()
{
  // If the test of a shader fails, the renderer goes on without it, and says so in the log.
  const bool ok = Start(true) && g_logged_errors == 0;
  printf("self test %s: %u lists, %u command words, %u draws, %u errors (%u in the log)\n",
         ok ? "passed" : "FAILED", pica::g_lists, pica::g_command_words, pica::g_draws,
         pica::g_errors, g_logged_errors);
  return !ok;
}

// Lets the GPU get stuck at each draw of the self test, and checks that everything goes on after
// it.
static int TestWatchdog()
{
  using namespace SW::CTRGPU;
  int failed = 0;
  const auto check = [&](bool ok, const char* what) {
    if (!ok)
      printf("FAILED: %s\n", what);
    failed += !ok;
  };
  const auto wait = [](u32 seconds) {
    for (u32 i = 0; i < seconds * 120; ++i)
      gspWaitForAnyEvent();
  };
  if (!Start(true))
    return 1;
  const u32 num_draws = pica::g_draws;
  u32 hangs = 0;
  for (u32 draw = 1; draw <= 12; ++draw)
  {
    wait(20);
    pica::g_hang_at_draw = draw;
    const u32 resets = pica::g_resets;
    check(!TestDraws(), "a picture with a hang isn't complete");
    check(pica::g_resets > resets, "reset");
    hangs += pica::g_resets - resets;
    pica::g_hang_at_draw = 0;
    check(IsActive() && DirectDraw::s_draw, "still running");
    check(TestDraws(), "the next picture is right");
    check(pica::g_errors == 0, "no errors");
  }
  // The end of a list that nobody notices: no reset.
  wait(20);
  const u32 resets = pica::g_resets, restarts = pica::g_restarts;
  pica::g_lose_interrupt = true;
  TestDraws();
  check(pica::g_resets == resets && pica::g_restarts == restarts + 1, "lost interrupt");
  check(TestDraws(), "the next picture after a lost interrupt");

  // Again and again: first without the vertex path, then without the GPU.
  wait(20);
  pica::g_hang_at_draw = 1;
  for (int i = 0; i < 10 && DirectDraw::s_draw; ++i)
    TestDraws();
  check(!DirectDraw::s_draw && IsActive() && !IsDrawingVertices(), "no more vertices");
  for (int i = 0; i < 10 && IsActive(); ++i)
    TestDraws();
  check(!IsActive() && !IsRunning(), "no more GPU");
  pica::g_hang_at_draw = 0;
  // What is still being drawn goes nowhere.
  const u32 lists = pica::g_lists;
  for (int i = 0; i < 200; ++i)
    TestDraws();
  check(pica::g_lists == lists, "no more lists");
  Shutdown();
  check(!IsActive(), "it stays off");
  check(pica::g_errors == 0, "no errors at the end");
  printf(
      "watchdog: %d checks failed; %u draws in the self test, %u hangs, %u resets, %u restarts\n",
      failed, num_draws, hangs, pica::g_resets, pica::g_restarts);
  return failed != 0;
}

// The same with a GPU that no reset helps, and without Luma3DS.
static int TestBrokenGpu()
{
  using namespace SW::CTRGPU;
  if (!Start(true))
    return 1;
  if (getenv("STOCK"))
    pica::g_has_supervisor = false;
  else
    pica::g_broken = true;
  pica::g_hang_at_draw = 3;
  TestDraws();
  const bool ok = !IsActive() && !DirectDraw::s_draw;
  TestDraws();
  Shutdown();
  printf("broken GPU: %s, %u errors\n", ok ? "the renderer stopped" : "FAILED", pica::g_errors);
  return !ok || pica::g_errors != 0;
}

struct BpRange
{
  u32 start, count, step;
};
static constexpr BpRange BP_RANGES[] = {
    {0x00, 1, 1},  {0x20, 2, 2},  {0x22, 1, 1}, {0x28, 8, 1},  {0x30, 16, 1},
    {0x40, 1, 1},  {0x41, 3, 1},  {0x59, 1, 1}, {0x80, 28, 1}, {0xA0, 28, 1},
    {0xC0, 32, 1}, {0xC0, 32, 2}, {0xF3, 1, 1}, {0xF4, 2, 1},  {0xF6, 8, 1},
};
struct XfRange
{
  u32 start, words, step;
};
static constexpr XfRange XF_MEMORY_RANGES[] = {
    {0x000, 0x100, 4}, {0x000, 0x100, 12}, {0x400, 0x60, 9}, {0x500, 0x100, 12}, {0x600, 0x80, 16},
};
static constexpr XfRange XF_REGISTER_RANGES[] = {
    {0x1009, 1, 1}, {0x100a, 8, 1}, {0x1012, 1, 1}, {0x1018, 2, 1}, {0x1018, 2, 2},
    {0x101a, 6, 6}, {0x1020, 7, 7}, {0x103f, 1, 1}, {0x1040, 8, 1}, {0x1050, 8, 1},
};

struct SavedState
{
  XFMemory xf;
  BPMemory bp;
  PixelShaderConstants constants;
  void Save()
  {
    std::memcpy(static_cast<void*>(&xf), &xfmem, sizeof(xf));
    std::memcpy(static_cast<void*>(&bp), &bpmem, sizeof(bp));
    constants = s_pixel_shader_manager->constants;
  }
};

// Copies some registers from another state, and notes it like the FIFO does.
static void ChangeSomething(const SavedState& other)
{
  const int kind = R(10);
  if (kind < 2)
  {
    const XfRange r = XF_MEMORY_RANGES[R(std::size(XF_MEMORY_RANGES))];
    const u32 start = r.start + R(r.words / r.step) * r.step;
    std::memcpy(reinterpret_cast<u32*>(&xfmem) + start,
                reinterpret_cast<const u32*>(&other.xf) + start, r.step * 4);
    DirectDraw::OnXFMemoryWrite(start, r.step);
  }
  else if (kind < 4)
  {
    const XfRange r = XF_REGISTER_RANGES[R(std::size(XF_REGISTER_RANGES))];
    const u32 start = r.start + R(r.words / r.step) * r.step;
    std::memcpy(reinterpret_cast<u32*>(&xfmem) + start,
                reinterpret_cast<const u32*>(&other.xf) + start, r.step * 4);
    for (u32 i = 0; i < r.step; ++i)
      DirectDraw::OnXFRegisterWrite(start + i);
  }
  else if (kind < 9)
  {
    const BpRange r = BP_RANGES[R(std::size(BP_RANGES))];
    const u32 start = r.start + R(r.count / r.step) * r.step;
    for (u32 i = start; i < start + r.step; ++i)
    {
      Bp()[i] = reinterpret_cast<const u32*>(&other.bp)[i];
      DirectDraw::OnBPWrite(i);
    }
  }
  else
  {
    const int i = R(4);
    auto& constants = s_pixel_shader_manager->constants;
    if (Chance(50))
      constants.colors[i] = other.constants.colors[i];
    else
      constants.kcolors[i] = other.constants.kcolors[i];
    DirectDraw::OnBPWrite(0xE0 + i * 2);
    DirectDraw::OnBPWrite(0xE1 + i * 2);
  }
}

// The game loads two matrices: the one for positions, and after a draw that nobody can see, some
// other one.
static void ChangeMatricesUnseen(const SavedState& other, const Case& c)
{
  const auto load_matrix = [&other](u32 row) {
    std::memcpy(&xfmem.posMatrices[row * 4], &other.xf.posMatrices[row * 4], 3 * 4 * sizeof(float));
    DirectDraw::OnXFMemoryWrite(row * 4, 3 * 4);
  };
  const auto set_cull_mode = [](CullMode mode) {
    bpmem.genMode.cull_mode = mode;
    DirectDraw::OnBPWrite(BPMEM_GENMODE);
  };
  load_matrix(std::min<u32>(xfmem.MatrixIndexA.PosNormalMtxIdx, 61));
  const CullMode cull_mode = bpmem.genMode.cull_mode;
  set_cull_mode(CullMode::All);
  DrawWithGpu(c);
  set_cull_mode(cull_mode);
  load_matrix(R(20) * 3);
}

// Fills the picture with a colour and with the farthest depth.
static void ClearAll()
{
  SW::CTRGPU::ClearEfb(MathUtil::Rectangle<int>(0, 0, 640, 528), true, true, true, 0x80204060,
                       0xFFFFFF);
}

static u32 HashTexture(const pica::PixelState& s, int unit)
{
  static const u32 DIM[3] = {0x82, 0x92, 0x9A}, ADDR[3] = {0x85, 0x95, 0x9D},
                   TYPE[3] = {0x8E, 0x96, 0x9E};
  const u32 pa = s[ADDR[unit]] << 3;
  // What is in VRAM changes with each draw: there, only the size counts.
  if (pa < 0x20000000)
  {
    if (!getenv("VRAM"))
      return s[DIM[unit]];
    const u32* const p = pica::Vram(pa - 0x18000000);
    u32 hash = 1;
    for (u32 i = 0; i < (s[DIM[unit]] & 0x7FF) * (s[DIM[unit]] >> 16); ++i)
      hash = (hash ^ p[i]) * 0x9E3779B1u;
    return hash;
  }
  static const u32 BITS[16] = {32, 24, 16, 16, 16, 16, 16, 8, 8, 8, 4, 4, 4, 8, 0, 0};
  const u32 size = (s[DIM[unit]] & 0x7FF) * (s[DIM[unit]] >> 16) * BITS[s[TYPE[unit]] & 15] / 32;
  // Nothing changes while a list runs.
  static std::map<std::array<u32, 3>, u32> known;
  static u32 list = 0;
  if (list != pica::g_list_id)
    known.clear();
  list = pica::g_list_id;
  const auto [it, added] = known.try_emplace({pa, size, s[TYPE[unit]]}, 1);
  if (added)
  {
    const u32* const p = reinterpret_cast<const u32*>(pa - 0x20000000 + 0x30000000);
    for (u32 i = 0; i < size; ++i)
      it->second = (it->second ^ p[i]) * 0x9E3779B1u;
  }
  return it->second;
}

struct RunResult
{
  std::vector<pica::Triangle> triangles;
  std::vector<pica::PixelState> states;
  std::vector<u32> color, depth, screen;
  u32 pica_draws, bending_draws, lists, words, parts;
};

// The registers that must be the same, with the differences that don't matter taken out.
static void Normalize(pica::PixelState& s)
{
  static const u32 ADDR[3] = {0x85, 0x95, 0x9D};
  for (int unit = 0; unit < 3; ++unit)
    s[ADDR[unit]] = HashTexture(s, unit);
  s[0x80] &= ~(1u << 16);  // clears the texture cache
  s[0x63] = 0;
  s[0x110] = s[0x111] = 0;
  // Blending or a logic operation: the other one's register doesn't count.
  s[s[0x100] & 0x100 ? 0x102 : 0x101] = 0;
  if (s[0x65] == 0)
    s[0x66] = s[0x67] = 0;  // the scissor is off
  s[0x61] = s[0x62] = s[0x6A] = 0;
  // Copies go to textures that are wherever there was room.
  if ((s[0x11E] & 0x7FF) != u32(SW::CTRGPU::GetTargetWidth()))
    s[0x11D] = 0;
}

// Plays a random sequence of register writes and draws. `fresh`: everything is set again for each
// draw.
// Numbers that a mistake (the game's or the emulator's) can put anywhere: not a number, infinite or
// so large that the GPU can't have them.
static u32 BadNumber()
{
  static constexpr u32 NUMBERS[] = {0x7FC00000, 0xFFC00000, 0x7F800001, 0xFFFFFFFF, 0x7F800000,
                                    0xFF800000, 0x7F7FFFFF, 0xFF7FFFFF, 0x5F800000, 0xDF800000,
                                    0x5F000000, 0xDEFFFFFF, 0x5E800000, 0x5E7FFFFF, 0xDE800001,
                                    0x7149F2CA, 0xF149F2CA, 0x00000001, 0x807FFFFF, 0x80000000};
  return Chance(20) ? static_cast<u32>(g_rng()) : NUMBERS[R(std::size(NUMBERS))];
}

static u32 s_bad_numbers = 0;  // How often something gets one, in percent.

static void SpoilSomething(Case& c)
{
  const int kind = R(8);
  if (kind < 4)
  {
    static constexpr XfRange RANGES[] = {
        {0x000, 0x100, 1}, {0x400, 0x60, 1}, {0x500, 0x100, 1}, {0x600, 0x80, 1}};
    const XfRange r = RANGES[R(std::size(RANGES))];
    // (Of a light, the first four words aren't numbers of that kind.)
    const u32 start = r.start + R(r.words);
    if (r.start == 0x600 && (start & 15) < 4)
      return;
    reinterpret_cast<u32*>(&xfmem)[start] = BadNumber();
    DirectDraw::OnXFMemoryWrite(start, 1);
  }
  else if (kind < 5)
  {
    const u32 start = Chance(50) ? 0x101a + R(6) : 0x1020 + R(6);
    reinterpret_cast<u32*>(&xfmem)[start] = BadNumber();
    DirectDraw::OnXFRegisterWrite(start);
  }
  else if (kind < 7)
  {
    // One that vertices can really have: they use the first 40 or 700 elements.
    const u32 array = R(12), stride = g_main_cp_state.array_strides[static_cast<CPArray>(array)];
    u8* const p = g_arrays + array * ARRAY_SIZE + R(40) * stride + R(3) * 4;
    const u32 value = Common::swap32(BadNumber());
    std::memcpy(p, &value, 4);
  }
  else if (c.fifo.size() > 8)
  {
    const u32 value = Common::swap32(BadNumber());
    std::memcpy(c.fifo.data() + R(c.fifo.size() - 4), &value, 4);
  }
}

// For textures if not `fresh`, in bytes (0: more than enough). Then, draws use many more of them,
// and nothing changes them in RAM: the renderer notices that a bit later for those it still has
// than for those it has thrown out.
static u32 s_texture_room = 0;

// When the GPU does its work, and how small the parts can be that it gets.
struct GpuTiming
{
  pica::Timing timing = pica::Timing::Late;
  u32 min_part_size = 0x2000;
};
// Another one each time.
static GpuTiming GetTiming(u32 id)
{
  static constexpr u32 SIZES[] = {1, 0x100, 0x400, 0x2000, 0x40};
  return {static_cast<pica::Timing>(id % 4), SIZES[id / 4 % 5]};
}

// How often the user opens the HOME Menu, in percent of the steps.
static u32 s_visits = 0;
static u32 s_num_visits = 0;
// Where the GPU gets stuck (0: nowhere).
static u32 s_hang_after_draws = 0;
// When another thread may open the HOME Menu.
static std::atomic<bool> s_is_playing = false;
static std::mutex s_visit_mutex;

static bool Play(u32 seed, bool fresh, bool pictures, RunResult* result, GpuTiming timing = {})
{
  g_rng.seed(seed);
  pica::SetTiming(timing.timing, seed);
  SW::CTRGPU::g_min_part_size = timing.min_part_size;
  const u32 parts = FrameSkip::s_gpu_parts;
  pica::g_draw = true;
  pica::LimitLinearMemory(0);
  if (!Start(true))
    return false;
  if (!fresh)
  {
    pica::LimitLinearMemory(s_texture_room);
    // Runs over soon. Then there's more, except with a limit: so that has to do for 300 lines.
    SW::CTRGPU::g_draw_memory.vertex_size = s_texture_room != 0 ? 0x18000 : 0x8000;
  }
  pica::g_draw = pictures;
  pica::ResetStats();
  if (pictures || getenv("VRAM"))
    std::memset(pica::Vram(0), 0, 6 << 20);
  u8* const ram = Core::System::GetInstance().GetMemory().m_ram;
  FrameSkip::s_max_skip = 0;
  FrameSkip::s_skipping = false;
  SW::CTRGPU::s_next_stamp = 0;
  std::memset(ram + 0x100000, 0, 0x200000);
  MakeTextures(Chance(50), s_texture_room != 0 ? 64 : 0);
  static SavedState other;
  Case c, unused;
  MakeCase(c);
  MakeState(unused);
  MakePixelState();
  other.Save();
  MakeState(unused);
  MakePixelState();
  DirectDraw::MarkAllDirty();
  for (auto* cache : {&VertexLoaderManager::normal_cache, &VertexLoaderManager::tangent_cache,
                      &VertexLoaderManager::binormal_cache})
    cache->fill(0.5f);
  ClearAll();
  // Describing pictures in the log mustn't change them.
  const bool reports = !fresh && getenv("REPORT");
  s_is_playing = true;
  pica::g_hang_after_draws = s_hang_after_draws;
  const int steps = 60;
  for (int step = 0; step < steps; ++step)
  {
    if (reports && !SW::CTRGPU::IsReportPending())
      SW::CTRGPU::RequestReport();
    if (Chance(15))
      MakeCase(c);
    for (int changes = Chance(50) ? 0 : R(4); changes > 0; --changes)
      ChangeSomething(other);
    if (Chance(5))
      ChangeMatricesUnseen(other, c);
    if (Chance(3) && s_texture_room == 0)
    {
      // The game changes a texture.
      const Texture& t = s_textures[R(s_textures.size())];
      ram[t.address + R(32)] ^= 0x55;
      DirectDraw::OnBPWrite(BPMEM_TEXINVALIDATE);
    }
    if (Chance(4))
    {
      const u32 x0 = R(300) * 2, y0 = R(200) * 2;
      SW::CTRGPU::ClearEfb(MathUtil::Rectangle<int>(x0, y0, x0 + R(300) + 2, y0 + R(100) + 2),
                           Chance(80), Chance(80), Chance(80), g_rng(), g_rng() & 0xFFFFFF);
    }
    if (Chance(5) && s_texture_room == 0)
    {
      const Texture& t = s_textures[R(s_textures.size())];
      FramebufferCopyResolvedData copy{};
      copy.source_data.dest_address = t.address;
      copy.source_data.dest_stride = 0x80;
      copy.source_data.src_rect = MathUtil::Rectangle<int>(0, 0, 32 + R(4) * 32, 64);
      copy.source_data.efbcopy_format = EFBCopyFormat::RGB565;
      copy.source_data.is_depth_format = Chance(20);
      copy.memory_format = TextureFormat::RGB565;
      copy.memory_width = copy.source_data.src_rect.GetWidth();
      copy.memory_height = 64;
      copy.bytes_per_row = 0x80;
      copy.num_blocks_y = 8;
      copy.covered_range = 0x400;
      g_ActiveConfig.bSkipEFBCopyToRam = true;
      SW::CTRGPU::CopyEfb(copy);
      DirectDraw::OnBPWrite(BPMEM_TX_SETMODE0);
    }
    if (Chance(5))
    {
      SW::CTRGPU::PresentEfb(MathUtil::Rectangle<int>(0, 0, 640, 480));
      DirectDraw::s_dirty |= DirectDraw::DIRTY_TEXTURES;
    }
    if (Chance(3))
      SW::CTRGPU::ReadbackEfb(MathUtil::Rectangle<int>(0, 0, 64, 64), Chance(50));
    if (fresh)
    {
      SW::CTRGPU::FlushPendingDraws();
      SW::CTRGPU::ForgetDrawState();
      SW::CTRGPU::SetScissor(nullptr);
      SW::CTRGPU::ResetState();
      SW::CTRGPU::g_context_changed = true;
    }
    while (Chance(s_bad_numbers))
      SpoilSomething(c);
    if (s_texture_room != 0)
    {
      for (int i = 0; i < 8; ++i)
        SetTextureRegisters(i, s_textures[R(s_textures.size())]);
      DirectDraw::OnBPWrite(BPMEM_TX_SETMODE0);
    }
    DrawWithGpu(c);
    pica::PassTime();
    if (Chance(s_visits))
    {
      pica::VisitHomeMenu();
      ++s_num_visits;
    }
  }
  SW::CTRGPU::SyncGpu();
  s_is_playing = false;
  const std::lock_guard visit_lock(s_visit_mutex);
  pica::SetTiming(pica::Timing::Late);
  result->parts = FrameSkip::s_gpu_parts - parts;
  result->triangles = std::move(pica::g_triangles);
  result->pica_draws = pica::g_draws;
  result->bending_draws = pica::g_bending_draws;
  result->lists = pica::g_lists;
  result->words = pica::g_command_words;
  result->states = std::move(pica::g_states);
  if (pictures)
  {
    const u32* const color = static_cast<const u32*>(SW::CTRGPU::GetEfbTexture().data);
    const u32* const depth = static_cast<const u32*>(SW::CTRGPU::GetDepthTexture().data);
    result->color.assign(color, color + GetNumPixels());
    result->depth.assign(depth, depth + GetNumPixels());
    result->screen = pica::g_screen;
  }
  return pica::g_errors == 0;
}

// The GPU gets stuck somewhere in a picture, or the user opens the HOME Menu, or both. What is
// missing in that picture doesn't matter, but the next one has to be right.
enum class Interruption
{
  Hang,
  HomeMenu,          // between two draws
  HomeMenuAnywhere,  // from another thread
  HangAndHomeMenu,
};
static int TestInterruptions(u32 cases, u32 seed)
{
  const char* const only = getenv("ONLY");
  u32 failed = 0, hangs = 0, visits = 0;
  u64 parts = 0;
  for (u32 id = only ? atoi(only) : 0; id < cases; ++id)
  {
    std::string what;
    const auto check = [&what](bool ok, const char* mistake) {
      if (!ok)
        what += std::string(what.empty() ? "" : ", ") + mistake;
    };
    const auto kind = static_cast<Interruption>(id / 4 % 4);
    GpuTiming timing = GetTiming(id / 2);
    std::thread home_menu;
    std::atomic<bool> stop = false;
    s_num_visits = 0;
    g_rng.seed(seed * 1000003 + id);
    const bool can_hang = kind == Interruption::Hang || kind == Interruption::HangAndHomeMenu;
    s_hang_after_draws = can_hang ? 1 + R(40) : 0;
    if (kind == Interruption::HomeMenu)
    {
      s_visits = 5;
    }
    else if (kind != Interruption::Hang)
    {
      timing.timing = pica::Timing::Thread;
      home_menu = std::thread([&stop, id] {
        for (std::minstd_rand rng(id + 1); !stop;)
        {
          std::this_thread::sleep_for(std::chrono::microseconds(rng() % 2000));
          const std::lock_guard lock(s_visit_mutex);
          if (!s_is_playing)
            continue;
          pica::VisitHomeMenu();
          ++s_num_visits;
        }
      });
    }
    const u32 resets = pica::g_resets;
    RunResult r;
    check(Play(seed * 1000003 + id, false, false, &r, timing), "errors");
    stop = true;
    if (home_menu.joinable())
      home_menu.join();
    const u32 num_resets = pica::g_resets - resets;
    check(num_resets == (can_hang && pica::g_hang_after_draws == 0), "number of resets");
    pica::g_hang_after_draws = s_hang_after_draws = 0;
    s_visits = 0;
    hangs += num_resets;
    visits += s_num_visits;
    parts += r.parts;
    // The self test's picture. It compares pixels.
    SW::CTRGPU::SyncGpu();
    pica::g_draw = true;
    SW::CTRGPU::g_min_part_size = 0x2000;
    check(SW::CTRGPU::IsActive() && DirectDraw::s_draw, "not running any more");
    const u32 logged_errors = g_logged_errors;
    check(SW::CTRGPU::TestDraws() && g_logged_errors == logged_errors, "the next picture is wrong");
    check(pica::g_errors == 0, "errors in the next picture");
    // And before the next game.
    SW::CTRGPU::Shutdown();
    pica::VisitHomeMenu();
    if (!what.empty() && failed++ < 8)
      printf("case %u: %s\n", id, what.c_str());
  }
  printf("interruptions: %u cases, %llu parts, %u hangs, %u visits to the HOME Menu, %u failed\n",
         cases, parts, hangs, visits, failed);
  return failed != 0;
}

// Returns what is different, if there is something.
static std::string Compare(const RunResult& first, const RunResult& second, bool pictures)
{
  if (first.triangles.size() != second.triangles.size())
  {
    const auto difference = std::ranges::mismatch(
        first.triangles, second.triangles, [](const pica::Triangle& a, const pica::Triangle& b) {
          return std::memcmp(a.v, b.v, sizeof(a.v)) == 0;
        });
    return fmt::format("number of triangles, another one from triangle {} on",
                       difference.in1 - first.triangles.begin());
  }
  for (size_t i = 0; i < first.triangles.size(); ++i)
  {
    const auto& a = first.triangles[i];
    const auto& b = second.triangles[i];
    if (std::memcmp(a.v, b.v, sizeof(a.v)) != 0)
    {
      std::string what = "triangle " + std::to_string(i) + " (float number: value/value)";
      const float* const x = reinterpret_cast<const float*>(a.v);
      const float* const y = reinterpret_cast<const float*>(b.v);
      for (size_t k = 0; k < sizeof(a.v) / 4; ++k)
      {
        if (std::memcmp(&x[k], &y[k], 4))
          what += fmt::format(" {}: {}/{}", k, x[k], y[k]);
      }
      return what;
    }
    const pica::PixelState& s = first.states[a.state];
    const pica::PixelState& t = second.states[b.state];
    if (s == t)
      continue;
    std::string what = "state of triangle " + std::to_string(i) + ":";
    for (u32 k = 0; k < 0x120; ++k)
    {
      if (s[k] != t[k])
        what += fmt::format(" {:03x}={:08x}/{:08x}", k, s[k], t[k]);
    }
    if (getenv("STAGES"))
    {
      static constexpr u32 STAGES[6] = {0xC0, 0xC8, 0xD0, 0xD8, 0xF0, 0xF8};
      for (const u32 stage : STAGES)
      {
        for (u32 k = 0; k < 5; ++k)
          what += fmt::format("{}{:08x}", k ? " " : "\n", s[stage + k]);
        for (u32 k = 0; k < 5; ++k)
          what += fmt::format("{}{:08x}", k ? " " : "  |  ", t[stage + k]);
      }
    }
    return what;
  }
  if (pictures && (first.color != second.color || first.depth != second.depth))
    return "picture";
  if (pictures && first.screen != second.screen)
    return "screen";
  return "";
}

static int TestState(u32 cases, u32 seed)
{
  const char* const only = getenv("ONLY");
  u32 failed = 0;
  u64 triangles = 0, bending = 0, draws[2] = {}, words[2] = {}, lists[2] = {};
  for (u32 id = only ? atoi(only) : 0; id < cases; ++id)
  {
    RunResult r[2];
    const bool pictures = id % 40 < 4 || id % 40 == 24;
    bool ok = Play(seed * 1000003 + id, true, pictures, &r[0]);
    ok &= Play(seed * 1000003 + id, false, pictures, &r[1], GetTiming(id));
    if (!ok)
    {
      printf("case %u: errors\n", id);
      ++failed;
      continue;
    }
    triangles += r[0].triangles.size();
    bending += r[1].bending_draws;
    for (int k = 0; k < 2; ++k)
      draws[k] += r[k].pica_draws, words[k] += r[k].words, lists[k] += r[k].lists;
    const std::string what = Compare(r[0], r[1], pictures);
    if (!what.empty())
    {
      if (failed++ < 8)
        printf("case %u: %s (%zu and %zu triangles)\n", id, what.c_str(), r[0].triangles.size(),
               r[1].triangles.size());
    }
  }
  printf("state: %u cases, %llu triangles, %u failed. Draws %llu -> %llu (%llu of models that bend)"
         ", command words %llu -> %llu, command lists %llu -> %llu\n",
         cases, triangles, failed, draws[0], draws[1], bending, words[0], words[1], lists[0],
         lists[1]);
  return failed != 0;
}

#include "scenes.inc"

// Whatever numbers a game has, the GPU only gets such that it can work with.
static int TestNumbers(u32 cases, u32 seed)
{
  u32 failed = 0;
  u64 triangles = 0, draws = 0, bending = 0;
  s_bad_numbers = 60;
  const char* const only = getenv("ONLY");
  for (u32 id = only ? atoi(only) : 0; id < cases; ++id)
  {
    RunResult r;
    if (!Play(seed * 1000003 + id, false, false, &r))
    {
      if (failed++ < 8)
        printf("case %u: errors\n", id);
    }
    triangles += r.triangles.size();
    draws += r.pica_draws;
    bending += r.bending_draws;
  }
  printf("numbers: %u cases, %llu draws (%llu of models that bend), %llu triangles, %u failed\n",
         cases, draws, bending, triangles, failed);
  return failed != 0;
}

struct Picture
{
  std::vector<u32> color, depth;
};
static Picture TakePicture()
{
  SW::CTRGPU::SyncGpu();
  Picture p;
  const u32* const color = static_cast<const u32*>(SW::CTRGPU::GetEfbTexture().data);
  const u32* const depth = static_cast<const u32*>(SW::CTRGPU::GetDepthTexture().data);
  p.color.assign(color, color + GetNumPixels());
  p.depth.assign(depth, depth + GetNumPixels());
  return p;
}

// The largest difference of two colours in one of the four channels.
static int GetDifference(u32 a, u32 b)
{
  int difference = 0;
  for (int shift = 0; shift < 32; shift += 8)
    difference = std::max(difference, std::abs(int((a >> shift) & 255) - int((b >> shift) & 255)));
  return difference;
}

// Draws the same with both ways, and compares the pixels.
static int TestCompare(u32 cases, u32 seed, u32 show)
{
  pica::g_record = false;
  pica::g_draw = true;
  if (!Start(true))
    return 1;
  ClearAll();
  const Picture cleared = TakePicture();
  u32 failed = 0, shown = 0;
  u32 clipped = 0, num_compare_colors = 0;
  u64 covered = 0, other_color = 0, other_depth = 0, other_shape = 0;
  double worst = 0;
  const char* const only = getenv("ONLY");
  for (u32 id = only ? atoi(only) : 0; id < cases; ++id)
  {
    g_rng.seed(seed * 1000003 + id);
    const bool smooth = Chance(50);
    MakeTextures(true);
    if (smooth)
    {
      // Without noise, small differences of the coordinates don't show.
      u8* const ram = Core::System::GetInstance().GetMemory().m_ram;
      for (Texture& t : s_textures)
      {
        t.format = TextureFormat::I8;
        t.width = t.height = 64;
        for (u32 k = 0; k < 64 * 64; ++k)
        {
          const u32 x = (k / 32 % 8) * 8 + k % 8, y = k / 256 * 4 + k / 8 % 4;
          ram[t.address + k] = 64 + x + y;
        }
      }
    }
    Case c;
    MakeCase(c);
    MakeState(c);
    MakePixelState();
    bpmem.ztex2.hex = 0;  // (there's another test for that)
    if (Chance(80))
    {
      // Everything between the near and the far plane.
      for (int i = 0; i < 30; i += 3)
      {
        float* const row = &xfmem.posMatrices[(i + 2) * 4];
        for (int k = 0; k < 3; ++k)
          row[k] *= 0.1f;
        row[3] = F(-400, -300);
      }
      float* const p = xfmem.projection.rawProjection.data();
      if (xfmem.projection.type == ProjectionType::Perspective)
      {
        const float n = F(1, 50), far = F(1000, 10000);
        p[4] = -n / (far - n);
        p[5] = -far * n / (far - n);
      }
      else
      {
        p[4] = -1 / F(900, 2000);
        p[5] = -0.8f;
      }
    }
    // Triangles are cut off at the edge of the viewport. Where that is in the middle of a pixel,
    // the two renderers may differ, so either there are only whole ones, or the scissor is inside.
    if (c.primitive < Primitive::GX_DRAW_LINES && R(2) == 0)
    {
      auto& vp = xfmem.viewport;
      const auto round_edges = [](float* center, float* half_size, float offset) {
        const float half = std::max(std::round(std::fabs(*half_size) / 2), 1.0f) * 2;
        *center = std::round((*center - offset - half) / 2) * 2 + offset + half;
        *half_size = std::copysign(half, *half_size);
      };
      round_edges(&vp.xOrig, &vp.wd, 342);
      round_edges(&vp.yOrig, &vp.ht, 342);
      bpmem.scissorTL.x = bpmem.scissorTL.y = 342;
      bpmem.scissorBR.x = 342 + EFB_WIDTH - 1;
      bpmem.scissorBR.y = 342 + EFB_HEIGHT - 1;
    }
    else
    {
      const auto& vp = xfmem.viewport;
      // It cuts lines off before it makes them wider.
      const float margin =
          c.primitive >= Primitive::GX_DRAW_LINES ? bpmem.lineptwidth.linesize / 6.0f : 0.0f;
      const float left = vp.xOrig - vp.wd + margin, right = vp.xOrig + vp.wd - margin;
      const float top = vp.yOrig - std::fabs(vp.ht) + margin;
      const float bottom = vp.yOrig + std::fabs(vp.ht) - margin;
      const auto even = [](float v, float lowest, float highest) {
        return u32(std::clamp(v, lowest, highest)) & ~1u;
      };
      bpmem.scissorTL.x = even(left + 2, 342, 980);
      bpmem.scissorTL.y = even(top + 2, 342, 868);
      bpmem.scissorBR.x = even(right - 1, 344, 982) - 1;
      bpmem.scissorBR.y = even(bottom - 1, 344, 870) - 1;
    }
    // Only the last triangle at each place counts, whatever else there is.
    bpmem.blendmode.blend_enable = false;
    bpmem.blendmode.logic_op_enable = false;
    if (smooth)
    {
      // Where triangles are in the same plane, rounding would decide which one of them shows.
      bpmem.zmode.func = CompareMode::Always;
    }
    else
    {
      // Noise only shows whether anything is there.
      bpmem.genMode.numtevstages = 0;
      bpmem.alpha_test.comp0 = bpmem.alpha_test.comp1 = CompareMode::Always;
    }
    for (int i = 0; i < 8; ++i)
    {
      const u32 bank = i < 4 ? 0x80 + i : 0xA0 + i - 4;
      if (smooth)
      {
        // Repeats have an edge in the middle of a triangle.
        Bp()[bank] = (Bp()[bank] & ~15u) | (R(2) * 2) | (R(2) * 8);
      }
    }
    const std::array<float, 4> start = {0.5f, 0.5f, 0.5f, 0.5f};
    if (getenv("NOCULL"))
      bpmem.genMode.cull_mode = CullMode::None;
    Picture p[2];
    if (getenv("INFO"))
    {
      const auto& vp = xfmem.viewport;
      printf("  viewport %g %g size %g %g depth %g..%g projection %d: %g %g %g %g %g %g; scissor "
             "%u..%u %u..%u\n",
             vp.xOrig, vp.yOrig, vp.wd, vp.ht, vp.farZ - vp.zRange, vp.farZ,
             int(xfmem.projection.type), xfmem.projection.rawProjection[0],
             xfmem.projection.rawProjection[1], xfmem.projection.rawProjection[2],
             xfmem.projection.rawProjection[3], xfmem.projection.rawProjection[4],
             xfmem.projection.rawProjection[5], u32(bpmem.scissorTL.x), u32(bpmem.scissorBR.x),
             u32(bpmem.scissorTL.y), u32(bpmem.scissorBR.y));
      for (int i = 0; i < 8; ++i)
      {
        const auto& t = xfmem.texMtxInfo[i];
        printf("  coord %d: projection %d form %d type %d row %d; scale %u %u\n", i,
               int(t.projection.Value()), int(t.inputform.Value()), int(t.texgentype.Value()),
               int(t.sourcerow.Value()), u32(bpmem.texcoords[i].s.scale_minus_1) + 1,
               u32(bpmem.texcoords[i].t.scale_minus_1) + 1);
      }
      pica::g_record = true;
      pica::g_triangles.clear();
    }
    for (int k = 0; k < 2; ++k)
    {
      VertexLoaderManager::normal_cache = VertexLoaderManager::tangent_cache =
          VertexLoaderManager::binormal_cache = start;
      SW::CTRGPU::ReleaseDraws();
      DirectDraw::MarkAllDirty();
      ClearAll();
      if (k == 0)
        DrawWithDolphin(c);
      else
        DrawWithGpu(c);
      p[k] = TakePicture();
      if (getenv("INFO"))
      {
        printf("  path %d: %zu triangles\n", k, pica::g_triangles.size());
        for (size_t i = 2; i < std::min<size_t>(pica::g_triangles.size(), 2 + atoi(getenv("INFO")));
             ++i)
        {
          for (const auto& v : pica::g_triangles[i].v)
          {
            const float w = v.pos[3];
            printf("   (%8.2f %8.2f %9.6f w %9.4g uv %g %g rgba %.1f %.1f %.1f %.1f)",
                   (v.pos[0] / w + 1) * 256, (1 - v.pos[1] / w) * 256, -v.pos[2] / w, w,
                   v.tex[0][0], v.tex[0][1], v.color[0] * 255, v.color[1] * 255, v.color[2] * 255,
                   v.color[3] * 255);
          }
          printf("\n");
        }
        pica::g_triangles.clear();
      }
    }
    // The software renderer has its own idea of what to do then.
    if (g_depth_clipped)
    {
      ++clipped;
      continue;
    }
    const bool compare_colors = smooth && !g_textures_differ;
    num_compare_colors += compare_colors;
    // Rounding shows where the colour depends on the smallest part of a pixel: at edges, and in a
    // texture that is far too large for its place on the screen.
    Picture moved;
    if (compare_colors)
    {
      const auto viewport = xfmem.viewport;
      xfmem.viewport.xOrig += 0.05f;
      xfmem.viewport.yOrig += 0.05f;
      DirectDraw::MarkAllDirty();
      ClearAll();
      DrawWithDolphin(c);
      moved = TakePicture();
      xfmem.viewport = viewport;
    }
    u32 num_covered = 0, num_color = 0, num_depth = 0, num_shape = 0, num_missing = 0;
    for (u32 i = 0; i < GetNumPixels(); ++i)
    {
      const u32 a = p[0].color[i], b = p[1].color[i];
      const int da = p[0].depth[i] & 0xFFFFFF, db = p[1].depth[i] & 0xFFFFFF;
      const bool ca = a != cleared.color[i] || p[0].depth[i] != cleared.depth[i],
                 cb = b != cleared.color[i] || p[1].depth[i] != cleared.depth[i];
      if (!ca && !cb)
        continue;
      ++num_covered;
      if (ca != cb)
      {
        ++num_shape;
        num_missing += ca;
        if (only && num_shape <= 5)
        {
          printf("  index %u: colour %08x/%08x depth %06x/%06x\n", i, a, b, da, db);
        }
        continue;
      }
      // (These are the other two of four pixels next to each other.)
      const bool unsure = !compare_colors || (GetDifference(a, moved.color[i]) > 3 ||
                                              GetDifference(a, p[0].color[i ^ 1]) > 24 ||
                                              GetDifference(a, p[0].color[i ^ 2]) > 24);
      if (!unsure && GetDifference(a, b) > 6)
      {
        ++num_color;
        if (only && num_color <= 5)
          printf("  index %u: colour %08x/%08x depth %06x/%06x\n", i, a, b, da, db);
      }
      num_depth += std::abs(da - db) > 0x2000;
    }
    covered += num_covered;
    other_color += num_color;
    other_depth += num_depth;
    other_shape += num_shape;
    const double part = double(num_color + num_depth + num_shape) / (num_covered + 200);
    worst = std::max(worst, part);
    if (part > 0.05)
    {
      ++failed;
      if (shown++ < show)
      {
        Describe(c, id);
        printf(
            "  %u pixels: %u other shape (%u missing), %u other colour, %u other depth. smooth %d "
            "cull %d depth test %d %d %d\n",
            num_covered, num_shape, num_missing, num_color, num_depth, smooth,
            int(bpmem.genMode.cull_mode.Value()), int(bpmem.zmode.test_enable),
            int(bpmem.zmode.func.Value()), int(bpmem.zmode.update_enable));
      }
    }
  }
  printf("compare: %u cases (%u left out, %u with colours), %llu pixels: %llu other shape, %llu "
         "other colour, %llu other depth; %u failed, %u errors\n",
         cases, clipped, num_compare_colors, covered, other_shape, other_color, other_depth, failed,
         pica::g_errors);
  return failed != 0 || pica::g_errors != 0;
}

// Reads a texel of a texture that is ready for the GPU.
static std::array<int, 4> ReadTexel(const C3D_Tex& t, u32 x, u32 row)
{
  const u32 n = SW::CTRGPU::TiledIndex(x, row, t.width);
  const u8* const p = static_cast<const u8*>(t.data);
  const auto five = [](int v) { return (v << 3) | (v >> 2); };
  const auto six = [](int v) { return (v << 2) | (v >> 4); };
  u16 c;
  std::memcpy(&c, p + n * 2, 2);
  switch (t.fmt)
  {
  case GPU_RGBA8:
    return {p[n * 4 + 3], p[n * 4 + 2], p[n * 4 + 1], p[n * 4]};
  case GPU_RGB8:
    return {p[n * 3 + 2], p[n * 3 + 1], p[n * 3], 255};
  case GPU_RGB565:
    return {five(c >> 11), six((c >> 5) & 63), five(c & 31), 255};
  case GPU_RGBA5551:
    return {five(c >> 11), five((c >> 6) & 31), five((c >> 1) & 31), (c & 1) * 255};
  case GPU_RGBA4:
    return {(c >> 12) * 17, ((c >> 8) & 15) * 17, ((c >> 4) & 15) * 17, (c & 15) * 17};
  case GPU_LA8:
    return {c >> 8, c >> 8, c >> 8, c & 255};
  case GPU_L8:
    return {p[n], p[n], p[n], 255};
  case GPU_LA4:
    return {(p[n] >> 4) * 17, (p[n] >> 4) * 17, (p[n] >> 4) * 17, (p[n] & 15) * 17};
  case GPU_L4:
  {
    const int l = ((p[n / 2] >> (n % 2 * 4)) & 15) * 17;
    return {l, l, l, 255};
  }
  default:
    printf("texture format %d\n", int(t.fmt));
    return {};
  }
}

// ---- The second core ----

// ASSISTANT=1: as in the bare metal version, where another core helps the video thread.
static bool HasAssistant()
{
  static const char* const option = getenv("ASSISTANT");
  return option && *option == '1';
}

bool Common::CTR::Firm::IsBareMetal()
{
  return HasAssistant();
}

int Common::CTR::GetHelperCore()
{
  return 3;
}

Thread threadCreate(ThreadFunc function, void* arg, size_t, int, int, bool)
{
  return reinterpret_cast<Thread>(new std::thread(function, arg));
}

Result threadJoin(Thread thread, u64)
{
  reinterpret_cast<std::thread*>(thread)->join();
  return 0;
}

void threadFree(Thread thread)
{
  delete reinterpret_cast<std::thread*>(thread);
}

// Whether it has done something, but not everything.
static bool CheckAssistant()
{
  Common::CTR::Assistant::Stop();
  const u32 all = FrameSkip::s_tiles_converted, assistant = FrameSkip::s_assistant_tiles;
  printf("  the second core has converted %u of %u tiles\n", assistant, all);
  return HasAssistant() ? assistant != 0 && assistant < all : assistant == 0;
}

static int TestTextures(u32 cases, u32 seed)
{
  if (!Start(true))
    return 1;
  u32 failed = 0;
  int worst[16] = {};
  u64 texels = 0;
  std::vector<u8> decoded(1024 * 1024 * 4 + 64);
  for (u32 id = 0; id < cases; ++id)
  {
    g_rng.seed(seed * 1000003 + id);
    MakeTextures(Chance(50));
    for (int i = 0; i < 16; ++i)
    {
      const Texture& t = s_textures[i];
      SetTextureRegisters(0, t);
      SW::CTRGPU::EnsureFrame();
      SW::CTRGPU::OnTexturesMayHaveChanged();
      float scale[2];
      const C3D_Tex* tex = SW::CTRGPU::LoadTexture(0, scale);
      if (!tex && SW::CTRGPU::HasRunOutOfTextureMemory())
      {
        SW::CTRGPU::MakeRoomForTextures();
        tex = SW::CTRGPU::LoadTexture(0, scale);
      }
      if (!tex)
      {
        printf("case %u: no texture\n", id);
        ++failed;
        continue;
      }
      const auto& unit = bpmem.tex.GetUnit(0);
      const int bw = TexDecoder_GetBlockWidthInTexels(t.format),
                bh = TexDecoder_GetBlockHeightInTexels(t.format);
      const u32 ew = (t.width + bw - 1) / bw * bw, eh = (t.height + bh - 1) / bh * bh;
      TexDecoder_Decode(decoded.data(), Core::System::GetInstance().GetMemory().m_ram + t.address,
                        ew, eh, t.format,
                        TexDecoder_GetTmemSpan(unit.texTlut.tmem_offset << 9).data(),
                        unit.texTlut.tlut_format);
      // Where the game's texels end up in the 3DS' texture.
      const float x_scale = scale[0] * tex->width, y_scale = scale[1] * tex->height;
      bool ok = true;
      for (u32 y = 0; y < t.height && ok; ++y)
      {
        for (u32 x = 0; x < t.width; ++x)
        {
          const u32 tx = u32((x + 0.5f) * x_scale),
                    row = tex->height - 1 - u32((y + 0.5f) * y_scale);
          const auto got = ReadTexel(*tex, tx, row);
          const u8* const want = &decoded[(y * ew + x) * 4];
          ++texels;
          const bool exact = x_scale >= 1 && y_scale >= 1;
          for (int k = 0; k < 4; ++k)
          {
            const int difference = std::abs(got[k] - want[k]);
            // What the 3DS format rounds away. Colours of invisible texels don't matter much.
            const int limit = t.format == TextureFormat::CMPR || IsColorIndexed(t.format) ||
                                      t.format == TextureFormat::RGB5A3 ?
                                  17 :
                                  0;
            if (!exact)
              continue;
            worst[int(t.format)] = std::max(worst[int(t.format)], difference);
            if (difference > limit)
              ok = false;
          }
          if (!ok)
          {
            if (failed < 10)
            {
              printf("case %u: format %d (tlut %d) %ux%u at (%u, %u): %d %d %d %d instead of %d %d "
                     "%d %d "
                     "(3DS format %d)\n",
                     id, int(t.format), int(unit.texTlut.tlut_format.Value()), t.width, t.height, x,
                     y, got[0], got[1], got[2], got[3], want[0], want[1], want[2], want[3],
                     int(tex->fmt));
            }
            break;
          }
        }
      }
      failed += !ok;
    }
  }
  printf("textures: %u cases, %llu texels, %u failed. Largest differences:", cases * 16, texels,
         failed);
  for (int i = 0; i < 16; ++i)
  {
    if (worst[i])
      printf(" format %d: %d", i, worst[i]);
  }
  printf("\n");
  return failed != 0 || !CheckAssistant();
}

// The other two use what pixels.inc has.
#include "pixels.inc"

#include "depth.inc"
#include "materials.inc"
#include "textures.inc"

int main(int argc, char** argv)
{
  setvbuf(stdout, nullptr, _IOLBF, 0);
  pica::Init();
  pica::g_filter_state = Normalize;
  s_system = static_cast<Core::System*>(std::calloc(1, sizeof(Core::System) + 64));
  static_assert(MEM1_SIZE == Memory::MemoryManager::SIZE);
  s_system->GetMemory().m_ram = g_ram;
  // (COPY=0: without generated code.)
  if (!getenv("COPY") || atoi(getenv("COPY")))
    s_system->GetMemory().m_arrays = g_arrays;
  s_system->GetMemory().m_arrays_size = 12 * ARRAY_SIZE;
  g_arm.model = false;
  s_pixel_shader_manager =
      static_cast<PixelShaderManager*>(std::calloc(1, sizeof(PixelShaderManager) + 64));
  const std::string what = argc > 1 ? argv[1] : "self";
  const u32 cases = argc > 2 ? atoi(argv[2]) : 100, seed = argc > 3 ? atoi(argv[3]) : 1;
  pica::g_exact = getenv("EXACT") != nullptr;
  if (what == "self")
    return TestSelf();
  if (what == "watchdog")
    return TestWatchdog();
  if (what == "broken")
    return TestBrokenGpu();
  if (what == "interruptions")
    return TestInterruptions(cases, seed);
  if (what == "state")
    return TestState(cases, seed);
  if (what == "room")
  {
    // Enough for one draw's.
    s_texture_room = (getenv("ROOM") ? atoi(getenv("ROOM")) : 56) << 10;
    return TestState(cases, seed);
  }
  if (what == "scenes")
    return TestScenes(cases, seed);
  if (what == "kept")
    return TestKept(cases, seed);
  if (what == "numbers")
    return TestNumbers(cases, seed);
  if (what == "compare")
    return TestCompare(cases, seed, argc > 4 ? atoi(argv[4]) : 10);
  if (what == "textures")
    return TestTextures(cases, seed);
  if (what == "changes")
    return TestChangedTextures(cases, seed);
  if (what == "atlas")
    return TestAtlas(cases, seed);
  if (what == "materials")
    return TestMaterials(cases, seed, argc > 4 ? atoi(argv[4]) : 0);
  if (what == "depth")
    return TestDepth(cases, seed, argc > 4 ? atoi(argv[4]) : 10);
  if (what == "pixels")
    return TestPixels(cases, seed, argc > 4 ? atoi(argv[4]) : 10);
  printf("unknown test\n");
  return 2;
}
