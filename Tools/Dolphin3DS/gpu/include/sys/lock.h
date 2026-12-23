// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// PC test: what libctru's headers need from newlib.
#pragma once
#include <stdint.h>
typedef int32_t _LOCK_T;
typedef struct
{
  int32_t lock;
  uint32_t thread_tag;
  uint32_t counter;
} _LOCK_RECURSIVE_T;
typedef uint32_t _COND_T;
typedef void* _fpos_t_unused;
