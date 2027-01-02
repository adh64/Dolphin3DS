// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "app/console.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <sys/iosupport.h>
#include <sys/mman.h>
#include <thread>
#include <utility>

#include "Common/CTR/Firm.h"

namespace Console
{
namespace
{
constexpr int HEIGHT = 240;

struct ScreenState
{
  int width;
  GSPGPU_FramebufferFormat format = GSP_BGR8_OES;
  // For each buffer: its pixels, in what format they were shown, and whether the GPU can see them.
  std::array<std::vector<u8>, 2> pixels;
  std::array<GSPGPU_FramebufferFormat, 2> shown_format{};
  std::array<size_t, 2> flushed{};
  int back = 0;
  bool has_double_buffering = true;
  // 1, or 2 if it shows 800 pixels in a line
  int columns_per_pixel = 1;
  // Something else is on the screen until the app shows a picture again.
  bool is_covered = false;
};
std::mutex s_screen_lock;
// The CPU writes there without its cache.
bool s_is_in_video_memory = false;
std::array<ScreenState, 2> s_screens{ScreenState{.width = 400}, ScreenState{.width = 320}};
std::string s_picture_folder;

// In memory that all processes share.
std::atomic<int>* const s_num_failures =
    new (mmap(nullptr, sizeof(std::atomic<int>), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS,
              -1, 0)) std::atomic<int>(0);

// Whose turn it is.
std::mutex s_lock;
std::condition_variable s_changed;
bool s_is_script_running = false;
bool s_is_scripts_turn = false;
std::thread s_script;

std::atomic<bool> s_is_closed = false;
aptHookCookie* s_apt_hook = nullptr;
std::atomic<bool> s_is_home_allowed{true};
std::atomic<bool> s_is_home_rejected{false};
std::atomic<bool> s_is_bare_metal{false};

// Milliseconds.
std::atomic<u64> s_time = 3'900'000'000'000;

u32 s_keys = 0;  // what the script presses
u32 s_scanned_keys = 0;
u32 s_last_keys = 0;
touchPosition s_touch{};
u32 s_repeat_delay = 30;
u32 s_repeat_interval = 15;
u32 s_repeat_countdown = 0;
u32 s_repeated_keys = 0;

bool s_has_bundled_files = true;
bool s_has_memory_for_threads = true;
// The device "romfs:".
const devoptab_t* s_bundled_files = nullptr;

int GetBytesPerPixel(GSPGPU_FramebufferFormat format)
{
  return format == GSP_RGBA8_OES ? 4 : format == GSP_BGR8_OES ? 3 : 2;
}

// Ends the script's turn, and waits for the next one.
void NextFrame()
{
  std::unique_lock lk(s_lock);
  s_is_scripts_turn = false;
  s_changed.notify_all();
  s_changed.wait(lk, [] { return s_is_scripts_turn; });
}
}  // namespace

void SetMemory(u32 megabytes)
{
  // The kernel has this page for all programs.
  auto* const config = static_cast<osKernelConfig_s*>(
      mmap(reinterpret_cast<void*>(OS_KERNELCFG_VADDR), 0x1000, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0));
  if (config == MAP_FAILED)
    std::abort();
  config->memregion_sz[0] = megabytes << 20;
}

void SetBundledFiles(bool exist)
{
  s_has_bundled_files = exist;
}

void SetMemoryForThreads(bool exists)
{
  s_has_memory_for_threads = exists;
}

void Start(std::function<void()> script)
{
  s_is_script_running = true;
  s_script = std::thread([script = std::move(script)] {
    {
      std::unique_lock lk(s_lock);
      s_changed.wait(lk, [] { return s_is_scripts_turn; });
    }
    script();
    std::lock_guard lk(s_lock);
    s_keys = 0;
    s_is_script_running = false;
    s_is_scripts_turn = false;
    s_changed.notify_all();
  });
  s_script.detach();
}

void Hold(u32 keys, int frames)
{
  s_keys = keys;
  for (int i = 0; i < frames; ++i)
    NextFrame();
  s_keys = 0;
}

void Wait(int frames)
{
  Hold(0, frames);
}

void Press(u32 keys)
{
  Hold(keys, 3);
  Wait(2);
}

void Touch(int x, int y)
{
  s_touch.px = x;
  s_touch.py = y;
  Press(KEY_TOUCH);
}

void SetBareMetal(bool is_bare_metal)
{
  s_is_bare_metal = is_bare_metal;
}

bool IsBareMetal()
{
  return s_is_bare_metal;
}

void PressHome(int frames)
{
  if (s_is_bare_metal)
  {
    Hold(Common::CTR::Firm::KEY_HOME, frames);
    Wait(2);
    return;
  }
  if (!s_is_home_allowed)
  {
    s_is_home_rejected = true;
    Wait(frames);
    return;
  }
  GoHome();
}

void GoHome()
{
  if (s_apt_hook)
    s_apt_hook->callback(APTHOOK_ONSUSPEND, s_apt_hook->param);
  {
    std::lock_guard lk(s_screen_lock);
    for (ScreenState& screen : s_screens)
      screen.is_covered = true;
  }
  if (s_apt_hook)
    s_apt_hook->callback(APTHOOK_ONRESTORE, s_apt_hook->param);
  Wait(2);
}

void Close()
{
  s_is_closed = true;
}

void SetPictureFolder(std::string folder)
{
  s_picture_folder = std::move(folder);
}

std::vector<u32> GetPixels(gfxScreen_t which)
{
  // The app may still be drawing on another thread.
  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  std::lock_guard lk(s_screen_lock);
  const ScreenState& screen = s_screens[which];
  const int front = screen.back ^ 1;
  const GSPGPU_FramebufferFormat format = screen.shown_format[front];
  std::vector<u32> pixels(screen.width * HEIGHT);
  if (screen.is_covered)
    return pixels;
  for (int x = 0; x < screen.width; ++x)
  {
    for (int y = 0; y < HEIGHT; ++y)
    {
      // From the bottom up, column by column.
      const u8* const pixel =
          screen.pixels[front].data() +
          (x * screen.columns_per_pixel * HEIGHT + HEIGHT - 1 - y) * GetBytesPerPixel(format);
      u32& result = pixels[y * screen.width + x];
      if (format == GSP_RGBA8_OES)
      {
        result = pixel[3] << 16 | pixel[2] << 8 | pixel[1];
      }
      else
      {
        const u32 value = pixel[0] | pixel[1] << 8;
        result = ((value >> 11) * 255 / 31) << 16 | ((value >> 5 & 63) * 255 / 63) << 8 |
                 (value & 31) * 255 / 31;
      }
    }
  }
  return pixels;
}

void SavePicture(const std::string& name)
{
  if (s_picture_folder.empty())
    return;
  constexpr int WIDTH = 400;
  std::vector<u32> picture(WIDTH * 2 * HEIGHT, 0);
  for (const gfxScreen_t which : {GFX_TOP, GFX_BOTTOM})
  {
    const std::vector<u32> pixels = GetPixels(which);
    const int width = static_cast<int>(pixels.size()) / HEIGHT;
    for (int y = 0; y < HEIGHT; ++y)
    {
      std::copy_n(&pixels[y * width], width,
                  &picture[(which * HEIGHT + y) * WIDTH + (WIDTH - width) / 2]);
    }
  }

  const std::string path = s_picture_folder + "/" + name + ".bmp";
  std::FILE* const file = std::fopen(path.c_str(), "wb");
  if (!file)
    return Fail("Can't write " + path);
  // (A height below zero means that the first row is the one at the top.)
  const u32 size = static_cast<u32>(picture.size() * sizeof(u32));
  const u32 header[] = {54 + size, 0, 54, 40, WIDTH, static_cast<u32>(-2 * HEIGHT), 32 << 16 | 1, 0,
                        0,         0, 0,  0,  0};
  std::fwrite("BM", 1, 2, file);
  std::fwrite(header, 1, sizeof(header), file);
  std::fwrite(picture.data(), 1, size, file);
  std::fclose(file);
}

void Fail(const std::string& text)
{
  std::printf("  FAILED: %s\n", text.c_str());
  std::fflush(stdout);
  ++*s_num_failures;
}

int GetNumFailures()
{
  return *s_num_failures;
}
}  // namespace Console

using namespace Console;

extern "C" {
u32 __ctru_heap = 0;
u32 __ctru_heap_size = 71 << 20;
u32 __ctru_linear_heap = 0;
u32 __ctru_linear_heap_size = 16 << 20;
void (*__system_retAddr)(void) = nullptr;

// ---- Screens ----

void gfxInit(GSPGPU_FramebufferFormat top, GSPGPU_FramebufferFormat bottom, bool is_in_video_memory)
{
  s_is_in_video_memory = is_in_video_memory;
  gfxSetScreenFormat(GFX_TOP, top);
  gfxSetScreenFormat(GFX_BOTTOM, bottom);
}

void gfxExit()
{
}

void gfxSetWide(bool enable)
{
  std::lock_guard lk(s_screen_lock);
  s_screens[GFX_TOP].columns_per_pixel = enable ? 2 : 1;
}

bool gfxIsWide()
{
  std::lock_guard lk(s_screen_lock);
  return s_screens[GFX_TOP].columns_per_pixel == 2;
}

void gfxSetScreenFormat(gfxScreen_t which, GSPGPU_FramebufferFormat format)
{
  std::lock_guard lk(s_screen_lock);
  ScreenState& screen = s_screens[which];
  screen.format = format;
  // (It always has room for the wide mode.)
  const size_t size = screen.width * (which == GFX_TOP ? 2 : 1) * HEIGHT * GetBytesPerPixel(format);
  for (std::vector<u8>& pixels : screen.pixels)
  {
    if (pixels.size() < size)
      pixels.assign(size, 0);
  }
}

u8* gfxGetFramebuffer(gfxScreen_t which, gfx3dSide_t, u16*, u16*)
{
  std::lock_guard lk(s_screen_lock);
  return s_screens[which].pixels[s_screens[which].back].data();
}

Result GSPGPU_FlushDataCache(const void* address, u32 size)
{
  std::lock_guard lk(s_screen_lock);
  for (ScreenState& screen : s_screens)
  {
    for (size_t i = 0; i < 2; ++i)
    {
      if (screen.pixels[i].data() == address)
        screen.flushed[i] = size;
    }
  }
  return 0;
}

void gfxSetDoubleBuffering(gfxScreen_t which, bool enable)
{
  std::lock_guard lk(s_screen_lock);
  s_screens[which].has_double_buffering = enable;
}

void gfxScreenSwapBuffers(gfxScreen_t which, bool)
{
  std::lock_guard lk(s_screen_lock);
  ScreenState& screen = s_screens[which];
  screen.is_covered = false;
  if (!screen.has_double_buffering)
  {
    // The same picture again.
    screen.shown_format[screen.back ^ 1] = screen.format;
    return;
  }
  const size_t size =
      screen.width * screen.columns_per_pixel * HEIGHT * GetBytesPerPixel(screen.format);
  if (std::exchange(screen.flushed[screen.back], 0) < size && !s_is_in_video_memory)
    Fail("A picture was shown without flushing all of its pixels");
  screen.shown_format[screen.back] = screen.format;
  screen.back ^= 1;
}

void gspWaitForEvent(GSPGPU_Event, bool)
{
  s_time += 17;
}

// ---- Buttons ----

void hidScanInput()
{
  std::unique_lock lk(s_lock);
  if (s_is_script_running)
  {
    s_is_scripts_turn = true;
    s_changed.notify_all();
    s_changed.wait(lk, [] { return !s_is_scripts_turn; });
  }
  s_last_keys = std::exchange(s_scanned_keys, s_keys);
  s_repeated_keys = hidKeysDown();
  if (s_scanned_keys != s_last_keys)
  {
    s_repeat_countdown = s_repeat_delay;
  }
  else if (s_scanned_keys != 0 && --s_repeat_countdown == 0)
  {
    s_repeat_countdown = s_repeat_interval;
    s_repeated_keys = s_scanned_keys;
  }
}

u32 hidKeysHeld()
{
  return s_scanned_keys;
}

u32 hidKeysDown()
{
  return s_scanned_keys & ~s_last_keys;
}

u32 hidKeysDownRepeat()
{
  // libctru only tells it once.
  return std::exchange(s_repeated_keys, 0);
}

void hidSetRepeatParameters(u32 delay, u32 interval)
{
  s_repeat_delay = delay;
  s_repeat_interval = interval;
}

void hidTouchRead(touchPosition* touch)
{
  *touch = s_touch;
}

// ---- The system ----

bool aptMainLoop()
{
  return !s_is_closed;
}

void aptSetHomeAllowed(bool allowed)
{
  s_is_home_allowed = allowed;
}

bool aptCheckHomePressRejected()
{
  return s_is_home_rejected.exchange(false);
}

bool aptShouldClose()
{
  return s_is_closed;
}

void aptHook(aptHookCookie* cookie, aptHookFn callback, void* param)
{
  *cookie = {.next = nullptr, .callback = callback, .param = param};
  s_apt_hook = cookie;
}

void aptUnhook(aptHookCookie*)
{
  s_apt_hook = nullptr;
}

Result APT_CheckNew3DS(bool* is_new)
{
  *is_new = true;
  return 0;
}

u64 osGetTime()
{
  return s_time;
}

void osSetSpeedupEnable(bool)
{
}

u32 linearSpaceFree()
{
  return 11 << 20;
}

Thread threadCreate(ThreadFunc function, void* arg, size_t, int, int, bool)
{
  if (!s_has_memory_for_threads)
    return nullptr;
  return reinterpret_cast<Thread>(new std::thread(function, arg));
}

Result threadJoin(Thread thread, u64)
{
  reinterpret_cast<std::thread*>(thread)->join();
  return 0;
}

void threadFree(Thread thread)
{
  delete reinterpret_cast<std::thread*>(thread);
}

void svcSleepThread(s64 nanoseconds)
{
  s_time += nanoseconds / 1'000'000;
  std::this_thread::sleep_for(std::chrono::microseconds(100));
}

// How much of its memory the app uses.
Result svcGetSystemInfo(s64* out, u32, s32)
{
  *out = 100 << 20;
  return 0;
}

Result svcQueryMemory(MemInfo* info, PageInfo*, u32)
{
  static constexpr char CODE[] = "This stands for the app's code";
  *info = {.base_addr = reinterpret_cast<u32>(CODE), .size = sizeof(CODE)};
  return 0;
}

Result svcControlMemory(u32*, u32, u32, u32, MemOp, MemPerm)
{
  return 0;
}

void svcExitProcess()
{
  std::fflush(stdout);
  std::_Exit(0);
}

void ndspExit()
{
}

void envDestroyHandles()
{
}

void __sync_fini()
{
}

// The files of the CIA are a folder here, next to the one for the SD card.
Result romfsMountSelf(const char*)
{
  if (!s_has_bundled_files)
    return -1;
  if (s_bundled_files)
    Fail("The CIA's files were mounted twice");
  // Its functions aren't called here, as the folder has the name "romfs:".
  static const devoptab_t s_device{
      .name = "romfs",
      .open_r = [](_reent*, void*, const char*, int, int) { return -1; },
      .stat_r = [](_reent*, const char*, struct stat*) { return -1; },
      .diropen_r = [](_reent*, DIR_ITER*, const char*) -> DIR_ITER* { return nullptr; },
  };
  s_bundled_files = &s_device;
  return 0;
}

Result romfsUnmount(const char*)
{
  if (!s_bundled_files)
    Fail("The CIA's files weren't mounted");
  s_bundled_files = nullptr;
  return 0;
}

// (The SD card is also just a folder here.)
const devoptab_t* GetDeviceOpTab(const char* name)
{
  return std::strcmp(name, "romfs:") == 0 ? s_bundled_files : nullptr;
}

int AddDevice(const devoptab_t*)
{
  return 0;
}
}
