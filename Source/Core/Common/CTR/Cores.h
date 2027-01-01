// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Which of the New 3DS' four cores Dolphin's threads run on. (A thread stays on the core that it's
// created for.)
//
// Core 0: the emulated CPU, and the main thread.
// Core 1: belongs to the system. In the bare metal version (Firm.h), it's ours and has the sound.
// Core 2: the video thread, and libctru's thread for the GPU's events.
// Core 3: everything else, such as sound and disc reads. Officially it's the system's, too, but
//         Luma3DS lets all applications use it. If that doesn't work, core 2 does this as well.

#include <optional>

namespace Common::CTR
{
// What threadCreate() takes for core 0, or whichever is the application's usual one.
constexpr int USUAL_CORE = -2;

// These are USUAL_CORE if there's no other to use, as on an Old 3DS.
int GetVideoCore();
int GetHelperCore();
// Also the helpers' core if the system has core 1.
int GetSoundCore();

// Tell what the next std::thread is for that the calling thread creates.
void ExpectVideoThread();
void ExpectSoundThread();
// The core for it, if somebody has told.
std::optional<int> TakeExpectedCore();
}  // namespace Common::CTR
