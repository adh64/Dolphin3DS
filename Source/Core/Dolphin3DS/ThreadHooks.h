// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

namespace Dolphin3DS::ThreadHooks
{
// Must be called from main() before any std::thread is created.
// Threads created by the main thread run on core 0: the main loop and the emulated CPU, which
// Dolphin runs on the thread that the main thread starts. Threads created by Dolphin's own threads
// run on others, see Common/CTR/Cores.h.
void Initialize();
}  // namespace Dolphin3DS::ThreadHooks

// Called by Common::SetCurrentThreadName: gives the emulation's busy threads a lower priority.
extern "C" void Dolphin3DS_OnThreadNamed(const char* name);
