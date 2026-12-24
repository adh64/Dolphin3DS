// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include "Common/CommonTypes.h"
void Trace(const char* what, u32 a, u32 b);
void AddBlock(u32 address);
extern u32 g_poll_lines;
extern bool g_has_disc;
