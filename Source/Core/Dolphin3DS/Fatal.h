// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Common/CTR/CTRInclude.h"

// Error reporting and exit handling for Dolphin3DS.
//
// Dolphin reports problems through message alerts (PanicAlert...), and a few of its code paths
// then call exit(). A C++ exception nobody catches ends in std::terminate() and abort(). On the
// 3DS each of these used to end the app with no message, and libctru's exit code unmapped the heap
// while other threads (libctru's GSP and DSP threads, Dolphin's own) were still running, so Luma
// caught a data abort in whichever woke up first and showed a crash dump instead.
//
// Now alerts are printed on the bottom screen and kept, an unexpected exit shows the reason and
// the last alerts and waits for START, and the heap is left mapped until the process ends.
namespace Dolphin3DS::Fatal
{
// Call once, right after the bottom screen console is set up.
void Install(PrintConsole* bottom_console);

// Call right before main() returns, so that the exit isn't reported as unexpected.
void MarkCleanExit();

// True while the error screen is up. The main loops pause so they don't draw over it.
bool InProgress();
}  // namespace Dolphin3DS::Fatal
