// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// What Storage.cpp and CardFolders.cpp need from the header of this name in devkitPro's C library.

#pragma once

#include <cstddef>
#include <sys/stat.h>
#include <sys/types.h>

struct _reent
{
  int _errno;
  void* deviceData;
};

struct DIR_ITER
{
  int device;
  void* dirStruct;
};

struct devoptab_t
{
  const char* name;
  size_t structSize;
  int (*open_r)(struct _reent* r, void* file, const char* path, int flags, int mode);
  int (*close_r)(struct _reent* r, void* file);
  ssize_t (*write_r)(struct _reent* r, void* file, const char* data, size_t length);
  ssize_t (*read_r)(struct _reent* r, void* file, char* data, size_t length);
  off_t (*seek_r)(struct _reent* r, void* file, off_t position, int whence);
  int (*fstat_r)(struct _reent* r, void* file, struct stat* st);
  int (*stat_r)(struct _reent* r, const char* path, struct stat* st);
  int (*unlink_r)(struct _reent* r, const char* path);
  int (*rename_r)(struct _reent* r, const char* old_path, const char* new_path);
  int (*mkdir_r)(struct _reent* r, const char* path, int mode);
  size_t dirStateSize;
  DIR_ITER* (*diropen_r)(struct _reent* r, DIR_ITER* state, const char* path);
  int (*dirreset_r)(struct _reent* r, DIR_ITER* state);
  int (*dirnext_r)(struct _reent* r, DIR_ITER* state, char* name, struct stat* st);
  int (*dirclose_r)(struct _reent* r, DIR_ITER* state);
  int (*ftruncate_r)(struct _reent* r, void* file, off_t length);
  int (*fsync_r)(struct _reent* r, void* file);
  void* deviceData;
  int (*rmdir_r)(struct _reent* r, const char* path);
  int (*lstat_r)(struct _reent* r, const char* path, struct stat* st);
};

extern "C" const devoptab_t* GetDeviceOpTab(const char* name);
extern "C" int AddDevice(const devoptab_t* device);
