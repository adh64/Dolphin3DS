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
}  // namespace SW::CTR
