// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/Present.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

#include "Common/CTR/CTRInclude.h"

#include "Common/MathUtil.h"
#include "Dolphin3DS/UI/Screens.h"
#include "VideoBackends/Software/CTRGPU.h"
#include "VideoBackends/Software/SWCTRPresent.h"

namespace Dolphin3DS::Present
{
namespace
{
using UI::SCREEN_HEIGHT;
constexpr int SCREEN_WIDTH = UI::TOP_WIDTH;
std::mutex s_lock;
// Staging copy in the top screen's native layout: column-major, 240 pixels per column, bottom
// row first, RGBA8 stored as 0xRRGGBBAA. (The 3DS GPU's renderer doesn't need it.)
std::vector<u32> s_staging;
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
  const SW::CTR::PictureArea area = SW::CTR::GetPictureArea();
  const int view_x = int(area.left), view_width = int(area.right) - view_x;
  const int view_y = int(area.top), view_height = int(area.bottom) - view_y;
  s_staging.assign(SCREEN_WIDTH * SCREEN_HEIGHT, 0x000000FFu);
  for (int dx = 0; dx < view_width; ++dx)
  {
    const int sx = left + dx * src_w / view_width;
    u32* column = &s_staging[size_t(view_x + dx) * SCREEN_HEIGHT];
    for (int dy = 0; dy < view_height; ++dy)
    {
      const int sy = top + dy * src_h / view_height;
      const u8* p = rgba + (size_t(sy) * stride + sx) * 4;
      column[SCREEN_HEIGHT - 1 - view_y - dy] =
          (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | 0xFF;
    }
  }
  s_frame_ready = true;
  s_frame_count.fetch_add(1, std::memory_order_relaxed);
}

u32* GetPixels()
{
  return reinterpret_cast<u32*>(gfxGetFramebuffer(GFX_TOP, GFX_LEFT, nullptr, nullptr));
}

// Shows a picture with 400 pixels in a line, whatever the screen has.
void ShowPixels(const std::vector<u32>& picture)
{
  u32* const pixels = GetPixels();
  const size_t copies = gfxIsWide() ? 2 : 1;
  for (size_t i = 0; i < SCREEN_WIDTH * copies; ++i)
  {
    std::copy_n(&picture[i / copies * SCREEN_HEIGHT], SCREEN_HEIGHT, pixels + i * SCREEN_HEIGHT);
  }
  GSPGPU_FlushDataCache(pixels, SCREEN_WIDTH * copies * SCREEN_HEIGHT * sizeof(u32));
  gfxScreenSwapBuffers(GFX_TOP, false);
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

void EnterEmulationMode(bool is_wide, const std::function<void(UI::Canvas&)>& draw_page)
{
  std::vector<u16> page(SCREEN_WIDTH * SCREEN_HEIGHT);
  UI::Canvas canvas(page.data(), SCREEN_WIDTH, SCREEN_HEIGHT);
  draw_page(canvas);

  gfxSetScreenFormat(GFX_TOP, GSP_RGBA8_OES);
  gfxSetWide(is_wide);
  std::vector<u32> picture(page.size());
  std::ranges::transform(page, picture.begin(), [](u16 pixel) {
    const u32 red = pixel >> 11;
    const u32 green = pixel >> 5 & 0x3F;
    const u32 blue = pixel & 0x1F;
    return (red << 3 | red >> 2) << 24 | (green << 2 | green >> 4) << 16 |
           (blue << 3 | blue >> 2) << 8 | 0xFF;
  });
  for (int i = 0; i < 2; ++i)
  {
    ShowPixels(picture);
    gspWaitForVBlank();
  }
  s_emulation_mode = true;
}

void LeaveEmulationMode()
{
  s_emulation_mode = false;
  gfxSetWide(false);
  gfxSetScreenFormat(GFX_TOP, GSP_RGB565_OES);
  s_staging = {};
}

bool PresentPendingFrame()
{
  if (!s_emulation_mode)
    return false;

  {
    std::lock_guard lk(s_lock);
    if (!s_frame_ready)
      return false;
    ShowPixels(s_staging);
    s_frame_ready = false;
  }
  return true;
}

u32 GetFrameCount()
{
  return s_frame_count.load(std::memory_order_relaxed) + SW::CTRGPU::GetFrameCount();
}
}  // namespace Dolphin3DS::Present
