// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Hook used by the Nintendo 3DS frontend to receive finished frames from the software renderer.
// The 3DS has no OpenGL, so instead of SWOGLWindow drawing through GL, every XFB is handed to the
// frontend (Source/Core/Dolphin3DS), which scales it onto the top screen.

#pragma once

#include "Common/CommonTypes.h"
#include "Common/MathUtil.h"

namespace SW::CTR
{
// Called on the GPU thread. `rgba` points to `height` rows of `stride` RGBA8 pixels. `region` is
// the part of the image that holds the visible XFB.
using PresentCallback = void (*)(const u8* rgba, u32 width, u32 height, u32 stride,
                                 const MathUtil::Rectangle<int>& region);

void SetPresentCallback(PresentCallback callback);
PresentCallback GetPresentCallback();

// Where a game's picture goes, in pixels of the top screen, which are 400x240 here (see
// gfxIsWide()). It has the shape that it would have on a TV: 4:3, or 16:9 for Wii games if the Wii
// is set to that. Everything around it is black.
struct PictureArea
{
  float left;
  float top;
  float right;
  float bottom;
};
PictureArea GetPictureArea();
// Fills the whole screen instead.
void SetStretched(bool is_stretched);
}  // namespace SW::CTR
