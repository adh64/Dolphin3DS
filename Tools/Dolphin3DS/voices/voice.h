// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include "Common/CommonTypes.h"
extern u32 g_whole_frames;
void OriginalGC(void*, s32 (*)[160], u32, const s16*, bool);
void OriginalWii(void*, s32 (*)[160], u32, const s16*, bool);
void NewGC(void*, s32 (*)[160], u32, const s16*, bool);
void NewWii(void*, s32 (*)[160], u32, const s16*, bool);
