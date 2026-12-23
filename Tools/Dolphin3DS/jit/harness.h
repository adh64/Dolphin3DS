// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
#include <malloc.h>
#include <map>
#include "Common/CommonTypes.h"
#include "Core/HLE/HLE.h"
namespace HLE
{
extern std::map<u32, HookFunction> g_test_hooks;
extern std::map<u32, HookType> g_test_hook_types;
}  // namespace HLE

// Called when the game's commands so far should have reached the GPU.
extern void (*g_flush_gpu)();
