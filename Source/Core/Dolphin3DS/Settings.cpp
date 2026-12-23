// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/Settings.h"

#include <initializer_list>
#include <string>
#include <utility>

#include "Common/CommonPaths.h"
#include "Common/Config/Config.h"
#include "Common/FileUtil.h"
#include "Common/IniFile.h"
#include "Common/Logging/Log.h"
#include "Common/Logging/LogManager.h"

#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/PowerPC/PowerPC.h"
#include "VideoBackends/Software/CTRGPU.h"

namespace Dolphin3DS::Settings
{
std::string RootDir()
{
  return DOLPHIN_3DS_ROOT_DIR DIR_SEP;
}

std::string SysDir()
{
  return File::GetSysDirectory();
}

bool SysIsBundled()
{
  return SysDir().starts_with("romfs:");
}

std::string UserDir()
{
  return RootDir();
}

std::string GamesDir()
{
  return RootDir() + "Games" DIR_SEP;
}

std::string ConfigDir()
{
  return RootDir() + CONFIG_DIR DIR_SEP;
}

std::string SavesDir()
{
  return RootDir() + "Saves" DIR_SEP;
}

std::string CacheDir()
{
  return RootDir() + CACHE_DIR DIR_SEP;
}

std::string LoadDir()
{
  return RootDir() + LOAD_DIR DIR_SEP;
}

void ApplyUserLayout()
{
  // UICommon::SetUserDirectory(UserDir()) already put Config/, Cache/ and Load/ in the root.
  // Dolphin's other folders are grouped so that the root holds only Games, Config, Saves, Cache
  // and Load.
  const std::string saves = SavesDir();
  File::SetUserPath(D_GCUSER_IDX, saves + GC_USER_DIR);
  File::SetUserPath(D_WIIROOT_IDX, saves + WII_USER_DIR);
  File::SetUserPath(D_WIISYSCONF_IDX, saves + WII_USER_DIR DIR_SEP WII_SYSCONF_DIR);
  File::SetUserPath(F_WIISYSCONF_IDX,
                    saves + WII_USER_DIR DIR_SEP WII_SYSCONF_DIR DIR_SEP WII_SYSCONF);
  File::SetUserPath(D_STATESAVES_IDX, saves + "States");
  File::SetUserPath(D_TRIUSER_IDX, saves + TRI_USER_DIR);
  File::SetUserPath(D_WFSROOT_IDX, saves + WFSROOT_DIR);

  File::SetUserPath(D_GAMESETTINGS_IDX, ConfigDir() + GAMESETTINGS_DIR);

  // Folders that only appear when a debugging or capture feature is used.
  const std::string cache = CacheDir();
  File::SetUserPath(D_DUMP_IDX, cache + DUMP_DIR);
  File::SetUserPath(D_LOGS_IDX, cache + LOGS_DIR);
  File::SetUserPath(D_MAPS_IDX, cache + MAPS_DIR);
  File::SetUserPath(D_SCREENSHOTS_IDX, cache + SCREENSHOTS_DIR);
  File::SetUserPath(D_BACKUP_IDX, cache + BACKUP_DIR);
  File::SetUserPath(D_ASM_ROOT_IDX, cache + ASSEMBLY_DIR);
  File::SetUserPath(D_PIPES_IDX, cache + PIPES_DIR);
  File::SetUserPath(D_THEMES_IDX, cache + THEMES_DIR);
  File::SetUserPath(D_STYLES_IDX, cache + STYLES_DIR);

  // User-supplied content goes with the other mods.
  const std::string load = LoadDir();
  File::SetUserPath(D_SHADERS_IDX, load + SHADERS_DIR);
  File::SetUserPath(D_RESOURCEPACK_IDX, load + RESOURCEPACK_DIR);
}

void PrepareLogFile()
{
  File::CreateFullPath(File::GetUserPath(D_LOGS_IDX));
  // Only the last session: the file is reopened for appending and is never rotated.
  File::Delete(File::GetUserPath(F_MAINLOG_IDX), File::IfAbsentBehavior::NoConsoleWarning);
}

void EnableLogFile()
{
  auto* log_manager = Common::Log::LogManager::GetInstance();
  for (int type = 0; type < static_cast<int>(Common::Log::LogType::NUMBER_OF_LOGS); ++type)
    log_manager->SetEnable(static_cast<Common::Log::LogType>(type), true);
  log_manager->SetConfigLogLevel(Common::Log::LogLevel::LWARNING);
  log_manager->EnableListener(Common::Log::LogListener::FILE_LISTENER, true);
}

bool EnsureDirectories(std::string* error)
{
  if (!File::IsDirectory(SysDir()) || !File::Exists(SysDir() + GAMESETTINGS_DIR))
  {
    *error = "Dolphin's Sys files are missing.\nReinstall the Dolphin3DS CIA, which\n"
             "carries them inside.";
    return false;
  }

  for (const std::string& dir :
       {GamesDir(), ConfigDir() + GAMESETTINGS_DIR DIR_SEP, SavesDir() + GC_USER_DIR DIR_SEP,
        SavesDir() + WII_USER_DIR DIR_SEP, SavesDir() + "States" DIR_SEP, CacheDir(), LoadDir()})
  {
    if (!File::CreateFullPath(dir) && !File::IsDirectory(dir))
    {
      *error = "Could not create " + dir;
      return false;
    }
  }
  return true;
}

// The values are std::string on purpose: IniFile's Set() takes a string literal for a bool and
// writes "True".
using ControlMapping = std::initializer_list<std::pair<const char*, std::string>>;

static void WriteControllerProfile(const std::string& path, const std::string& section_name,
                                   const ControlMapping& mapping, bool overwrite)
{
  // Dolphin creates these files empty when it saves its settings, so a file alone isn't a profile.
  Common::IniFile existing;
  if (!overwrite && existing.Load(path) && existing.Exists(section_name, "Device"))
    return;

  Common::IniFile ini;
  Common::IniFile::Section* const section = ini.GetOrCreateSection(section_name);
  for (const auto& [key, value] : mapping)
    section->Set(key, value);
  if (!ini.Save(path))
    ERROR_LOG_FMT(COMMON, "Dolphin3DS: could not write {}", path);
}

// Maps the 3DS controls (InputCommon/ControllerInterface/CTR) to GameCube controller 1. SELECT is
// kept free for the Dolphin3DS menu.
static void WriteDefaultGCPadProfile(bool overwrite)
{
  WriteControllerProfile(File::GetUserPath(F_GCPADCONFIG_IDX), "GCPad1",
                         {
                             {"Device", "CTR/0/Nintendo 3DS"},
                             // Keep controller 1 plugged in even if the device is never found.
                             {"Options/Always Connected", "True"},
                             {"Buttons/A", "A"},
                             {"Buttons/B", "B"},
                             {"Buttons/X", "X"},
                             {"Buttons/Y", "Y"},
                             {"Buttons/Z", "ZR | ZL"},
                             {"Buttons/Start", "Start"},
                             {"Main Stick/Up", "`Circle Pad Up`"},
                             {"Main Stick/Down", "`Circle Pad Down`"},
                             {"Main Stick/Left", "`Circle Pad Left`"},
                             {"Main Stick/Right", "`Circle Pad Right`"},
                             {"C-Stick/Up", "`C-Stick Up`"},
                             {"C-Stick/Down", "`C-Stick Down`"},
                             {"C-Stick/Left", "`C-Stick Left`"},
                             {"C-Stick/Right", "`C-Stick Right`"},
                             {"Triggers/L", "L"},
                             {"Triggers/R", "R"},
                             {"Triggers/L-Analog", "L"},
                             {"Triggers/R-Analog", "R"},
                             {"D-Pad/Up", "`D-Pad Up`"},
                             {"D-Pad/Down", "`D-Pad Down`"},
                             {"D-Pad/Left", "`D-Pad Left`"},
                             {"D-Pad/Right", "`D-Pad Right`"},
                         },
                         overwrite);
}

// Emulated Wii Remote 1 with a Nunchuk. The touch screen is the pointer, the C-Stick (New 3DS nub)
// shakes the remote. SELECT is kept free for the Dolphin3DS menu.
static void WriteDefaultWiimoteProfile(bool overwrite)
{
  WriteControllerProfile(File::GetUserPath(F_WIIPADCONFIG_IDX), "Wiimote1",
                         {
                             {"Source", "1"},  // Emulated
                             {"Device", "CTR/0/Nintendo 3DS"},
                             {"Buttons/A", "A"},
                             {"Buttons/B", "B"},
                             {"Buttons/1", "X"},
                             {"Buttons/2", "Y"},
                             {"Buttons/-", "ZL"},
                             {"Buttons/+", "Start"},
                             {"Buttons/Home", "ZR"},
                             {"D-Pad/Up", "`D-Pad Up`"},
                             {"D-Pad/Down", "`D-Pad Down`"},
                             {"D-Pad/Left", "`D-Pad Left`"},
                             {"D-Pad/Right", "`D-Pad Right`"},
                             {"IR/Up", "`Touch Up`"},
                             {"IR/Down", "`Touch Down`"},
                             {"IR/Left", "`Touch Left`"},
                             {"IR/Right", "`Touch Right`"},
                             {"IR/Hide", "!Touch"},
                             {"Shake/X", "`C-Stick Up` | `C-Stick Down`"},
                             {"Shake/Y", "`C-Stick Left` | `C-Stick Right`"},
                             {"Shake/Z", "`C-Stick Up` | `C-Stick Down`"},
                             {"Extension", "Nunchuk"},
                             {"Nunchuk/Buttons/C", "R"},
                             {"Nunchuk/Buttons/Z", "L"},
                             {"Nunchuk/Stick/Up", "`Circle Pad Up`"},
                             {"Nunchuk/Stick/Down", "`Circle Pad Down`"},
                             {"Nunchuk/Stick/Left", "`Circle Pad Left`"},
                             {"Nunchuk/Stick/Right", "`Circle Pad Right`"},
                         },
                         overwrite);
}

void ApplyFirstRunDefaults()
{
  // Bumped from "Dolphin3DS.firstrun": builds before it could not save config files on the 3DS
  // (atomic writes failed), so the defaults have to be applied again.
  const std::string marker = File::GetUserPath(D_CONFIG_IDX) + "Dolphin3DS.defaults-v2";
  if (!File::Exists(marker))
  {
    // No JIT on the 3DS: the cached interpreter is the fastest core that runs without one.
    Config::SetBase(Config::MAIN_CPU_CORE, PowerPC::CPUCore::CachedInterpreter);
    // Dual core: emulated CPU on core 0, video (software renderer) on the New 3DS' core 2.
    Config::SetBase(Config::MAIN_CPU_THREAD, true);
    Config::SetBase(Config::MAIN_FASTMEM, false);
    Config::SetBase(Config::MAIN_FASTMEM_ARENA, false);
    Config::SetBase(Config::MAIN_LARGE_ENTRY_POINTS_MAP, false);
    Config::SetBase(Config::MAIN_DSP_HLE, true);
    Config::SetBase(Config::MAIN_DSP_THREAD, false);
    Config::SetBase(Config::MAIN_SKIP_IPL, true);
    Config::SetBase(Config::MAIN_GFX_BACKEND, std::string("Software Renderer"));
    Config::SetBase(Config::MAIN_AUDIO_BACKEND, std::string(BACKEND_NDSP));
    Config::SetBase(Config::MAIN_ENABLE_SAVESTATES, true);
    Config::SetBase(Config::MAIN_ANALYTICS_ENABLED, false);
    Config::SetBase(Config::GFX_SHOW_FPS, false);
    // No virtual SD card for Wii games: Dolphin would create a 128 MiB image on the 3DS' SD card.
    Config::SetBase(Config::MAIN_WII_SD_CARD, false);
    Config::Save();
    File::WriteStringToFile(marker, "Delete this file to restore the Dolphin3DS defaults.\n");
    NOTICE_LOG_FMT(COMMON, "Dolphin3DS: wrote first-run defaults");
  }

  // Speed settings added after the first builds; applied once to existing configs as well.
  const std::string speed_marker = File::GetUserPath(D_CONFIG_IDX) + "Dolphin3DS.speed-v1";
  if (!File::Exists(speed_marker))
  {
    // About twice as fast as the plain interpreter, and it skips the game's idle loops.
    Config::SetBase(Config::MAIN_CPU_CORE, PowerPC::CPUCore::CachedInterpreter);
    Config::SetBase(Config::MAIN_SYNC_ON_SKIP_IDLE, true);
    // Disc reads finish at once instead of at the speed of a real disc drive.
    Config::SetBase(Config::MAIN_FAST_DISC_SPEED, true);
    Config::Save();
    File::WriteStringToFile(speed_marker,
                            "Delete this file to restore the Dolphin3DS speed settings.\n");
    NOTICE_LOG_FMT(COMMON, "Dolphin3DS: applied speed settings");
  }

  // Fastest settings, round two: applied once to existing configs too.
  const std::string speed2_marker = File::GetUserPath(D_CONFIG_IDX) + "Dolphin3DS.speed-v2";
  if (!File::Exists(speed2_marker))
  {
    Config::SetBase(Config::MAIN_CPU_THREAD, true);
    Config::SetBase(Config::MAIN_SYNC_GPU, false);
    Config::SetBase(Config::MAIN_SYNC_ON_SKIP_IDLE, true);
    Config::SetBase(Config::MAIN_FAST_DISC_SPEED, true);
    Config::SetBase(Config::MAIN_DSP_HLE, true);
    Config::SetBase(Config::MAIN_JIT_FOLLOW_BRANCH, true);
    Config::SetBase(Config::MAIN_MMU, false);
    Config::SetBase(Config::MAIN_FPRF, false);
    Config::SetBase(Config::MAIN_ACCURATE_NANS, false);
    Config::SetBase(Config::MAIN_FLOAT_EXCEPTIONS, false);
    Config::SetBase(Config::MAIN_DIVIDE_BY_ZERO_EXCEPTIONS, false);
    Config::SetBase(Config::MAIN_ACCURATE_CPU_CACHE, false);
    Config::SetBase(Config::MAIN_ENABLE_CHEATS, false);
    Config::SetBase(Config::MAIN_CORRECT_TIME_DRIFT, false);
    Config::SetBase(Config::MAIN_WII_SD_CARD, false);
    Config::SetBase(Config::GFX_FAST_DEPTH_CALC, true);
    Config::SetBase(Config::GFX_DISABLE_FOG, true);
    Config::SetBase(Config::GFX_HACK_EFB_ACCESS_ENABLE, false);
    Config::SetBase(Config::GFX_HACK_EFB_DEFER_INVALIDATION, true);
    Config::SetBase(Config::GFX_HACK_BBOX_ENABLE, false);
    Config::SetBase(Config::GFX_HACK_SKIP_DUPLICATE_XFBS, true);
    Config::SetBase(Config::GFX_HACK_VERTEX_ROUNDING, false);
    Config::SetBase(Config::GFX_HACK_FAST_TEXTURE_SAMPLING, true);
    Config::SetBase(Config::GFX_ENHANCE_DISABLE_COPY_FILTER, true);
    Config::SetBase(Config::GFX_SW_USE_GPU, true);
    Config::Save();
    File::WriteStringToFile(speed2_marker,
                            "Delete this file to restore the Dolphin3DS speed settings.\n");
    NOTICE_LOG_FMT(COMMON, "Dolphin3DS: applied speed settings v2");
  }

  // The JIT (JitArm11), added later: switch existing configs to it once. Y in the game list
  // switches between the JIT, the cached interpreter and the interpreter.
  const std::string jit_marker = File::GetUserPath(D_CONFIG_IDX) + "Dolphin3DS.jit-v1";
  if (!File::Exists(jit_marker))
  {
    Config::SetBase(Config::MAIN_CPU_CORE, PowerPC::CPUCore::JITARM11);
    Config::Save();
    File::WriteStringToFile(jit_marker, "Delete this file to switch back to the JIT once.\n");
    NOTICE_LOG_FMT(COMMON, "Dolphin3DS: CPU core set to the JIT");
  }

  // This alone was "JIT (compat.)" once.
  if (!Config::Get(Config::MAIN_JIT_CALLING_CONVENTION))
  {
    Config::SetBase(Config::MAIN_JIT_CALLING_CONVENTION, true);
    Config::SetBase(Config::MAIN_JIT_COMPATIBLE, true);
    Config::Save();
  }

  // Controls: rewrite both profiles once. Every build before v3 wrote profiles that mapped nothing.
  const std::string input_marker = File::GetUserPath(D_CONFIG_IDX) + "Dolphin3DS.input-v3";
  const bool rewrite_input = !File::Exists(input_marker);
  WriteDefaultGCPadProfile(rewrite_input);
  WriteDefaultWiimoteProfile(rewrite_input);
  if (rewrite_input)
  {
    File::WriteStringToFile(input_marker, "Delete this file to reset the controls once.\n");
    NOTICE_LOG_FMT(COMMON, "Dolphin3DS: wrote the default controls");
  }
}

void CycleRenderer()
{
  const bool gpu = Config::Get(Config::GFX_SW_USE_GPU);
  const bool gpu_vertices = Config::Get(Config::GFX_SW_GPU_VERTICES);
  Config::SetBase(Config::GFX_SW_USE_GPU, !gpu || gpu_vertices);
  Config::SetBase(Config::GFX_SW_GPU_VERTICES, !gpu);
  Config::Save();
  SW::CTRGPU::AllowGpuVertexTest();
}

const char* RendererName()
{
  if (!Config::Get(Config::GFX_SW_USE_GPU))
    return "software";
  return Config::Get(Config::GFX_SW_GPU_VERTICES) ? "3DS GPU" : "3DS GPU (compat.)";
}

void CycleDualCore()
{
  const bool always = Config::Get(Config::MAIN_ALWAYS_DUAL_CORE);
  const bool ahead = Config::Get(Config::MAIN_GAME_AHEAD_OF_VIDEO);
  Config::SetBase(Config::MAIN_ALWAYS_DUAL_CORE, !always || ahead);
  Config::SetBase(Config::MAIN_GAME_AHEAD_OF_VIDEO, !always);
  Config::Save();
}

const char* DualCoreName()
{
  if (!Config::Get(Config::MAIN_ALWAYS_DUAL_CORE))
    return "if the game is stable";
  return Config::Get(Config::MAIN_GAME_AHEAD_OF_VIDEO) ? "always (fastest)" : "always, in step";
}

void CycleCPUCore()
{
  PowerPC::CPUCore next = PowerPC::CPUCore::JITARM11;
  bool compatible = false;
  switch (Config::Get(Config::MAIN_CPU_CORE))
  {
  case PowerPC::CPUCore::JITARM11:
    if (Config::Get(Config::MAIN_JIT_COMPATIBLE))
      next = PowerPC::CPUCore::CachedInterpreter;
    else
      compatible = true;
    break;
  case PowerPC::CPUCore::CachedInterpreter:
    next = PowerPC::CPUCore::Interpreter;
    break;
  default:
    break;
  }
  Config::SetBase(Config::MAIN_CPU_CORE, next);
  Config::SetBase(Config::MAIN_JIT_COMPATIBLE, compatible);
  Config::Save();
}

const char* CPUCoreName()
{
  switch (Config::Get(Config::MAIN_CPU_CORE))
  {
  case PowerPC::CPUCore::JITARM11:
    return Config::Get(Config::MAIN_JIT_COMPATIBLE) ? "JIT (compat.)" : "JIT";
  case PowerPC::CPUCore::CachedInterpreter:
    return "cached interpreter";
  case PowerPC::CPUCore::Interpreter:
    return "interpreter";
  default:
    return "other";
  }
}
}  // namespace Dolphin3DS::Settings
