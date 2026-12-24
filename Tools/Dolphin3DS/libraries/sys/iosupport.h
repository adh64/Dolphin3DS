// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What Storage.cpp needs from the header of this name in devkitPro's C library.

#pragma once

#include <sys/stat.h>

struct _reent;
struct DIR_ITER;

struct devoptab_t
{
  const char* name;
  int (*open_r)(struct _reent* r, void* file, const char* path, int flags, int mode);
  int (*stat_r)(struct _reent* r, const char* path, struct stat* st);
  int (*lstat_r)(struct _reent* r, const char* path, struct stat* st);
  DIR_ITER* (*diropen_r)(struct _reent* r, DIR_ITER* state, const char* path);
};

extern "C" const devoptab_t* GetDeviceOpTab(const char* name);
extern "C" int AddDevice(const devoptab_t* device);
