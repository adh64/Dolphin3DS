// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace Dolphin3DS
{
// Measures how long the 3DS' CPU takes for small pieces of code, and writes that to the log. The
// JIT's instruction order and the video code's copy loops depend on these numbers. Takes about a
// tenth of a second, and does nothing when called again.
void LogCpuSpeed();
}  // namespace Dolphin3DS
