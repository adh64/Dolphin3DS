// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// POSIX functions that newlib declares but devkitARM's libsysbase does not implement.

#include <cerrno>
#include <cstring>
#include <mutex>

#include <sys/types.h>
#include <unistd.h>

namespace
{
// pread/pwrite are emulated with lseek, so serialize them to keep the file offset consistent.
std::mutex s_positional_io_lock;
}  // namespace

extern "C" {

ssize_t pread(int fd, void* buf, size_t count, off_t offset)
{
  std::lock_guard lk(s_positional_io_lock);
  const off_t saved = lseek(fd, 0, SEEK_CUR);
  if (saved == off_t(-1) || lseek(fd, offset, SEEK_SET) == off_t(-1))
    return -1;
  const ssize_t result = read(fd, buf, count);
  const int saved_errno = errno;
  lseek(fd, saved, SEEK_SET);
  errno = saved_errno;
  return result;
}

ssize_t pwrite(int fd, const void* buf, size_t count, off_t offset)
{
  std::lock_guard lk(s_positional_io_lock);
  const off_t saved = lseek(fd, 0, SEEK_CUR);
  if (saved == off_t(-1) || lseek(fd, offset, SEEK_SET) == off_t(-1))
    return -1;
  const ssize_t result = write(fd, buf, count);
  const int saved_errno = errno;
  lseek(fd, saved, SEEK_SET);
  errno = saved_errno;
  return result;
}

// POSIX dirname(): may modify `path`, returns a pointer into it or to a static string.
char* dirname(char* path)
{
  static char dot[] = ".";
  static char slash[] = "/";
  if (!path || !*path)
    return dot;

  size_t length = std::strlen(path);
  while (length > 1 && path[length - 1] == '/')
    --length;
  while (length > 0 && path[length - 1] != '/')
    --length;
  if (length == 0)
    return dot;
  while (length > 1 && path[length - 1] == '/')
    --length;
  // Keep "sdmc:/" style device roots intact.
  if (length > 0 && path[length - 1] == ':')
    ++length;
  if (length == 1 && path[0] == '/')
    return slash;
  path[length] = '\0';
  return path;
}

}  // extern "C"
