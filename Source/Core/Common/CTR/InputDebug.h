// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Nintendo 3DS: counters that follow a button press from the 3DS through Dolphin to the game, so
// the in-game panel can show where input stops. Written on the emulation thread, read by the
// frontend once a second.

#pragma once

#include <atomic>

#include "Common/CommonTypes.h"

namespace Common::CTR::InputDebug
{
// 3DS buttons (libctru KEY_* bits) as Dolphin's 3DS input device last read them.
inline std::atomic<u32> s_keys_held{0};
inline std::atomic<u32> s_device_reads{0};

// Result of the last input gate update: -1 never updated, 0 closed, 1 open.
inline std::atomic<int> s_gate{-1};

// GameCube controller 1 as sent to the game. s_gc_connected: -1 never polled, 0 no, 1 yes.
inline std::atomic<u32> s_gc_buttons{0};
inline std::atomic<int> s_gc_connected{-1};
inline std::atomic<u32> s_gc_polls{0};

// Wii Remote 1. s_wii_link: -1 never updated, 0 no link, 1 waiting for a button to connect,
// 2 connected and sending input.
inline std::atomic<u32> s_wii_buttons{0};
inline std::atomic<int> s_wii_link{-1};
inline std::atomic<u32> s_wii_updates{0};
}  // namespace Common::CTR::InputDebug
