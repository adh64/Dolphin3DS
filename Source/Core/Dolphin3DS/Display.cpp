// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/Display.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>

#include "Common/CTR/CTRInclude.h"
#include "Common/CTR/Firm.h"
#include "Common/CommonTypes.h"
#include "Dolphin3DS/Settings.h"
#include "Dolphin3DS/UI/Screens.h"

namespace Dolphin3DS::Display
{
namespace
{
std::recursive_mutex s_lock;

// The bare metal version has the screens' pixels in video memory. The CPU takes long to read from
// there, and drawing reads a lot, so that happens in normal memory first. There's one for each of a
// screen's two pictures.
struct DrawingBuffer
{
  const u16* screen_pixels = nullptr;
  std::unique_ptr<u16[]> pixels;
};
std::array<std::array<DrawingBuffer, 2>, 2> s_drawing_buffers;

aptHookCookie s_apt_hook;
std::atomic<bool> s_is_game_running{false};

gfxScreen_t GetGfxScreen(Screen screen)
{
  return screen == Screen::Top ? GFX_TOP : GFX_BOTTOM;
}

int GetWidth(Screen screen)
{
  return screen == Screen::Top ? UI::TOP_WIDTH : UI::BOTTOM_WIDTH;
}

u16* GetPixels(Screen screen)
{
  return reinterpret_cast<u16*>(
      gfxGetFramebuffer(GetGfxScreen(screen), GFX_LEFT, nullptr, nullptr));
}

size_t GetPixelCount(Screen screen)
{
  return size_t(GetWidth(screen)) * UI::SCREEN_HEIGHT;
}

u16* GetDrawingPixels(Screen screen)
{
  u16* const pixels = GetPixels(screen);
  for (DrawingBuffer& buffer : s_drawing_buffers[static_cast<size_t>(screen)])
  {
    if (!buffer.pixels)
      break;
    if (!buffer.screen_pixels)
      buffer.screen_pixels = pixels;
    if (buffer.screen_pixels == pixels)
      return buffer.pixels.get();
  }
  return pixels;
}

// The last pictures are still there after the HOME Menu or sleep mode, but they only come back to
// the screens when the app says so.
void OnAptEvent(APT_HookType type, void*)
{
  if (type != APTHOOK_ONRESTORE && type != APTHOOK_ONWAKEUP)
    return;
  for (const gfxScreen_t screen : {GFX_TOP, GFX_BOTTOM})
  {
    // Without double buffering, this shows the same picture again instead of the next one.
    gfxSetDoubleBuffering(screen, false);
    gfxScreenSwapBuffers(screen, false);
    gfxSetDoubleBuffering(screen, true);
  }
}
}  // namespace

void Initialize()
{
  // Games need the top screen with 4 bytes per pixel, and libctru gets new memory for the pixels
  // whenever they get larger. With this, there's enough from the start.
  const bool in_video_memory = Common::CTR::Firm::IsBareMetal();
  if (in_video_memory)
  {
    for (const Screen screen : {Screen::Top, Screen::Bottom})
    {
      for (DrawingBuffer& buffer : s_drawing_buffers[static_cast<size_t>(screen)])
        buffer.pixels = std::make_unique<u16[]>(GetPixelCount(screen));
    }
  }
  gfxInit(GSP_RGBA8_OES, GSP_RGB565_OES, in_video_memory);
  gfxSetScreenFormat(GFX_TOP, GSP_RGB565_OES);
  aptHook(&s_apt_hook, OnAptEvent, nullptr);
}

void Shutdown()
{
  aptUnhook(&s_apt_hook);
  gfxExit();
}

void UpdateBrightness()
{
  const u32 lowest = s_is_game_running.load(std::memory_order_relaxed) ? 0 : 1;
  for (const Screen screen : {Screen::Top, Screen::Bottom})
  {
    Common::CTR::Firm::SetBrightness(static_cast<u32>(screen),
                                     std::max(Settings::GetBrightness(screen), lowest));
  }
}

void SetGameIsRunning(bool is_running)
{
  s_is_game_running.store(is_running, std::memory_order_relaxed);
  UpdateBrightness();
}

Picture::Picture(Screen screen)
    : m_lock(s_lock), m_screen(screen),
      m_canvas(GetDrawingPixels(screen), GetWidth(screen), UI::SCREEN_HEIGHT)
{
}

Picture::~Picture()
{
  u16* const pixels = GetPixels(m_screen);
  const size_t size = GetPixelCount(m_screen) * sizeof(u16);
  if (const u16* const drawn = GetDrawingPixels(m_screen); drawn != pixels)
    std::memcpy(pixels, drawn, size);
  else
    GSPGPU_FlushDataCache(pixels, size);
  gfxScreenSwapBuffers(GetGfxScreen(m_screen), false);
}

void TakeOver()
{
  s_lock.lock();
}
}  // namespace Dolphin3DS::Display
