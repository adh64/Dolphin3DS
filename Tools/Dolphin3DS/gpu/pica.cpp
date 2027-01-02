// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "pica.h"
#include "shader.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <thread>

#include <sys/mman.h>

#define __3DS__ 1
#include <3ds.h>
#include <citro3d.h>

// libctru's part of the interrupts from GSP.
extern "C" void gxCmdQueueInterrupt(GSPGPU_Event irq);

namespace pica
{
bool g_exact = false, g_record = true, g_draw = true;
std::vector<Triangle> g_triangles;
std::vector<PixelState> g_states;
u32 g_draws, g_bending_draws, g_lists, g_command_words, g_errors, g_list_id;
std::vector<u32> g_screen(240 * 400);
void (*g_filter_state)(PixelState& state) = nullptr;
u32 g_hang_at_draw = 0, g_hang_after_draws = 0, g_resets = 0, g_restarts = 0;
bool g_broken = false, g_lose_interrupt = false, g_has_supervisor = true, g_is_active = true;
static std::atomic<bool> s_stuck = false;    // the GPU is
static std::atomic<bool> s_waiting = false;  // for an interrupt that doesn't come
static bool s_unwritten_pixels = false;      // are still in the GPU's caches
static u32 s_draws_in_list = 0;
static aptHookCookie s_first_hook{};

// Linear memory is as far up as it can be in the largest memory mode of a New 3DS, with 178 MB.
static constexpr u32 LINEAR_SIZE = 32 << 20, LINEAR_PA = 0x20000000 + (178 << 20) - LINEAR_SIZE,
                     LINEAR = LINEAR_PA + 0x10000000, VRAM = 0x1F000000, VRAM_SIZE = 6 << 20;

static u32 s_regs[0x300];
static float s_uniforms[96][4];
static float s_fixed[12][4];
static bool s_fixed_lost[12];
static u32 s_code[4096], s_opdescs[128];
static u32 s_code_pos, s_opdesc_pos;
static u32 s_uniform_words[4], s_uniform_count;
static u32 s_fixed_words[3], s_fixed_count;

static void Error(const char* format, ...)
{
  static std::mutex s_mutex;
  const std::lock_guard lock(s_mutex);
  if (g_errors++ < 20)
  {
    va_list args;
    va_start(args, format);
    printf("GPU: ");
    vprintf(format, args);
    printf("\n");
    va_end(args);
  }
}

static float FromF24(u32 v)
{
  v &= 0xFFFFFF;
  const u32 exponent = (v >> 16) & 0x7F, mantissa = v & 0xFFFF, sign = v >> 23;
  if (exponent == 0 && mantissa == 0)
    return sign ? -0.0f : 0.0f;
  u32 f = (sign << 31) | ((exponent + 127 - 63) << 23) | (mantissa << 7);
  if (exponent == 0x7F)
    f = (sign << 31) | 0x7F800000 | (mantissa << 7);
  float r;
  memcpy(&r, &f, 4);
  return r;
}

// Numbers that can hang the GPU.
static bool IsBad(float f)
{
  return !(std::fabs(f) < 0x1p63f);
}

static float Round(float f)
{
  return g_exact ? f : FromF24(f32tof24(f));
}

// Linear memory as the GPU sees it: what the CPU had there when it last flushed its caches. The
// real thing may have newer parts if they have left the caches on their own, but that can't be
// relied on.
static std::vector<u8> s_flushed(LINEAR_SIZE, 0xA5);
u64 g_flushed_bytes = 0;

static void Flush(u32 address, u32 size)
{
  if (address >= VRAM && address + size <= VRAM + VRAM_SIZE)
    return;
  if (address < LINEAR || address + size > LINEAR + LINEAR_SIZE)
  {
    Error("flushing %u bytes at %08x", size, address);
    return;
  }
  const u32 begin = (address - LINEAR) & ~31u;
  const u32 end = std::min((address - LINEAR + size + 31) & ~31u, u32(LINEAR_SIZE));
  memcpy(&s_flushed[begin], reinterpret_cast<const u8*>(LINEAR) + begin, end - begin);
  g_flushed_bytes += end - begin;
}

// `size` bytes are going to be read.
static u8* FromPhys(u32 pa, u32 size)
{
  if (pa >= 0x18000000 && pa + size <= 0x18000000 + VRAM_SIZE)
    return reinterpret_cast<u8*>(pa - 0x18000000 + VRAM);
  if (pa >= LINEAR_PA && pa + size <= LINEAR_PA + LINEAR_SIZE)
  {
    const u32 offset = pa - LINEAR_PA;
    if (memcmp(&s_flushed[offset], reinterpret_cast<const u8*>(LINEAR) + offset, size) != 0)
      Error("%u bytes at %08x have changed since the last flush", size, pa);
    return &s_flushed[offset];
  }
  Error("bad physical address %08x", pa);
  return s_flushed.data();
}

// ---- Vertices ----

static void RunShader(const float (*in)[4], float (*out)[4])
{
  static Shader shader;
  shader.code = s_code;
  shader.opdescs = s_opdescs;
  shader.uniforms = s_uniforms;
  for (int i = 0; i < 4; ++i)
    shader.ints[i] = s_regs[GPUREG_VSH_INTUNIFORM_I0 + i];
  shader.bools = s_regs[GPUREG_VSH_BOOLUNIFORM] & 0xFFFF;
  shader.entry = s_regs[GPUREG_VSH_ENTRYPOINT] & 0xFFFF;
  shader.exact = g_exact;
  shader.error = [](const char* text) { Error("%s", text); };
  shader.Run(in, out);
}

static Vertex LoadVertex(u32 index)
{
  float attributes[16][4];
  for (auto& a : attributes)
    a[0] = a[1] = a[2] = 0, a[3] = 1;
  const u32 base = (s_regs[GPUREG_ATTRIBBUFFERS_LOC] & 0x1FFFFFFE) << 3;
  const u64 format = s_regs[GPUREG_ATTRIBBUFFERS_FORMAT_LOW] |
                     (u64(s_regs[GPUREG_ATTRIBBUFFERS_FORMAT_HIGH] & 0xFFFF) << 32);
  const u32 fixed = (s_regs[GPUREG_ATTRIBBUFFERS_FORMAT_HIGH] >> 16) & 0xFFF;
  const u32 total = (s_regs[GPUREG_ATTRIBBUFFERS_FORMAT_HIGH] >> 28) + 1;
  u32 loaded = 0;
  for (int buffer = 0; buffer < 12; ++buffer)
  {
    const u32* const r = &s_regs[GPUREG_ATTRIBBUFFER0_OFFSET + buffer * 3];
    const u32 count = r[2] >> 28, stride = (r[2] >> 16) & 0xFF;
    if (!count)
      continue;
    const u64 components = r[1] | (u64(r[2] & 0xFFFF) << 32);
    u32 pa = base + (r[0] & 0x0FFFFFFF) + index * stride;
    const u8* const data = FromPhys(pa, stride);
    u32 offset = 0;
    for (u32 i = 0; i < count; ++i)
    {
      const u32 id = (components >> (i * 4)) & 0xF;
      if (id >= 12)
      {
        offset = ((offset + 3) & ~3u) + (id - 11) * 4;
        continue;
      }
      const u32 type = (format >> (id * 4)) & 3, n = ((format >> (id * 4 + 2)) & 3) + 1;
      const u32 size = type < 2 ? 1 : type == 2 ? 2 : 4;
      offset = (offset + size - 1) & ~(size - 1);
      for (u32 k = 0; k < n; ++k, offset += size)
      {
        const u8* const p = data + offset;
        float value;
        s16 s;
        switch (type)
        {
        case 0:
          value = s8(*p);
          break;
        case 1:
          value = *p;
          break;
        case 2:
          memcpy(&s, p, 2);
          value = s;
          break;
        default:
          memcpy(&value, p, 4);
          if (IsBad(value))
            Error("attribute %u of vertex %u is %g", id, index, value);
          value = Round(value);
          break;
        }
        attributes[id][k] = value;
      }
      if (fixed & (1u << id))
        Error("attribute %u is both loaded and fixed", id);
      loaded |= 1u << id;
    }
    if (offset > stride)
      Error("%u bytes of attributes in a stride of %u", offset, stride);
  }
  for (u32 id = 0; id < total; ++id)
  {
    if (fixed & (1u << id))
    {
      if (s_fixed_lost[id])
        Error("fixed attribute %u hasn't been set since vertices had it", id);
      memcpy(attributes[id], s_fixed[id], 16);
    }
    else if (!(loaded & (1u << id)))
      Error("attribute %u isn't loaded", id);
  }

  // On the 3DS, the attributes of vertices replace the fixed ones.
  for (u32 id = 0; id < 12; ++id)
  {
    if (loaded & (1u << id))
    {
      memcpy(s_fixed[id], attributes[id], 16);
      s_fixed_lost[id] = true;
    }
  }

  const u64 permutation = s_regs[GPUREG_VSH_ATTRIBUTES_PERMUTATION_LOW] |
                          (u64(s_regs[GPUREG_VSH_ATTRIBUTES_PERMUTATION_HIGH]) << 32);
  float in[16][4] = {}, out[16][4];
  for (auto& o : out)
    o[0] = o[1] = o[2] = o[3] = NAN;
  for (u32 id = 0; id < total; ++id)
    memcpy(in[(permutation >> (id * 4)) & 0xF], attributes[id], 16);
  RunShader(in, out);

  Vertex v{};
  u32 slot = 0;
  for (u32 o = 0; o < 16; ++o)
  {
    if (!(s_regs[GPUREG_VSH_OUTMAP_MASK] & (1u << o)))
      continue;
    const u32 map = s_regs[GPUREG_SH_OUTMAP_O0 + slot++];
    for (int k = 0; k < 4; ++k)
    {
      const u32 semantic = (map >> (k * 8)) & 0x1F;
      const float value = out[o][k];
      if (semantic < 0x18 && !std::isfinite(value))
        Error("output %x of vertex %u is %g", semantic, index, value);
      if (semantic < 4)
        v.pos[semantic] = value;
      else if (semantic >= 8 && semantic < 12)
        v.color[semantic - 8] = std::min(std::fabs(value), 1.0f);
      else if (semantic == 0xC || semantic == 0xD)
        v.tex[0][semantic - 0xC] = value;
      else if (semantic == 0xE || semantic == 0xF)
        v.tex[1][semantic - 0xE] = value;
      else if (semantic == 0x16 || semantic == 0x17)
        v.tex[2][semantic - 0x16] = value;
    }
  }
  return v;
}

// ---- Pixels ----

static const u8 MORTON[8] = {0, 1, 4, 5, 16, 17, 20, 21};
static u32 TileOffset(u32 x, u32 y, u32 width)
{
  return (y & ~7u) * width + (x & ~7u) * 8 + MORTON[x & 7] + MORTON[y & 7] * 2;
}

using Color = std::array<int, 4>;  // r, g, b, a

static Color FetchTexel(const u8* data, u32 format, u32 x, u32 y, u32 width)
{
  const u32 n = TileOffset(x, y, width);
  u16 c;
  const auto expand5 = [](u32 v) { return int((v << 3) | (v >> 2)); };
  const auto expand6 = [](u32 v) { return int((v << 2) | (v >> 4)); };
  switch (format)
  {
  case GPU_RGBA8:
    return {data[n * 4 + 3], data[n * 4 + 2], data[n * 4 + 1], data[n * 4]};
  case GPU_RGB8:
    return {data[n * 3 + 2], data[n * 3 + 1], data[n * 3], 255};
  case GPU_RGBA5551:
    memcpy(&c, data + n * 2, 2);
    return {expand5(c >> 11), expand5((c >> 6) & 31), expand5((c >> 1) & 31), (c & 1) * 255};
  case GPU_RGB565:
    memcpy(&c, data + n * 2, 2);
    return {expand5(c >> 11), expand6((c >> 5) & 63), expand5(c & 31), 255};
  case GPU_RGBA4:
    memcpy(&c, data + n * 2, 2);
    return {(c >> 12) * 17, ((c >> 8) & 15) * 17, ((c >> 4) & 15) * 17, (c & 15) * 17};
  case GPU_LA8:
    return {data[n * 2 + 1], data[n * 2 + 1], data[n * 2 + 1], data[n * 2]};
  case GPU_L8:
    return {data[n], data[n], data[n], 255};
  case GPU_A8:
    return {0, 0, 0, data[n]};
  case GPU_LA4:
  {
    const int l = (data[n] >> 4) * 17, a = (data[n] & 15) * 17;
    return {l, l, l, a};
  }
  case GPU_L4:
  {
    const int l = ((data[n / 2] >> ((n & 1) * 4)) & 15) * 17;
    return {l, l, l, 255};
  }
  default:
    Error("texture format %u", format);
    return {};
  }
}

static int WrapCoord(int i, int size, u32 mode)
{
  switch (mode)
  {
  case GPU_CLAMP_TO_EDGE:
    return std::clamp(i, 0, size - 1);
  case GPU_REPEAT:
    return i & (size - 1);
  case GPU_MIRRORED_REPEAT:
    i &= 2 * size - 1;
    return i < size ? i : 2 * size - 1 - i;
  default:
    return -1;
  }
}

static Color SampleTexture(const PixelState& regs, int unit, float u, float v)
{
  static const u32 DIM[3] = {GPUREG_TEXUNIT0_DIM, GPUREG_TEXUNIT1_DIM, GPUREG_TEXUNIT2_DIM};
  static const u32 PARAM[3] = {GPUREG_TEXUNIT0_PARAM, GPUREG_TEXUNIT1_PARAM, GPUREG_TEXUNIT2_PARAM};
  static const u32 ADDR[3] = {GPUREG_TEXUNIT0_ADDR1, GPUREG_TEXUNIT1_ADDR, GPUREG_TEXUNIT2_ADDR};
  static const u32 TYPE[3] = {GPUREG_TEXUNIT0_TYPE, GPUREG_TEXUNIT1_TYPE, GPUREG_TEXUNIT2_TYPE};
  if (!(regs[GPUREG_TEXUNIT_CONFIG] & (1 << unit)))
  {
    Error("texture unit %d is off", unit);
    return {};
  }
  const u32 dim = regs[DIM[unit]], param = regs[PARAM[unit]];
  const int height = dim & 0x7FF, width = (dim >> 16) & 0x7FF;
  const u32 format = regs[TYPE[unit]] & 0xF;
  static const u8 BITS[14] = {32, 24, 16, 16, 16, 16, 16, 8, 8, 8, 4, 4, 4, 8};
  // Once per draw is enough.
  static u32 checked_draw = ~0u, checked = 0;
  if (checked_draw != g_draws)
    checked_draw = g_draws, checked = 0;
  const bool check = !(checked & (1 << unit));
  checked |= 1 << unit;
  const u8* const data = FromPhys(
      regs[ADDR[unit]] << 3, check && format < 14 ? u32(width * height) * BITS[format] / 8 : 0);
  const u32 wrap_t = (param >> 8) & 7, wrap_s = (param >> 12) & 7;
  const bool linear = param & 2;  // magnification filter
  if (std::isnan(u) || std::isnan(v) || std::fabs(u) > 1e6f || std::fabs(v) > 1e6f)
    return {};
  // v = 0 is the last row in memory.
  const auto texel = [&](int x, int y) {
    const int tx = WrapCoord(x, width, wrap_s), ty = WrapCoord(y, height, wrap_t);
    return FetchTexel(data, format, tx, height - 1 - ty, width);
  };
  const float x = u * width, y = v * height;
  if (!linear)
    return texel(int(std::floor(x)), int(std::floor(y)));
  const float fx = std::floor(x - 0.5f), fy = std::floor(y - 0.5f);
  const float ax = x - 0.5f - fx, ay = y - 0.5f - fy;
  const Color c00 = texel(int(fx), int(fy)), c10 = texel(int(fx) + 1, int(fy)),
              c01 = texel(int(fx), int(fy) + 1), c11 = texel(int(fx) + 1, int(fy) + 1);
  Color r;
  for (int i = 0; i < 4; ++i)
  {
    r[i] = int((c00[i] * (1 - ax) + c10[i] * ax) * (1 - ay) +
               (c01[i] * (1 - ax) + c11[i] * ax) * ay + 0.5f);
  }
  return r;
}

static Color Combine(const PixelState& regs, const Color& primary, const float (&tex)[3][2])
{
  static const u32 STAGES[6] = {GPUREG_TEXENV0_SOURCE, GPUREG_TEXENV1_SOURCE,
                                GPUREG_TEXENV2_SOURCE, GPUREG_TEXENV3_SOURCE,
                                GPUREG_TEXENV4_SOURCE, GPUREG_TEXENV5_SOURCE};
  Color textures[3];
  bool sampled[3] = {};
  const u32 buffer_color = regs[GPUREG_TEXENV_BUFFER_COLOR];
  Color previous{}, buffer{int(buffer_color & 255), int((buffer_color >> 8) & 255),
                           int((buffer_color >> 16) & 255), int(buffer_color >> 24)};
  Color next_buffer = buffer;
  const u32 update = regs[GPUREG_TEXENV_UPDATE_BUFFER];
  for (int stage = 0; stage < 6; ++stage)
  {
    const u32* const r = &regs[STAGES[stage]];
    const Color constant{int(r[3] & 255), int((r[3] >> 8) & 255), int((r[3] >> 16) & 255),
                         int(r[3] >> 24)};
    const auto source = [&](u32 s) -> Color {
      switch (s)
      {
      case GPU_PRIMARY_COLOR:
        return primary;
      case GPU_TEXTURE0:
      case GPU_TEXTURE1:
      case GPU_TEXTURE2:
      {
        const int unit = s - GPU_TEXTURE0;
        if (!sampled[unit])
          textures[unit] = SampleTexture(regs, unit, tex[unit][0], tex[unit][1]);
        sampled[unit] = true;
        return textures[unit];
      }
      case GPU_PREVIOUS_BUFFER:
        return buffer;
      case GPU_CONSTANT:
        return constant;
      case GPU_PREVIOUS:
        return stage == 0 ? Color{} : previous;
      default:
        Error("combiner source %u", s);
        return {};
      }
    };
    int rgb[3][3], alpha[3];
    for (int i = 0; i < 3; ++i)
    {
      const Color c = source((r[0] >> (i * 4)) & 15);
      const u32 op = (r[1] >> (i * 4)) & 15;
      for (int k = 0; k < 3; ++k)
      {
        const int base = op < 2 ? c[k] : op < 4 ? c[3] : op < 6 ? c[0] : op < 10 ? c[1] : c[2];
        rgb[i][k] = op & 1 ? 255 - base : base;
      }
      const Color d = source((r[0] >> (16 + i * 4)) & 15);
      const u32 alpha_op = (r[1] >> (12 + i * 4)) & 7;
      const int base = d[alpha_op < 2 ? 3 : alpha_op / 2 - 1];
      alpha[i] = alpha_op & 1 ? 255 - base : base;
    }
    const auto combine = [](u32 func, int a, int b, int c) {
      switch (func)
      {
      case GPU_REPLACE:
        return a;
      case GPU_MODULATE:
        return a * b / 255;
      case GPU_ADD:
        return std::min(a + b, 255);
      case GPU_ADD_SIGNED:
        return std::clamp(a + b - 128, 0, 255);
      case GPU_INTERPOLATE:
        return (a * c + b * (255 - c)) / 255;
      case GPU_SUBTRACT:
        return std::max(a - b, 0);
      case GPU_MULTIPLY_ADD:
        return std::min(a * b / 255 + c, 255);
      case GPU_ADD_MULTIPLY:
        return std::min(a + b, 255) * c / 255;
      default:
        Error("combiner function %u", func);
        return 0;
      }
    };
    Color result;
    const u32 rgb_scale = r[4] & 3, alpha_scale = (r[4] >> 16) & 3;
    for (int k = 0; k < 3; ++k)
      result[k] = std::min(combine(r[2] & 15, rgb[0][k], rgb[1][k], rgb[2][k]) << rgb_scale, 255);
    result[3] =
        std::min(combine((r[2] >> 16) & 15, alpha[0], alpha[1], alpha[2]) << alpha_scale, 255);
    previous = result;
    buffer = next_buffer;
    if (stage < 4)
    {
      if (update & (0x100u << stage))
        std::copy_n(result.begin(), 3, next_buffer.begin());
      if (update & (0x1000u << stage))
        next_buffer[3] = result[3];
    }
  }
  return previous;
}

static bool Test(u32 func, int a, int b)
{
  switch (func)
  {
  case GPU_NEVER:
    return false;
  case GPU_ALWAYS:
    return true;
  case GPU_EQUAL:
    return a == b;
  case GPU_NOTEQUAL:
    return a != b;
  case GPU_LESS:
    return a < b;
  case GPU_LEQUAL:
    return a <= b;
  case GPU_GREATER:
    return a > b;
  default:
    return a >= b;
  }
}

static Color Blend(const PixelState& regs, const Color& src, const Color& dst)
{
  if (!(regs[GPUREG_COLOR_OPERATION] & 0x100))
  {
    Color r;
    for (int i = 0; i < 4; ++i)
    {
      const int s = src[i], d = dst[i];
      const int results[16] = {0,        s & d,    s & ~d,   s,     255,      ~s & 255,
                               d,        ~d & 255, ~(s & d), s | d, ~(s | d), s ^ d,
                               ~(s ^ d), ~s & d,   s | ~d,   ~s | d};
      r[i] = results[regs[GPUREG_LOGIC_OP] & 15] & 255;
    }
    return r;
  }
  const u32 func = regs[GPUREG_BLEND_FUNC];
  const auto factor = [&](u32 f, int i) {
    switch (f)
    {
    case GPU_ZERO:
      return 0;
    case GPU_ONE:
      return 255;
    case GPU_SRC_COLOR:
      return src[i];
    case GPU_ONE_MINUS_SRC_COLOR:
      return 255 - src[i];
    case GPU_DST_COLOR:
      return dst[i];
    case GPU_ONE_MINUS_DST_COLOR:
      return 255 - dst[i];
    case GPU_SRC_ALPHA:
      return src[3];
    case GPU_ONE_MINUS_SRC_ALPHA:
      return 255 - src[3];
    case GPU_DST_ALPHA:
      return dst[3];
    case GPU_ONE_MINUS_DST_ALPHA:
      return 255 - dst[3];
    case GPU_CONSTANT_ALPHA:
      return int(regs[GPUREG_BLEND_COLOR] >> 24);
    case GPU_ONE_MINUS_CONSTANT_ALPHA:
      return 255 - int(regs[GPUREG_BLEND_COLOR] >> 24);
    default:
      Error("blend factor %u", f);
      return 0;
    }
  };
  Color r;
  for (int i = 0; i < 4; ++i)
  {
    const u32 equation = i < 3 ? func & 7 : (func >> 8) & 7;
    const int s = src[i] * factor((func >> (i < 3 ? 16 : 24)) & 15, i);
    const int d = dst[i] * factor((func >> (i < 3 ? 20 : 28)) & 15, i);
    int v = equation == GPU_BLEND_ADD ? s + d : equation == GPU_BLEND_SUBTRACT ? s - d : d - s;
    if (equation > 2)
      Error("blend equation %u", equation);
    r[i] = std::clamp(v / 255, 0, 255);
  }
  return r;
}

static void DrawTriangle(const PixelState& regs, const Triangle& t)
{
  const u32 dim = regs[0x11E - 0];
  const int width = dim & 0x7FF, height = ((dim >> 12) & 0x3FF) + 1;
  const float half_w = FromF24(regs[GPUREG_VIEWPORT_WIDTH]),
              half_h = FromF24(regs[GPUREG_VIEWPORT_HEIGHT]);
  // Edge functions in homogeneous coordinates, so that nothing has to be clipped.
  double m[3][3];
  for (int i = 0; i < 3; ++i)
  {
    const float* const p = t.v[i].pos;
    m[i][0] = (double(p[0]) + p[3]) * half_w;
    m[i][1] = (double(p[1]) + p[3]) * half_h;
    m[i][2] = p[3];
  }
  double e[3][3];
  for (int i = 0; i < 3; ++i)
  {
    const double* const a = m[(i + 1) % 3];
    const double* const b = m[(i + 2) % 3];
    e[i][0] = a[1] * b[2] - a[2] * b[1];
    e[i][1] = a[2] * b[0] - a[0] * b[2];
    e[i][2] = a[0] * b[1] - a[1] * b[0];
  }
  const double det = m[0][0] * e[0][0] + m[0][1] * e[0][1] + m[0][2] * e[0][2];
  if (det == 0 || std::isnan(det))
    return;
  // Counterclockwise, with y going up, is the front.
  const u32 cull = regs[GPUREG_FACECULLING_CONFIG] & 3;
  if ((cull == GPU_CULL_FRONT_CCW && det > 0) || (cull == GPU_CULL_BACK_CCW && det < 0))
    return;

  int x0 = 0, x1 = width, y0 = 0, y1 = height;
  bool all_in_front = true;
  double min_x = 1e30, max_x = -1e30, min_y = 1e30, max_y = -1e30;
  for (int i = 0; i < 3; ++i)
  {
    if (m[i][2] <= 1e-6)
    {
      all_in_front = false;
      break;
    }
    min_x = std::min(min_x, m[i][0] / m[i][2]);
    max_x = std::max(max_x, m[i][0] / m[i][2]);
    min_y = std::min(min_y, m[i][1] / m[i][2]);
    max_y = std::max(max_y, m[i][1] / m[i][2]);
  }
  if (all_in_front)
  {
    x0 = std::max<double>(x0, std::floor(std::min(min_x, 4096.0)));
    x1 = std::min<double>(x1, std::ceil(std::max(max_x, -1.0)) + 1);
    y0 = std::max<double>(y0, std::floor(std::min(min_y, 4096.0)));
    y1 = std::min<double>(y1, std::ceil(std::max(max_y, -1.0)) + 1);
  }
  const u32 scissor = regs[GPUREG_SCISSORTEST_MODE];
  if (scissor == GPU_SCISSOR_NORMAL)
  {
    const u32 pos = regs[GPUREG_SCISSORTEST_POS], end = regs[GPUREG_SCISSORTEST_DIM];
    x0 = std::max<int>(x0, pos & 0x3FF);
    y0 = std::max<int>(y0, (pos >> 16) & 0x3FF);
    x1 = std::min<int>(x1, (end & 0x3FF) + 1);
    y1 = std::min<int>(y1, ((end >> 16) & 0x3FF) + 1);
  }
  else if (scissor != GPU_SCISSOR_DISABLE)
  {
    Error("scissor mode %u", scissor);
  }

  u32* const color_buffer = reinterpret_cast<u32*>(FromPhys(regs[0x11D] << 3, 0));
  u32* const depth_buffer =
      regs[0x11C] ? reinterpret_cast<u32*>(FromPhys(regs[0x11C] << 3, 0)) : nullptr;
  if ((regs[0x117] >> 16) != GPU_RB_RGBA8 || (regs[0x116] & 3) != GPU_RB_DEPTH24_STENCIL8)
  {
    if (depth_buffer || (regs[0x117] >> 16) != GPU_RB_RGBA8)
      Error("render target formats %x %x", regs[0x117], regs[0x116]);
  }
  const float depth_scale = FromF24(regs[GPUREG_DEPTHMAP_SCALE]),
              depth_offset = FromF24(regs[GPUREG_DEPTHMAP_OFFSET]);
  const u32 depth_mask = regs[GPUREG_DEPTH_COLOR_MASK], alpha_test = regs[GPUREG_FRAGOP_ALPHA_TEST];

  for (int y = y0; y < y1; ++y)
  {
    for (int x = x0; x < x1; ++x)
    {
      const double px = x + 0.5, py = y + 0.5;
      double b[3];
      bool inside = true;
      for (int i = 0; i < 3; ++i)
      {
        b[i] = (e[i][0] * px + e[i][1] * py + e[i][2]) / det;  // barycentric / w
        inside &= b[i] >= 0;
      }
      const double inv_w = b[0] + b[1] + b[2];
      if (!inside || inv_w <= 0)
        continue;
      for (double& v : b)
        v /= inv_w;
      const auto interpolate = [&](auto get) {
        return b[0] * get(t.v[0]) + b[1] * get(t.v[1]) + b[2] * get(t.v[2]);
      };
      const double z = interpolate([](const Vertex& v) { return double(v.pos[2]); });
      const double w = interpolate([](const Vertex& v) { return double(v.pos[3]); });
      if (z < -w || z > 0)
        continue;
      const double depth = std::clamp(z / w * depth_scale + depth_offset, 0.0, 1.0);
      const u32 d24 = u32(depth * 0xFFFFFF);

      Color primary;
      float tex[3][2];
      for (int i = 0; i < 4; ++i)
        primary[i] =
            int(interpolate([i](const Vertex& v) { return double(v.color[i]); }) * 255 + 0.5);
      for (int unit = 0; unit < 3; ++unit)
      {
        for (int k = 0; k < 2; ++k)
          tex[unit][k] = interpolate([&](const Vertex& v) { return double(v.tex[unit][k]); });
      }
      const Color src = Combine(regs, primary, tex);
      if ((alpha_test & 1) && !Test((alpha_test >> 4) & 7, src[3], (alpha_test >> 8) & 255))
        continue;

      const u32 offset = TileOffset(x, height - 1 - y, width);
      if (depth_mask & 1)
      {
        if (!depth_buffer)
        {
          Error("depth test without a depth buffer");
          continue;
        }
        if (!Test((depth_mask >> 4) & 7, int(d24), int(depth_buffer[offset] & 0xFFFFFF)))
          continue;
        if (depth_mask & 0x1000)
          depth_buffer[offset] = (depth_buffer[offset] & 0xFF000000) | d24;
      }
      const u32 old = color_buffer[offset];
      const Color dst{int(old >> 24), int((old >> 16) & 255), int((old >> 8) & 255),
                      int(old & 255)};
      const Color c = Blend(regs, src, dst);
      u32 value = old;
      if (depth_mask & 0x100)
        value = (value & 0x00FFFFFF) | (u32(c[0]) << 24);
      if (depth_mask & 0x200)
        value = (value & 0xFF00FFFF) | (u32(c[1]) << 16);
      if (depth_mask & 0x400)
        value = (value & 0xFFFF00FF) | (u32(c[2]) << 8);
      if (depth_mask & 0x800)
        value = (value & 0xFFFFFF00) | u32(c[3]);
      color_buffer[offset] = value;
    }
  }
}

static void Draw(bool indexed)
{
  for (const u32 reg : {GPUREG_VIEWPORT_WIDTH, GPUREG_VIEWPORT_HEIGHT, GPUREG_DEPTHMAP_SCALE,
                        GPUREG_DEPTHMAP_OFFSET})
  {
    if (((s_regs[reg] >> 16) & 0x7F) == 0x7F)
      Error("register %03x is %g", reg, FromF24(s_regs[reg]));
  }
  if (++s_draws_in_list == g_hang_at_draw || (g_hang_after_draws != 0 && --g_hang_after_draws == 0))
  {
    s_stuck = true;
    return;
  }
  s_unwritten_pixels = true;
  ++g_draws;
  if ((s_regs[GPUREG_ATTRIBBUFFERS_FORMAT_HIGH] >> 28) == 6)
    ++g_bending_draws;
  const u32 mode = (s_regs[GPUREG_PRIMITIVE_CONFIG] >> 8) & 3;
  if (mode != (indexed ? 3u : 0u))
    Error("primitive mode %u for %s", mode, indexed ? "elements" : "arrays");
  if (indexed &&
      (!(s_regs[GPUREG_GEOSTAGE_CONFIG] & 0x100) || !(s_regs[GPUREG_GEOSTAGE_CONFIG2] & 0x100)))
    Error("indexed triangles aren't switched on");
  if (!indexed && !(s_regs[GPUREG_GEOSTAGE_CONFIG2] & 1))
    Error("arrays aren't switched on");
  if (s_regs[GPUREG_START_DRAW_FUNC0] & 1)
    Error("draw in configuration mode");

  PixelState state{};
  for (u32 r = 0x40; r < 0x120; ++r)
    state[r] = s_regs[r];
  PixelState recorded = state;
  if (g_filter_state)
    g_filter_state(recorded);
  if (g_states.empty() || g_states.back() != recorded)
    g_states.push_back(recorded);

  const u32 count = s_regs[GPUREG_NUMVERTICES], first = s_regs[GPUREG_VERTEX_OFFSET];
  const u32 base = (s_regs[GPUREG_ATTRIBBUFFERS_LOC] & 0x1FFFFFFE) << 3;
  const u32 index_config = s_regs[GPUREG_INDEXBUFFER_CONFIG];
  const u16* const indices =
      indexed ? reinterpret_cast<const u16*>(
                    FromPhys(base + (index_config & 0x0FFFFFFF), count * sizeof(u16))) :
                nullptr;
  if (indexed && !(index_config >> 31))
    Error("8-bit indices");
  if (count % 3)
    Error("%u vertices for triangles", count);
  std::map<u32, Vertex> cache;
  Triangle t;
  t.state = u32(g_states.size() - 1);
  t.draw = g_draws;
  for (u32 i = 0; i < count; ++i)
  {
    const u32 index = indexed ? indices[i] : first + i;
    auto it = cache.find(index);
    if (it == cache.end())
      it = cache.emplace(index, LoadVertex(index)).first;
    t.v[i % 3] = it->second;
    if (i % 3 != 2)
      continue;
    if (g_record)
      g_triangles.push_back(t);
    if (g_draw)
      DrawTriangle(state, t);
  }
}

// ---- Registers ----

static void WriteRegister(u32 reg, u32 value, u32 mask)
{
  if (reg >= 0x300)
  {
    Error("register %03x", reg);
    return;
  }
  u32 bits = 0;
  for (int i = 0; i < 4; ++i)
    bits |= (mask >> i & 1) * (0xFFu << (i * 8));
  if ((reg == GPUREG_COLORBUFFER_LOC || reg == GPUREG_DEPTHBUFFER_LOC) && s_unwritten_pixels &&
      s_regs[reg] != value)
  {
    Error("another target, but the last one's pixels haven't been written yet");
  }
  s_regs[reg] = (s_regs[reg] & ~bits) | (value & bits);

  if (reg == GPUREG_FRAMEBUFFER_FLUSH)
    s_unwritten_pixels = false;
  if (reg == GPUREG_DRAWARRAYS || reg == GPUREG_DRAWELEMENTS)
  {
    Draw(reg == GPUREG_DRAWELEMENTS);
  }
  else if (reg == GPUREG_VSH_FLOATUNIFORM_CONFIG)
  {
    s_uniform_count = 0;
  }
  else if (reg >= GPUREG_VSH_FLOATUNIFORM_DATA && reg < GPUREG_VSH_FLOATUNIFORM_DATA + 8)
  {
    u32& config = s_regs[GPUREG_VSH_FLOATUNIFORM_CONFIG];
    const bool f32 = config >> 31;
    s_uniform_words[s_uniform_count++] = value;
    if (s_uniform_count < (f32 ? 4u : 3u))
      return;
    s_uniform_count = 0;
    const u32 id = config & 0xFF;
    ++config;
    if (id >= 96)
    {
      Error("uniform %u", id);
      return;
    }
    const u32* const d = s_uniform_words;
    if (f32)
    {
      for (int i = 0; i < 4; ++i)
      {
        float f;
        memcpy(&f, &d[3 - i], 4);
        if (IsBad(f))
          Error("uniform c%u is %g", id, f);
        s_uniforms[id][i] = Round(f);
      }
    }
    else
    {
      for (const u32 f24 :
           {d[0] >> 8, (d[0] << 16) | (d[1] >> 16), (d[1] << 8) | (d[2] >> 24), d[2]})
      {
        if (((f24 >> 16) & 0x7F) == 0x7F)
          Error("uniform c%u is %g", id, FromF24(f24));
      }
      s_uniforms[id][3] = FromF24(d[0] >> 8);
      s_uniforms[id][2] = FromF24((d[0] << 16) | (d[1] >> 16));
      s_uniforms[id][1] = FromF24((d[1] << 8) | (d[2] >> 24));
      s_uniforms[id][0] = FromF24(d[2]);
    }
  }
  else if (reg == GPUREG_VSH_CODETRANSFER_CONFIG)
  {
    s_code_pos = value;
  }
  else if (reg >= GPUREG_VSH_CODETRANSFER_DATA && reg < GPUREG_VSH_CODETRANSFER_DATA + 8)
  {
    s_code[s_code_pos++ & 0xFFF] = value;
  }
  else if (reg == GPUREG_VSH_OPDESCS_CONFIG)
  {
    s_opdesc_pos = value;
  }
  else if (reg >= GPUREG_VSH_OPDESCS_DATA && reg < GPUREG_VSH_OPDESCS_DATA + 8)
  {
    s_opdescs[s_opdesc_pos++ & 0x7F] = value;
  }
  else if (reg == GPUREG_FIXEDATTRIB_INDEX)
  {
    s_fixed_count = 0;
  }
  else if (reg >= GPUREG_FIXEDATTRIB_DATA0 && reg < GPUREG_FIXEDATTRIB_DATA0 + 3)
  {
    s_fixed_words[s_fixed_count++] = value;
    if (s_fixed_count < 3)
      return;
    s_fixed_count = 0;
    const u32 id = s_regs[GPUREG_FIXEDATTRIB_INDEX];
    if (id >= 12)
    {
      Error("fixed attribute %u", id);
      return;
    }
    s_fixed_lost[id] = false;
    const u32* const d = s_fixed_words;
    s_fixed[id][3] = FromF24(d[0] >> 8);
    s_fixed[id][2] = FromF24((d[0] << 16) | (d[1] >> 16));
    s_fixed[id][1] = FromF24((d[1] << 8) | (d[2] >> 24));
    s_fixed[id][0] = FromF24(d[2]);
  }
}

static void RunCommands(const u32* p, u32 words)
{
  s_draws_in_list = 0;
  ++g_lists;
  ++g_list_id;
  g_command_words += words;
  const u32* const end = p + words;
  bool finished = false;
  while (p < end)
  {
    const u32 value = p[0], header = p[1];
    const u32 reg = header & 0x3FF, mask = (header >> 16) & 15, extra = (header >> 20) & 0xFF;
    const bool incremental = header >> 31;
    p += 2;
    WriteRegister(reg, value, mask);
    if (s_stuck)
      return;
    finished |= reg == GPUREG_FINALIZE;
    for (u32 i = 0; i < extra; ++i)
      WriteRegister(incremental ? reg + i + 1 : reg, p[i], mask);
    p += (extra + 1) & ~1u;
  }
  if (p != end || !finished || (words & 3))
    Error("the command list ends in the wrong place");
}

// ---- GSP ----
// The 3DS's GPU service takes commands from libctru, and tells it when each of them is done.

static std::atomic<Timing> s_timing = Timing::Late;
static std::minstd_rand s_timing_rng;

struct GxCommand
{
  std::array<u32, 8> words;
  std::vector<u32> list;  // what the command list was when GSP got it
};
enum GxCommandId : u32
{
  GX_PROCESS_COMMAND_LIST = 1,
  GX_DISPLAY_TRANSFER = 3,
};
// The first one is what the GPU is doing.
static std::deque<GxCommand> s_commands;

// For s_commands and the next few.
static std::mutex s_mutex;
static std::condition_variable s_new_command, s_new_event;
static bool s_has_event = false;
static bool s_has_gpu = true;  // the program (else the HOME Menu)
static bool s_in_interrupt = false;

static void SendInterrupt()
{
  u32 id;
  {
    const std::lock_guard lock(s_mutex);
    id = s_commands.front().words[0] & 0xFF;
    s_commands.pop_front();
    s_has_event = true;
  }
  s_in_interrupt = true;
  gxCmdQueueInterrupt(id == GX_PROCESS_COMMAND_LIST ? GSPGPU_EVENT_P3D : GSPGPU_EVENT_PPF);
  s_in_interrupt = false;
  s_new_event.notify_all();
}

// The GPU does the next thing. Returns false if there is none.
static bool DoCommand()
{
  GxCommand command;
  {
    const std::lock_guard lock(s_mutex);
    if (s_commands.empty() || s_waiting)
      return false;
    if (!s_has_gpu)
      Error("the GPU gets something to do while the HOME Menu has it");
    command = s_commands.front();
  }
  const std::array<u32, 8>& w = command.words;
  switch (w[0] & 0xFF)
  {
  case GX_PROCESS_COMMAND_LIST:
  {
    const u32* const list = reinterpret_cast<const u32*>(w[1]);
    if (!std::equal(command.list.begin(), command.list.end(), list))
      Error("a command list has changed since GSP got it");
    if (w[7])
      Flush(w[1], w[2]);
    const u32 address = osConvertVirtToPhys(list);
    s_regs[GPUREG_CMDBUF_SIZE0] = w[2] >> 3;
    s_regs[GPUREG_CMDBUF_ADDR0] = address >> 3;
    RunCommands(reinterpret_cast<const u32*>(FromPhys(address, w[2])), w[2] / sizeof(u32));
    if (s_stuck || g_lose_interrupt)
    {
      g_lose_interrupt = false;
      const std::lock_guard lock(s_mutex);
      s_waiting = true;
      return true;
    }
    break;
  }
  case GX_DISPLAY_TRANSFER:
  {
    if (s_unwritten_pixels)
      Error("a display transfer, but the last pixels haven't been written yet");
    const u32* const picture = reinterpret_cast<const u32*>(w[1]);
    const u32 columns = gfxIsWide() ? 800 : 400;
    g_screen.resize(240 * columns);
    for (u32 y = 0; y < columns; ++y)
    {
      for (u32 x = 0; x < 240; ++x)
        g_screen[y * 240 + x] = picture[TileOffset(x, y, 240)];
    }
    break;
  }
  default:
    Error("GX command %08x", w[0]);
  }
  SendInterrupt();
  return true;
}

void PassTime()
{
  if (s_in_interrupt || (s_timing != Timing::AtOnce && s_timing != Timing::Random))
    return;
  while ((s_timing == Timing::AtOnce || s_timing_rng() % 2 == 0) && DoCommand())
    ;
}

// With threads, everything takes a little longer here and there, so that others get in between.
static void Dawdle()
{
  static thread_local std::minstd_rand s_rng(
      std::hash<std::thread::id>()(std::this_thread::get_id()));
  if (s_timing == Timing::Thread && s_rng() % 4 == 0)
    std::this_thread::sleep_for(std::chrono::microseconds(s_rng() % 100));
}

static std::thread s_thread;

void SetTiming(Timing timing, u32 seed)
{
  if (s_thread.joinable())
  {
    {
      const std::lock_guard lock(s_mutex);
      s_timing = Timing::Late;
    }
    s_new_command.notify_all();
    s_thread.join();
  }
  s_timing = timing;
  s_timing_rng.seed(seed + 1);
  if (timing != Timing::Thread)
    return;
  s_thread = std::thread([] {
    while (true)
    {
      {
        std::unique_lock lock(s_mutex);
        s_new_command.wait(
            lock, [] { return s_timing != Timing::Thread || (!s_commands.empty() && !s_waiting); });
        if (s_timing != Timing::Thread)
          return;
      }
      Dawdle();
      DoCommand();
    }
  });
}

static std::atomic<u64> s_ticks = 1;

// Something happens at least at the end of each picture on the screens.
static void WaitForEvent()
{
  static thread_local u32 s_num_waits = 0;
  bool is_busy;
  if (s_timing == Timing::Thread)
  {
    std::unique_lock lock(s_mutex);
    s_new_event.wait_for(lock, std::chrono::milliseconds(1), [] { return s_has_event; });
    // This PC may have other things to do than to let the thread get on.
    is_busy = s_has_event || (!s_commands.empty() && !s_waiting);
    s_has_event = false;
  }
  else
  {
    is_busy = DoCommand();
  }
  s_num_waits = is_busy ? 0 : s_num_waits + 1;
  if (s_num_waits > 100000)
  {
    printf("waits for the GPU forever\n");
    abort();
  }
  s_ticks += SYSCLOCK_ARM11 / (is_busy ? 10000 : 120);
}

// Everything that the GPU knows is gone.
static void ForgetRegisters()
{
  for (u32& r : s_regs)
    r = 0;
  memset(s_code, 0xEE, sizeof(s_code));
  memset(s_opdescs, 0xEE, sizeof(s_opdescs));
  for (auto& u : s_uniforms)
    for (float& f : u)
      f = 1e9f;
  for (bool& lost : s_fixed_lost)
    lost = true;
  s_unwritten_pixels = false;
}

void VisitHomeMenu()
{
  const auto call_hooks = [](APT_HookType type) {
    for (const aptHookCookie* hook = &s_first_hook; hook && hook->callback; hook = hook->next)
      hook->callback(type, hook->param);
  };
  call_hooks(APTHOOK_ONSUSPEND);
  {
    const std::lock_guard lock(s_mutex);
    if (!s_commands.empty())
      Error("the HOME Menu gets the GPU while it's busy");
    s_has_gpu = false;
    ForgetRegisters();
  }
  if (s_timing == Timing::Thread)
    std::this_thread::sleep_for(std::chrono::microseconds(500));
  {
    const std::lock_guard lock(s_mutex);
    s_has_gpu = true;
  }
  call_hooks(APTHOOK_ONRESTORE);
}

static u32 s_gpu_control = 0x1007F;
volatile u32* PhysicalRegister(u32 address)
{
  if (address != 0x10141200)
    Error("supervisor: %08x", address);
  return &s_gpu_control;
}

// The GPU has been reset: everything is gone.
void AfterSupervisor()
{
  if (s_gpu_control != 0x1007F)
    Error("GPU control %08x", s_gpu_control);
  ++g_resets;
  if (!g_broken)
    s_stuck = false;
  ForgetRegisters();
  // The lists that GSP already has may change now.
  const std::lock_guard lock(s_mutex);
  for (GxCommand& command : s_commands)
    command.list.clear();
}

struct Allocator
{
  u32 base, size, align;
  std::map<u32, u32> used;  // offset -> size

  void* Allocate(u32 bytes)
  {
    bytes = (bytes + align - 1) & ~(align - 1);
    u32 pos = 0;
    for (const auto& [offset, length] : used)
    {
      if (offset - pos >= bytes)
        break;
      pos = offset + length;
    }
    if (pos + bytes > size)
      return nullptr;
    used[pos] = bytes;
    return reinterpret_cast<void*>(base + pos);
  }
  void Free(void* p)
  {
    if (p && !used.erase(u32(p) - base))
      Error("freed twice: %p", p);
  }
};
static Allocator s_linear{LINEAR, LINEAR_SIZE, 0x80, {}}, s_vram{VRAM, VRAM_SIZE, 0x80, {}};

u32* Vram(u32 offset)
{
  return reinterpret_cast<u32*>(VRAM + offset);
}

void Init()
{
  for (const auto& [address, size] : {std::pair{LINEAR, LINEAR_SIZE}, std::pair{VRAM, VRAM_SIZE}})
  {
    if (mmap(reinterpret_cast<void*>(address), size, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED)
    {
      perror("mmap");
      exit(1);
    }
  }
}

void LimitLinearMemory(u32 room)
{
  s_linear.size = LINEAR_SIZE;
  if (room != 0 && !s_linear.used.empty())
  {
    const auto& [offset, length] = *s_linear.used.rbegin();
    s_linear.size = std::min(LINEAR_SIZE, offset + length + room);
  }
}

void ReadByGpu(const void* data, u32 size)
{
  FromPhys(osConvertVirtToPhys(data), size);
}

void ResetStats()
{
  g_triangles.clear();
  g_states.clear();
  g_draws = g_bending_draws = g_lists = g_command_words = g_errors = 0;
}
}  // namespace pica

extern "C" {
u32 __ctru_linear_heap = pica::LINEAR;
u32 __ctru_linear_heap_size = pica::LINEAR_SIZE;

u32 linearSpaceFree()
{
  u32 free = pica::s_linear.size;
  for (const auto& [offset, length] : pica::s_linear.used)
    free -= std::min(length, free);
  return free;
}

void* linearAlloc(size_t size)
{
  return pica::s_linear.Allocate(size);
}
void linearFree(void* p)
{
  // The GPU mustn't need it any more, and nobody else either.
  if (const auto it = pica::s_linear.used.find(u32(p) - pica::LINEAR);
      it != pica::s_linear.used.end())
  {
    memset(p, 0xDD, it->second);
  }
  pica::s_linear.Free(p);
}
void* vramAlloc(size_t size)
{
  return pica::s_vram.Allocate(size);
}
void* vramAllocAt(size_t size, vramAllocPos)
{
  return pica::s_vram.Allocate(size);
}
void vramFree(void* p)
{
  pica::s_vram.Free(p);
}
u32 osConvertVirtToPhys(const void* p)
{
  const u32 a = u32(p);
  if (a >= pica::VRAM && a < pica::VRAM + pica::VRAM_SIZE)
    return a - pica::VRAM + 0x18000000;
  if (a >= pica::LINEAR && a < pica::LINEAR + pica::LINEAR_SIZE)
    return a - pica::LINEAR + pica::LINEAR_PA;
  return 0;
}
Result GSPGPU_FlushDataCache(const void* data, u32 size)
{
  // FLUSH=0: do the tests notice when something is forgotten?
  static const char* const option = getenv("FLUSH");
  if (option && *option == '0' && size != pica::LINEAR_SIZE)
    return 0;
  pica::Dawdle();
  pica::Flush(u32(data), size);
  pica::PassTime();
  return 0;
}
Result GSPGPU_InvalidateDataCache(const void*, u32)
{
  return 0;
}
void svcBreak(UserBreakType)
{
  printf("citro3d or libctru stopped the program\n");
  abort();
}
void aptHook(aptHookCookie* cookie, aptHookFn callback, void* param)
{
  *cookie = pica::s_first_hook;
  pica::s_first_hook = {cookie, callback, param};
}
void aptUnhook(aptHookCookie* cookie)
{
  for (aptHookCookie* hook = &pica::s_first_hook; hook; hook = hook->next)
  {
    if (hook->next == cookie)
    {
      *hook = *cookie;
      return;
    }
  }
  pica::Error("aptUnhook: there's no such hook");
}
bool aptIsActive()
{
  return pica::g_is_active;
}
bool aptShouldClose()
{
  return false;
}
Result GSPGPU_ReadHWRegs(u32 address, u32* data, u8 size)
{
  if (size == 0 || size > 0x80 || (size & 3) || (address & 3))
    pica::Error("reading %u bytes from %08x", size, address);
  for (u32 i = 0; i < size / 4u; ++i, address += 4)
  {
    if (address >= 0x401000 && address < 0x401C00)
      data[i] = pica::s_regs[(address - 0x401000) / 4];
    else if (address == 0x400034)
      data[i] = pica::s_stuck ? 1u << 31 : 0;
    else
      pica::Error("reading from %08x", address);
  }
  return 0;
}
Result GSPGPU_WriteHWRegs(u32 address, const u32* data, u8 size)
{
  if (size != 4 || address < 0x401000 || address >= 0x401C00)
    pica::Error("writing %u bytes to %08x", size, address);
  const u32 number = (address - 0x401000) / 4;
  pica::s_regs[number] = *data;
  if (number != 0x23C)
    return 0;
  if (*data != 1)
    pica::Error("jump %u", *data);
  if (pica::s_stuck)
    return 0;
  ++pica::g_restarts;
  const u32 pa = pica::s_regs[0x23A] << 3;
  if (pa & 15)
    pica::Error("a list at %08x", pa);
  const u32 words = pica::s_regs[0x238] << 1;
  pica::RunCommands(reinterpret_cast<const u32*>(pica::FromPhys(pa, words * sizeof(u32))), words);
  // The interrupt goes to whoever waits for one.
  if (pica::s_waiting)
  {
    pica::SendInterrupt();
    {
      const std::lock_guard lock(pica::s_mutex);
      pica::s_waiting = false;
    }
    pica::s_new_command.notify_all();
  }
  return 0;
}
Result gspSubmitGxCommand(const u32 words[8])
{
  pica::GxCommand command;
  std::copy_n(words, 8, command.words.begin());
  if ((words[0] & 0xFF) == pica::GX_PROCESS_COMMAND_LIST)
  {
    const u32* const list = reinterpret_cast<const u32*>(words[1]);
    command.list.assign(list, list + words[2] / sizeof(u32));
  }
  {
    const std::lock_guard lock(pica::s_mutex);
    if (pica::s_commands.size() == 15)
      pica::Error("GSP has no room for another command");
    pica::s_commands.push_back(std::move(command));
  }
  pica::s_new_command.notify_all();
  return 0;
}
void gspSetEventCallback(GSPGPU_Event, ThreadFunc, void*, bool)
{
}
GSPGPU_Event gspWaitForAnyEvent(void)
{
  pica::WaitForEvent();
  return GSPGPU_EVENT_VBlank0;
}
void gspWaitForEvent(GSPGPU_Event, bool)
{
}
void gfxScreenSwapBuffers(gfxScreen_t, bool)
{
}
u8* gfxGetFramebuffer(gfxScreen_t, gfx3dSide_t, u16*, u16*)
{
  return nullptr;
}
// For libctru's queue.
static std::mutex s_queue_lock;
void LightLock_Lock(LightLock*)
{
  pica::Dawdle();
  s_queue_lock.lock();
}
void LightLock_Unlock(LightLock*)
{
  s_queue_lock.unlock();
  pica::PassTime();
}
void svcSleepThread(s64 time_ns)
{
  std::this_thread::sleep_for(std::chrono::nanoseconds(time_ns));
}
double osTickCounterRead(const TickCounter*)
{
  return 0;
}
u64 svcGetSystemTick()
{
  pica::PassTime();
  return pica::s_ticks;
}
// As in citro3d (its source isn't here).
void Mtx_OrthoTilt(C3D_Mtx* m, float left, float right, float bottom, float top, float near,
                   float far, bool left_handed)
{
  memset(m, 0, sizeof(*m));
  m->r[0].y = 2.0f / (top - bottom);
  m->r[0].w = (bottom + top) / (bottom - top);
  m->r[1].x = 2.0f / (left - right);
  m->r[1].w = (left + right) / (right - left);
  m->r[2].z = 1.0f / (left_handed ? far - near : near - far);
  m->r[2].w = 0.5f * (near + far) / (near - far) - 0.5f;
  m->r[3].w = 1.0f;
}
}
