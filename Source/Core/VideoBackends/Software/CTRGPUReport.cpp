// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Describes one picture in the log: what the game drew for it, in which order and with which
// settings. That's what it takes to find out why something looks wrong on somebody else's console.

#include "VideoBackends/Software/CTRGPUInternal.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "Common/Logging/Log.h"
#include "Core/System.h"
#include "VideoBackends/Software/CTRGPU.h"
#include "VideoCommon/BPFunctions.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/FrameSkip.h"
#include "VideoCommon/PixelShaderManager.h"
#include "VideoCommon/TextureCacheBase.h"
#include "VideoCommon/XFMemory.h"

namespace SW::CTRGPU
{
namespace
{
enum class ReportState : u32
{
  Idle,
  Requested,  // waits for the start of a picture
  Running,
};
std::atomic<ReportState> s_state{ReportState::Idle};

constexpr size_t MAX_MATERIALS = 120;
constexpr size_t MAX_ORDER_LENGTH = 6000;

// Draws with the same settings, whatever their colours and lights are.
struct Material
{
  std::string settings;
  std::string values;  // place, colours, lights and textures of its first draw
  u32 draws = 0;
  u32 vertices = 0;
  // The range of the vertices' colours, with the game's lights (r, g, b, a).
  std::array<u8, 4> low{255, 255, 255, 255};
  std::array<u8, 4> high{};
};
std::vector<Material> s_materials;
u32 s_num_draws = 0;
u32 s_num_unseen = 0;

// Numbers of materials (with how often they are used in a row), EFB copies and clears.
std::string s_order;
std::string s_last_area;
size_t s_last_material = 0;
u32 s_repeats = 0;

void EndRepeats()
{
  if (s_repeats > 1)
    fmt::format_to(std::back_inserter(s_order), "x{}", s_repeats);
  s_repeats = 0;
}

void AddToOrder(const std::string& text)
{
  EndRepeats();
  if (s_order.size() < MAX_ORDER_LENGTH)
    s_order += text;
}

// Where the game's draws are cut off, if that has changed: at the scissor rectangle and at the
// edges of the viewport, which can be elsewhere.
void ReportArea()
{
  const BPFunctions::ScissorResult scissors = BPFunctions::ComputeScissorRects(
      bpmem.scissorTL, bpmem.scissorBR, bpmem.scissorOffset, xfmem.viewport);
  const BPFunctions::ScissorRect best = scissors.Best();
  std::string area =
      fmt::format(" area({},{}-{},{} view {:.0f},{:.0f}-{:.0f},{:.0f})", best.rect.left,
                  best.rect.top, best.rect.right, best.rect.bottom,
                  scissors.viewport_left - best.x_off, scissors.viewport_top - best.y_off,
                  scissors.viewport_right - best.x_off, scissors.viewport_bottom - best.y_off);
  if (area == s_last_area)
    return;
  AddToOrder(area);
  s_last_area = std::move(area);
}

std::string DescribeSettings(const ReportedDraw& draw)
{
  std::string text;
  const auto out = std::back_inserter(text);
  fmt::format_to(out, "gen {:06x} z {:02x} pe {:02x} blend {:04x} dst {:03x} alpha {:06x} fog {}",
                 u32(bpmem.genMode.hex), u32(bpmem.zmode.hex), u32(bpmem.zcontrol.hex),
                 u32(bpmem.blendmode.hex), u32(bpmem.dstalpha.hex), u32(bpmem.alpha_test.hex),
                 u32(bpmem.fog.c_proj_fsel.fsel.Value()));
  fmt::format_to(out, " vtx {:x}.{:x}.{:x}.{:x}.{:x}", u32(draw.desc.low.Hex),
                 u32(draw.desc.high.Hex), u32(draw.vat.g0.Hex), u32(draw.vat.g1.Hex),
                 u32(draw.vat.g2.Hex));
  fmt::format_to(out, " chan {} {:x}.{:x} {:x}.{:x}", u32(xfmem.numChan.numColorChans),
                 u32(xfmem.color[0].hex), u32(xfmem.alpha[0].hex), u32(xfmem.color[1].hex),
                 u32(xfmem.alpha[1].hex));
  text += " texgen";
  const u32 num_texgens = std::min<u32>(bpmem.genMode.numtexgens, 8);
  for (u32 i = 0; i < num_texgens; ++i)
    fmt::format_to(out, " {:x}", u32(xfmem.texMtxInfo[i].hex));
  text += " tev";
  const u32 num_stages = bpmem.genMode.numtevstages + 1;
  for (u32 i = 0; i < num_stages; ++i)
  {
    const auto& stage = bpmem.combiners[i];
    fmt::format_to(out, " {:06x}.{:06x}.{:03x}", u32(stage.colorC.hex) & 0xFFFFFF,
                   u32(stage.alphaC.hex) & 0xFFFFFF,
                   bpmem.tevorders[i / 2].hex >> (i % 2 * 12) & 0xFFF);
    if (bpmem.genMode.numindstages != 0 && bpmem.tevind[i].IsActive())
      fmt::format_to(out, ".{:06x}", u32(bpmem.tevind[i].hex) & 0xFFFFFF);
  }
  text += " ksel";
  for (const auto& ksel : bpmem.tevksel.ksel)
    fmt::format_to(out, " {:06x}", u32(ksel.hex) & 0xFFFFFF);
  if (bpmem.ztex2.op != ZTexOp::Disabled)
  {
    fmt::format_to(out, " ztex {:x} {:06x} effect {} {:.4f}", u32(bpmem.ztex2.hex) & 0xF,
                   u32(bpmem.ztex1.bias), u32(draw.depth.kind), draw.depth.value);
  }
  fmt::format_to(out, "; {}, colours {}/{}", draw.program.exact ? "exact" : "approximate",
                 u32(draw.program.rgb), u32(draw.program.alpha));
  return text;
}

// The part of the EFB that a draw covers, and how deep it goes (0 is near, 1 is far).
void DescribePlace(const ReportedDraw& draw, std::string* text)
{
  std::array<float, 3> low, high;
  low.fill(1e6f);
  high.fill(-1e6f);
  u32 behind = 0;
  for (const auto& clip : draw.positions)
  {
    if (!(clip[3] > 0))
    {
      ++behind;
      continue;
    }
    constexpr float TO_EFB = TARGET_SIZE / 2 / EFB_TO_TARGET;
    const std::array<float, 3> place{
        (clip[0] / clip[3] + 1) * TO_EFB, (1 - clip[1] / clip[3]) * TO_EFB,
        1 - (-clip[2] / clip[3] - DEPTH_MARGIN) / (1 - 2 * DEPTH_MARGIN)};
    for (int c = 0; c < 3; ++c)
    {
      low[c] = std::min(low[c], place[c]);
      high[c] = std::max(high[c], place[c]);
    }
  }
  fmt::format_to(std::back_inserter(*text), " at {:.0f},{:.0f}-{:.0f},{:.0f} depth {:.4f}-{:.4f}",
                 low[0], low[1], high[0], high[1], low[2], high[2]);
  if (behind != 0)
    fmt::format_to(std::back_inserter(*text), " ({} behind)", behind);
}

std::string DescribeValues(const ReportedDraw& draw)
{
  std::string text;
  DescribePlace(draw, &text);
  const auto out = std::back_inserter(text);
  const auto& constants = Core::System::GetInstance().GetPixelShaderManager().constants;
  text += " reg";
  for (const auto& color : constants.colors)
    fmt::format_to(out, " {:x}.{:x}.{:x}.{:x}", color[0], color[1], color[2], color[3]);
  text += " konst";
  for (const auto& color : constants.kcolors)
    fmt::format_to(out, " {:x}.{:x}.{:x}.{:x}", color[0], color[1], color[2], color[3]);
  fmt::format_to(out, " amb {:08x} {:08x} mat {:08x} {:08x}", xfmem.ambColor[0], xfmem.ambColor[1],
                 xfmem.matColor[0], xfmem.matColor[1]);
  fmt::format_to(out, " shader {}{:x}.{}.{}", draw.layout.matrix_indices ? "skin " : "",
                 draw.shading.switches, draw.shading.num_spot_lights,
                 draw.shading.num_specular_lights);

  u32 lights = 0;
  for (u32 i = 0; i < std::min<u32>(xfmem.numChan.numColorChans, 2); ++i)
    lights |= xfmem.color[i].GetFullLightMask() | xfmem.alpha[i].GetFullLightMask();
  for (; lights != 0; lights &= lights - 1)
  {
    const int index = std::countr_zero(lights);
    const Light& light = xfmem.lights[index];
    fmt::format_to(out, "; light {} {:02x}{:02x}{:02x}{:02x}", index, light.color[3],
                   light.color[2], light.color[1], light.color[0]);
    for (const auto* const vector : {&light.cosatt, &light.distatt, &light.dpos, &light.ddir})
      fmt::format_to(out, " ({:.3g} {:.3g} {:.3g})", (*vector)[0], (*vector)[1], (*vector)[2]);
  }

  for (int unit = 0; unit < draw.program.num_units; ++unit)
  {
    const u32 texmap = draw.program.texmap[unit];
    const auto& registers = bpmem.tex.GetUnit(texmap);
    fmt::format_to(out, "; tex {} coord {}: {:x} {}x{} format {:x} mode {:x}", texmap,
                   draw.program.coord[unit], u32(registers.texImage3.image_base) << 5,
                   registers.texImage0.width + 1, registers.texImage0.height + 1,
                   u32(registers.texImage0.format.Value()), u32(registers.texMode0.hex));
    float scale[2];
    const C3D_Tex* const texture = LoadTexture(texmap, scale);
    if (!texture)
    {
      text += " not loaded";
      continue;
    }
    // A few texels from all over the texture. Those that the GPU has drawn are in VRAM.
    fmt::format_to(out, " -> {}x{} format {} at {}:", u32(texture->width), u32(texture->height),
                   u32(texture->fmt), fmt::ptr(texture->data));
    const u32* const words = static_cast<const u32*>(texture->data);
    const u32 num_words = texture->size / sizeof(u32);
    for (u32 i = 1; i < 6; ++i)
      fmt::format_to(out, " {:08x}", u32(words[num_words * i / 6]));
  }
  return text;
}

void Start()
{
  s_materials.clear();
  s_order.clear();
  s_last_area.clear();
  s_num_draws = s_num_unseen = s_repeats = 0;
  g_is_reporting = true;
}

void Stop()
{
  g_is_reporting = false;
  s_materials = {};
  s_order = {};
}

void Write()
{
  EndRepeats();
  NOTICE_LOG_FMT(VIDEO, "Picture: {} draws, {} of them out of sight, {} materials", s_num_draws,
                 s_num_unseen, s_materials.size());
  for (size_t i = 0; i < s_materials.size(); ++i)
  {
    const Material& material = s_materials[i];
    const auto& low = material.low;
    const auto& high = material.high;
    NOTICE_LOG_FMT(VIDEO,
                   "Picture: #{}: {} draws, {} vertices {:02x}{:02x}{:02x}{:02x}-"
                   "{:02x}{:02x}{:02x}{:02x}; {};{}",
                   i, material.draws, material.vertices, low[0], low[1], low[2], low[3], high[0],
                   high[1], high[2], high[3], material.settings, material.values);
  }
  NOTICE_LOG_FMT(VIDEO, "Picture: order{}", s_order);
}
}  // namespace

void RequestReport()
{
  if (IsDrawingVertices())
    s_state.store(ReportState::Requested, std::memory_order_release);
}

bool IsReportPending()
{
  return s_state.load(std::memory_order_acquire) != ReportState::Idle;
}

void ReportDraw(const ReportedDraw& draw)
{
  ++s_num_draws;
  if (draw.num_vertices == 0)
  {
    ++s_num_unseen;
    return;
  }

  ReportArea();
  std::string settings = DescribeSettings(draw);
  size_t index = 0;
  while (index < s_materials.size() && s_materials[index].settings != settings)
    ++index;
  if (index == s_materials.size())
  {
    if (index == MAX_MATERIALS)
    {
      AddToOrder(" ?");
      return;
    }
    s_materials.push_back({.settings = std::move(settings), .values = DescribeValues(draw)});
  }

  Material& material = s_materials[index];
  ++material.draws;
  material.vertices += draw.num_vertices;
  for (const u32 color : draw.colors)
  {
    for (size_t c = 0; c < 4; ++c)
    {
      const u8 value = u8(color >> (8 * c));
      material.low[c] = std::min(material.low[c], value);
      material.high[c] = std::max(material.high[c], value);
    }
  }

  if (s_repeats == 0 || index != s_last_material)
    AddToOrder(fmt::format(" {}", index));
  s_last_material = index;
  ++s_repeats;
}

void ReportCopy(const FramebufferCopyResolvedData& copy)
{
  // The game's draws are left out in skipped frames, but its copies aren't.
  if (FrameSkip::IsSkipping())
    return;
  const FramebufferCopyRawData& raw = copy.source_data;
  AddToOrder(fmt::format(" copy({},{}-{},{} to {:x} {}x{} format {:x})", raw.src_rect.left,
                         raw.src_rect.top, raw.src_rect.right, raw.src_rect.bottom,
                         raw.dest_address, copy.memory_width, copy.memory_height,
                         u32(copy.memory_format)));
}

void ReportClear(const MathUtil::Rectangle<int>& rc, bool color, bool alpha, bool z, u32 color_argb,
                 u32 z24)
{
  AddToOrder(fmt::format(" clear({},{}-{},{}{}{}{} {:08x} {:06x})", rc.left, rc.top, rc.right,
                         rc.bottom, color ? " colour" : "", alpha ? " alpha" : "",
                         z ? " depth" : "", color_argb, z24));
}

void OnPictureShown()
{
  switch (s_state.load(std::memory_order_acquire))
  {
  case ReportState::Requested:
    Start();
    s_state.store(ReportState::Running, std::memory_order_relaxed);
    break;
  case ReportState::Running:
    Write();
    CancelReport();
    break;
  case ReportState::Idle:
    break;
  }
}

void CancelReport()
{
  Stop();
  s_state.store(ReportState::Idle, std::memory_order_release);
}
}  // namespace SW::CTRGPU
