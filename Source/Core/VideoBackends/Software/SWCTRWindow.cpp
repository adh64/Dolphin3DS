// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Nintendo 3DS implementation of SWOGLWindow. There is no OpenGL on the 3DS (the PICA200 is driven
// through citro3d), so the software renderer's output is passed to a frontend callback instead.

#include "VideoBackends/Software/SWOGLWindow.h"

#include <atomic>

#include "Common/GL/GLContext.h"
#include "Common/Logging/Log.h"
#include "Common/WindowSystemInfo.h"

#include "Core/Config/SYSCONFSettings.h"
#include "Core/System.h"

#include "VideoBackends/Software/SWCTRPresent.h"
#include "VideoBackends/Software/SWTexture.h"

namespace SW::CTR
{
static std::atomic<PresentCallback> s_present_callback{nullptr};
static std::atomic<bool> s_is_stretched{false};

void SetPresentCallback(PresentCallback callback)
{
  s_present_callback.store(callback);
}

PresentCallback GetPresentCallback()
{
  return s_present_callback.load();
}

PictureArea GetPictureArea()
{
  if (s_is_stretched.load(std::memory_order_relaxed))
    return {0, 0, 400, 240};
  const bool is_wide =
      Core::System::GetInstance().IsWii() && Config::Get(Config::SYSCONF_WIDESCREEN);
  return is_wide ? PictureArea{0, 7.5f, 400, 232.5f} : PictureArea{40, 0, 360, 240};
}

void SetStretched(bool is_stretched)
{
  s_is_stretched.store(is_stretched, std::memory_order_relaxed);
}
}  // namespace SW::CTR

SWOGLWindow::SWOGLWindow() = default;
SWOGLWindow::~SWOGLWindow() = default;

std::unique_ptr<SWOGLWindow> SWOGLWindow::Create(const WindowSystemInfo& wsi)
{
  std::unique_ptr<SWOGLWindow> window(new SWOGLWindow());
  if (!window->Initialize(wsi))
    return nullptr;
  return window;
}

bool SWOGLWindow::IsHeadless() const
{
  return SW::CTR::GetPresentCallback() == nullptr;
}

bool SWOGLWindow::Initialize(const WindowSystemInfo& wsi)
{
  // No GL context: m_gl_context stays null and SWGfx uses a fixed backbuffer size.
  INFO_LOG_FMT(VIDEO, "Software renderer presenting through the Dolphin3DS frontend");
  return true;
}

void SWOGLWindow::ShowImage(const AbstractTexture* image,
                            const MathUtil::Rectangle<int>& xfb_region)
{
  const SW::CTR::PresentCallback callback = SW::CTR::GetPresentCallback();
  if (!callback)
    return;

  const SW::SWTexture* sw_image = static_cast<const SW::SWTexture*>(image);
  const TextureConfig& config = sw_image->GetConfig();
  callback(sw_image->GetData(0, 0), config.width, config.height, config.width, xfb_region);
}
