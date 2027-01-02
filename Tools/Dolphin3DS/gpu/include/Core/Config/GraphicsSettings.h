// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// PC test: only the settings that are used.
#pragma once
namespace Config
{
inline bool GFX_SW_USE_GPU = true;
inline bool GFX_SW_GPU_VERTICES = true;
inline bool GFX_SW_GPU_FAST_READING = true;
inline bool GFX_ENHANCE_DISABLE_COPY_FILTER = false;
inline bool Get(bool value)
{
  return value;
}
}  // namespace Config
