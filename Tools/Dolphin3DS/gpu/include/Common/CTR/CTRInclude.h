// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// PC test: the real libctru and citro3d headers.
#pragma once
#define __3DS__ 1
#include_next <Common/CTR/CTRInclude.h>
#undef __3DS__
