// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/Display.h"

#include "Common/CTR/CTRInclude.h"
#include "Common/CommonTypes.h"
#include "Dolphin3DS/UI/Screens.h"

namespace Dolphin3DS::Display
{
namespace
{
std::recursive_mutex s_lock;
aptHookCookie s_apt_hook;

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
  gfxInit(GSP_RGBA8_OES, GSP_RGB565_OES, false);
  gfxSetScreenFormat(GFX_TOP, GSP_RGB565_OES);
  aptHook(&s_apt_hook, OnAptEvent, nullptr);
}

void Shutdown()
{
  aptUnhook(&s_apt_hook);
  gfxExit();
}

Picture::Picture(Screen screen)
    : m_lock(s_lock), m_screen(screen),
      m_canvas(GetPixels(screen), GetWidth(screen), UI::SCREEN_HEIGHT)
{
}

Picture::~Picture()
{
  GSPGPU_FlushDataCache(GetPixels(m_screen), GetWidth(m_screen) * UI::SCREEN_HEIGHT * sizeof(u16));
  gfxScreenSwapBuffers(GetGfxScreen(m_screen), false);
}

void TakeOver()
{
  s_lock.lock();
}
}  // namespace Dolphin3DS::Display
