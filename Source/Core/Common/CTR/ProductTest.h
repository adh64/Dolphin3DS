// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

namespace Common::CTR
{
// Counts how many multiplications have no effect when they come right behind an instruction that
// waits for memory, for the log. JitArm11::EmitProduct() has more about that. Takes about 2 ms.
std::string DescribeLostProducts();
}  // namespace Common::CTR
