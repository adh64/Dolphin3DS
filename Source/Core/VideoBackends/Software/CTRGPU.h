// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Draws with the 3DS GPU (PICA200) instead of rasterising on the CPU, into a half-resolution EFB in
// VRAM. The GPU does the per-pixel work (textures, colour combiners, depth, blending), and usually
// also the matrices: then Dolphin's software pipeline isn't used, and the game's vertices come in
// through DirectDraw. Otherwise that pipeline transforms, lights and clips them, and hands over
// finished triangles.
// All entry points run on the video thread, unless noted otherwise.

#pragma once

#include "Common/CommonTypes.h"
#include "Common/MathUtil.h"

struct FramebufferCopyResolvedData;
struct OutputVertexData;

namespace SW::CTRGPU
{
// True when the GPU renderer is switched on and started. Starts it on first use.
bool IsActive();
void Shutdown();

// Before the GPU gets the game's vertices, it has to draw a test picture correctly. If the console
// hung while it did that, vertices stay on the CPU from then on, until this is called. Any thread.
void AllowGpuVertexTest();

void BeginBatch();
void AddTriangle(const OutputVertexData* v0, const OutputVertexData* v1,
                 const OutputVertexData* v2);
void EndBatch();

void ClearEfb(const MathUtil::Rectangle<int>& rc, bool color, bool alpha, bool z, u32 color_argb,
              u32 z24);
// Makes an EFB copy that stays in VRAM and is used when the game draws with it. Returns false if
// the copy has to go to emulated RAM instead. OnCopiedToRam() is for when that is done.
bool CopyEfb(const FramebufferCopyResolvedData& copy);
void OnCopiedToRam(const FramebufferCopyResolvedData& copy);
// Copies the GPU's EFB into the software EFB so an EFB copy or peek sees the drawn pixels.
void ReadbackEfb(const MathUtil::Rectangle<int>& rc, bool depth);
// Shows the EFB on the top screen (instead of copying it to an XFB in RAM).
void PresentEfb(const MathUtil::Rectangle<int>& rc);

// Describes the next picture in the log: what the game draws, and all the settings that decide what
// it looks like. Any thread.
void RequestReport();
// Whether there is still something to wait for after that. Any thread.
bool IsReportPending();

// Shows the last picture on the top screen if it's finished and the video thread hasn't done that
// yet. Main thread.
void ShowFinishedPicture();
// Frames shown by the GPU renderer, for the status panel. Any thread.
u32 GetFrameCount();
// Whether the GPU renderer is running, and whether the GPU gets the game's vertices. Any thread.
bool IsRunning();
bool IsDrawingVertices();
}  // namespace SW::CTRGPU
