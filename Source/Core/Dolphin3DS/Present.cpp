// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/Present.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

#include "Common/CTR/CTRInclude.h"

#include "Common/MathUtil.h"
#include "VideoBackends/Software/CTRGPU.h"
#include "VideoBackends/Software/SWCTRPresent.h"

namespace Dolphin3DS::Present
{
namespace
{
constexpr int SCREEN_WIDTH = 400;
constexpr int SCREEN_HEIGHT = 240;
// GameCube games are 4:3; letterbox into 320x240 in the middle of the top screen.
constexpr int VIEW_WIDTH = 320;
constexpr int VIEW_X = (SCREEN_WIDTH - VIEW_WIDTH) / 2;

std::mutex s_lock;
// Staging copy in the top screen's native layout: column-major, 240 pixels per column, bottom
// row first, RGBA8 stored as 0xRRGGBBAA.
std::vector<u32> s_staging(SCREEN_WIDTH* SCREEN_HEIGHT);
bool s_frame_ready = false;
std::atomic<u32> s_frame_count{0};
bool s_emulation_mode = false;

void OnFrame(const u8* rgba, u32 width, u32 height, u32 stride,
             const MathUtil::Rectangle<int>& region)
{
  int left = std::clamp(region.left, 0, int(width));
  int top = std::clamp(region.top, 0, int(height));
  int right = std::clamp(region.right, left + 1, int(width));
  int bottom = std::clamp(region.bottom, top + 1, int(height));
  const int src_w = right - left;
  const int src_h = bottom - top;

  std::lock_guard lk(s_lock);
  std::fill(s_staging.begin(), s_staging.end(), 0x000000FFu);
  for (int dx = 0; dx < VIEW_WIDTH; ++dx)
  {
    const int sx = left + dx * src_w / VIEW_WIDTH;
    u32* column = &s_staging[size_t(VIEW_X + dx) * SCREEN_HEIGHT];
    for (int dy = 0; dy < SCREEN_HEIGHT; ++dy)
    {
      const int sy = top + dy * src_h / SCREEN_HEIGHT;
      const u8* p = rgba + (size_t(sy) * stride + sx) * 4;
      column[SCREEN_HEIGHT - 1 - dy] =
          (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | 0xFF;
    }
  }
  s_frame_ready = true;
  s_frame_count.fetch_add(1, std::memory_order_relaxed);
}
}  // namespace

void Initialize()
{
  SW::CTR::SetPresentCallback(OnFrame);
}

void Shutdown()
{
  SW::CTR::SetPresentCallback(nullptr);
}

void EnterEmulationMode()
{
  if (s_emulation_mode)
    return;
  gfxSetScreenFormat(GFX_TOP, GSP_RGBA8_OES);
  gfxSetDoubleBuffering(GFX_TOP, true);
  for (int i = 0; i < 2; ++i)
  {
    u16 w, h;
    std::memset(gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &w, &h), 0, size_t(w) * h * 4);
    gfxFlushBuffers();
    gfxSwapBuffers();
  }
  s_emulation_mode = true;
}

void LeaveEmulationMode()
{
  s_emulation_mode = false;
}

bool PresentPendingFrame()
{
  if (!s_emulation_mode)
    return false;

  {
    std::lock_guard lk(s_lock);
    if (!s_frame_ready)
      return false;
    u16 w, h;
    u8* fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &w, &h);
    std::memcpy(fb, s_staging.data(), s_staging.size() * sizeof(u32));
    s_frame_ready = false;
  }
  gfxFlushBuffers();
  gfxSwapBuffers();
  return true;
}

u32 GetFrameCount()
{
  return s_frame_count.load(std::memory_order_relaxed) + SW::CTRGPU::GetFrameCount();
}
}  // namespace Dolphin3DS::Present
