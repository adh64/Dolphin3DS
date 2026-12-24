// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "Dolphin3DS/UI/Canvas.h"

namespace Dolphin3DS::UI::Theme
{
constexpr Color ACCENT{27, 177, 234};  // the blue of the app's icon

// The top screen's background, from top to bottom.
constexpr Color SKY{29, 161, 222};
constexpr Color SEA{12, 82, 142};
constexpr Color WAVE{6, 42, 88};

// The bottom screen's. These are shades that RGB565 has, so they don't get a tint.
constexpr Color BACKGROUND{16, 20, 33};
constexpr Color PANEL{25, 32, 49};
constexpr Color PANEL_BRIGHT{41, 53, 74};

constexpr Color WHITE{255, 255, 255};
constexpr Color TEXT{240, 244, 248};
constexpr Color TEXT_SOFT{150, 166, 184};

constexpr Color GOOD{61, 201, 129};
constexpr Color WARNING{250, 178, 60};
constexpr Color BAD{240, 92, 92};
}  // namespace Dolphin3DS::UI::Theme
