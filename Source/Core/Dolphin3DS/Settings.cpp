// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Dolphin3DS/Settings.h"

#include <algorithm>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>

#include <fmt/format.h>

#include "Common/CTR/Firm.h"
#include "Common/CommonPaths.h"
#include "Common/Config/Config.h"
#include "Common/Config/Layer.h"
#include "Common/FileUtil.h"
#include "Common/IniFile.h"
#include "Common/Logging/Log.h"

#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/HW/GCPad.h"
#include "Core/HW/Wiimote.h"
#include "Core/PowerPC/PowerPC.h"
#include "Dolphin3DS/Display.h"
#include "Dolphin3DS/Storage.h"
#include "VideoBackends/Software/CTRGPU.h"
#include "VideoBackends/Software/SWCTRPresent.h"

namespace Dolphin3DS::Settings
{
namespace
{
// Dolphin3DS's own settings are in Dolphin.ini, like Dolphin's.
const Config::Info<int> DEFAULTS_VERSION{{Config::System::Main, "Dolphin3DS", "DefaultsVersion"},
                                         0};
const Config::Info<bool> SHOW_DETAILS{{Config::System::Main, "Dolphin3DS", "ShowDetails"}, false};
const Config::Info<int> RESOLUTION{{Config::System::Main, "Dolphin3DS", "Resolution"}, 0};
const Config::Info<bool> STRETCH{{Config::System::Main, "Dolphin3DS", "StretchTopScreen"}, false};
// (With int, the file has decimal numbers.)
const Config::Info<int> TOP_BRIGHTNESS{{Config::System::Main, "Dolphin3DS", "TopBrightness"},
                                       Common::CTR::Firm::BRIGHTEST};
const Config::Info<int> BOTTOM_BRIGHTNESS{{Config::System::Main, "Dolphin3DS", "BottomBrightness"},
                                          Common::CTR::Firm::BRIGHTEST};

const Config::Info<int>& GetBrightnessInfo(Display::Screen screen)
{
  return screen == Display::Screen::Top ? TOP_BRIGHTNESS : BOTTOM_BRIGHTNESS;
}
}  // namespace

std::string RootDir()
{
  return DOLPHIN_3DS_ROOT_DIR DIR_SEP;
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
  // Dolphin's other folders are grouped, so that the root doesn't get crowded.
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

bool EnsureDirectories(std::string* error)
{
  for (const std::string& dir : {GamesDir(), ConfigDir(), SavesDir(), CacheDir()})
  {
    if (!File::CreateFullPath(dir) && !File::IsDirectory(dir))
    {
      *error = fmt::format("This folder couldn't be created on the SD card: {}",
                           Storage::GetVisiblePath(dir));
      return false;
    }
  }
  return true;
}

// The values are std::string on purpose: IniFile's Set() takes a string literal for a bool and
// writes "True".
using ControlMapping = std::initializer_list<std::pair<const char*, std::string>>;

static void WriteControllerProfile(const std::string& path, const std::string& section_name,
                                   const ControlMapping& mapping)
{
  Common::IniFile ini;
  Common::IniFile::Section* const section = ini.GetOrCreateSection(section_name);
  for (const auto& [key, value] : mapping)
    section->Set(key, value);
  if (!ini.Save(path))
    ERROR_LOG_FMT(COMMON, "Dolphin3DS: could not write {}", path);
}

// Maps the 3DS controls (InputCommon/ControllerInterface/CTR) to GameCube controller 1. HOME
// is kept free for Dolphin3DS itself.
static void WriteDefaultGCPadProfile()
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
                         });
}

// (Until version 2 of the defaults, it was only ZL.)
constexpr const char* MINUS_BUTTONS = "Select | ZL";

// Emulated Wii Remote 1 with a Nunchuk. The touch screen is the pointer, the C-Stick (New 3DS nub)
// shakes the remote. HOME is kept free for Dolphin3DS itself.
static void WriteDefaultWiimoteProfile()
{
  WriteControllerProfile(File::GetUserPath(F_WIIPADCONFIG_IDX), "Wiimote1",
                         {
                             {"Source", "1"},  // Emulated
                             {"Device", "CTR/0/Nintendo 3DS"},
                             {"Buttons/A", "A"},
                             {"Buttons/B", "B"},
                             {"Buttons/1", "X"},
                             {"Buttons/2", "Y"},
                             {"Buttons/-", MINUS_BUTTONS},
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
                         });
}

// In case the files were deleted. (Dolphin has created them empty in the past, so a file alone
// doesn't mean anything.)
static void WriteMissingControls()
{
  // UICommon::Init() has read all files, so this doesn't need the SD card.
  const std::shared_ptr<Config::Layer> settings = Config::GetLayer(Config::LayerType::Base);
  if (!settings->Exists({Config::System::GCPad, "GCPad1", "Device"}))
    WriteDefaultGCPadProfile();
  if (!settings->Exists({Config::System::WiiPad, "Wiimote1", "Device"}))
    WriteDefaultWiimoteProfile();
}

// Takes the minus button over into the controls of earlier builds, if it hasn't been changed.
static void UpdateMinusButton()
{
  const std::string path = File::GetUserPath(F_WIIPADCONFIG_IDX);
  Common::IniFile ini;
  std::string buttons;
  if (!ini.Load(path) || !ini.GetIfExists("Wiimote1", "Buttons/-", &buttons) || buttons != "ZL")
    return;
  ini.GetOrCreateSection("Wiimote1")->Set("Buttons/-", std::string(MINUS_BUTTONS));
  if (!ini.Save(path))
    ERROR_LOG_FMT(COMMON, "Dolphin3DS: could not write {}", path);
}

static void SetDefaults()
{
  SetGameCode(GameCode::Jit);
  SetGraphics(Graphics::Gpu);
  SetTwoCores(TwoCores::Always);
  SetReadsVerticesFaster(true);
  SetShowsDetails(false);
  SetResolution(Resolution::Normal);
  SetStretchesPicture(false);
  for (const Display::Screen screen : {Display::Screen::Top, Display::Screen::Bottom})
    SetBrightness(screen, Common::CTR::Firm::BRIGHTEST);

  // The emulated CPU runs on one core of the 3DS, and video on another one.
  Config::SetBase(Config::MAIN_CPU_THREAD, true);
  Config::SetBase(Config::MAIN_SYNC_GPU, false);
  Config::SetBase(Config::MAIN_SYNC_ON_SKIP_IDLE, true);
  Config::SetBase(Config::MAIN_CORRECT_TIME_DRIFT, false);
  Config::SetBase(Config::MAIN_JIT_FOLLOW_BRANCH, true);
  Config::SetBase(Config::MAIN_FASTMEM, false);
  Config::SetBase(Config::MAIN_FASTMEM_ARENA, false);
  Config::SetBase(Config::MAIN_LARGE_ENTRY_POINTS_MAP, false);
  // What hardly any game needs, but takes time.
  Config::SetBase(Config::MAIN_MMU, false);
  Config::SetBase(Config::MAIN_FPRF, false);
  Config::SetBase(Config::MAIN_ACCURATE_NANS, false);
  Config::SetBase(Config::MAIN_FLOAT_EXCEPTIONS, false);
  Config::SetBase(Config::MAIN_DIVIDE_BY_ZERO_EXCEPTIONS, false);
  Config::SetBase(Config::MAIN_ACCURATE_CPU_CACHE, false);
  Config::SetBase(Config::MAIN_ENABLE_CHEATS, false);

  Config::SetBase(Config::MAIN_SKIP_IPL, true);
  // Disc reads finish at once instead of at the speed of a real disc drive.
  Config::SetBase(Config::MAIN_FAST_DISC_SPEED, true);
  // No virtual SD card for Wii games: Dolphin would create a 128 MiB image on the 3DS's SD card.
  Config::SetBase(Config::MAIN_WII_SD_CARD, false);
  Config::SetBase(Config::MAIN_ANALYTICS_ENABLED, false);

  Config::SetBase(Config::MAIN_DSP_HLE, true);
  Config::SetBase(Config::MAIN_DSP_THREAD, false);
  Config::SetBase(Config::MAIN_AUDIO_BACKEND, std::string(BACKEND_NDSP));

  // (The 3DS GPU's renderer is a part of the software renderer.)
  Config::SetBase(Config::MAIN_GFX_BACKEND, std::string("Software Renderer"));
  Config::SetBase(Config::GFX_SHOW_FPS, false);
  Config::SetBase(Config::GFX_FAST_DEPTH_CALC, true);
  Config::SetBase(Config::GFX_DISABLE_FOG, true);
  Config::SetBase(Config::GFX_HACK_EFB_ACCESS_ENABLE, false);
  Config::SetBase(Config::GFX_HACK_EFB_DEFER_INVALIDATION, true);
  Config::SetBase(Config::GFX_HACK_BBOX_ENABLE, false);
  Config::SetBase(Config::GFX_HACK_SKIP_DUPLICATE_XFBS, true);
  Config::SetBase(Config::GFX_HACK_VERTEX_ROUNDING, false);
  Config::SetBase(Config::GFX_HACK_FAST_TEXTURE_SAMPLING, true);
  Config::SetBase(Config::GFX_ENHANCE_DISABLE_COPY_FILTER, true);
}

void ApplyDefaultsOnce()
{
  // Another one if existing settings have to change, too.
  constexpr int CURRENT_VERSION = 2;
  // These files said so in earlier builds: one for each time that defaults were added.
  constexpr const char* OLD_MARKERS[] = {"Dolphin3DS.defaults-v2", "Dolphin3DS.speed-v1",
                                         "Dolphin3DS.speed-v2", "Dolphin3DS.jit-v1",
                                         "Dolphin3DS.input-v3"};
  const int version = Config::Get(DEFAULTS_VERSION);
  if (version == CURRENT_VERSION)
  {
    WriteMissingControls();
    return;
  }

  const bool has_markers = version == 0 && std::ranges::all_of(OLD_MARKERS, [](const char* name) {
                             return File::Exists(ConfigDir() + name);
                           });
  const bool has_settings = version != 0 || has_markers;
  if (has_settings)
  {
    UpdateMinusButton();
    if (has_markers &&
        !Config::Get(Config::MAIN_JIT_CALLING_CONVENTION))  // the compatible JIT of old builds
      SetGameCode(GameCode::CompatibleJit);
    WriteMissingControls();
  }
  else
  {
    SetDefaults();
    WriteDefaultGCPadProfile();
    WriteDefaultWiimoteProfile();
  }
  Config::SetBase(Config::MAIN_JIT_CALLING_CONVENTION, true);
  Config::SetBase(DEFAULTS_VERSION, CURRENT_VERSION);
  Config::Save();
  NOTICE_LOG_FMT(COMMON, "Dolphin3DS: {} settings",
                 has_settings ? "Took over the" : "Wrote the default");
  for (const char* const name : OLD_MARKERS)
    File::Delete(ConfigDir() + name, File::IfAbsentBehavior::NoConsoleWarning);
}

void RestoreDefaults()
{
  SetDefaults();
  WriteDefaultGCPadProfile();
  WriteDefaultWiimoteProfile();
  Config::Save();
  Pad::LoadConfig();
  Wiimote::LoadConfig();
}

void Save()
{
  Config::Save();
}

GameCode GetGameCode()
{
  switch (Config::Get(Config::MAIN_CPU_CORE))
  {
  case PowerPC::CPUCore::CachedInterpreter:
    return GameCode::CachedInterpreter;
  case PowerPC::CPUCore::Interpreter:
    return GameCode::Interpreter;
  default:
    return Config::Get(Config::MAIN_JIT_COMPATIBLE) ? GameCode::CompatibleJit : GameCode::Jit;
  }
}

void SetGameCode(GameCode game_code)
{
  Config::SetBase(Config::MAIN_CPU_CORE,
                  game_code == GameCode::CachedInterpreter ? PowerPC::CPUCore::CachedInterpreter :
                  game_code == GameCode::Interpreter       ? PowerPC::CPUCore::Interpreter :
                                                             PowerPC::CPUCore::JITARM11);
  Config::SetBase(Config::MAIN_JIT_COMPATIBLE, game_code == GameCode::CompatibleJit);
}

Graphics GetGraphics()
{
  if (!Config::Get(Config::GFX_SW_USE_GPU))
    return Graphics::Software;
  return Config::Get(Config::GFX_SW_GPU_VERTICES) ? Graphics::Gpu : Graphics::CompatibleGpu;
}

void SetGraphics(Graphics graphics)
{
  Config::SetBase(Config::GFX_SW_USE_GPU, graphics != Graphics::Software);
  Config::SetBase(Config::GFX_SW_GPU_VERTICES, graphics == Graphics::Gpu);
  SW::CTRGPU::AllowGpuVertexTest();
}

TwoCores GetTwoCores()
{
  if (!Config::Get(Config::MAIN_ALWAYS_DUAL_CORE))
    return TwoCores::IfStable;
  return Config::Get(Config::MAIN_GAME_AHEAD_OF_VIDEO) ? TwoCores::Always : TwoCores::InStep;
}

void SetTwoCores(TwoCores two_cores)
{
  Config::SetBase(Config::MAIN_ALWAYS_DUAL_CORE, two_cores != TwoCores::IfStable);
  Config::SetBase(Config::MAIN_GAME_AHEAD_OF_VIDEO, two_cores == TwoCores::Always);
}

bool ReadsVerticesFaster()
{
  return Config::Get(Config::GFX_SW_GPU_FAST_READING);
}

void SetReadsVerticesFaster(bool reads_faster)
{
  Config::SetBase(Config::GFX_SW_GPU_FAST_READING, reads_faster);
  SW::CTRGPU::AllowGpuVertexTest();
}

bool KeepsSoundInPace()
{
  return Config::Get(Config::MAIN_AUDIO_KEEP_PACE);
}

void SetKeepsSoundInPace(bool keeps_pace)
{
  Config::SetBase(Config::MAIN_AUDIO_KEEP_PACE, keeps_pace);
}

Resolution GetResolution()
{
  return Config::Get(RESOLUTION) == 0 ? Resolution::Normal : Resolution::Wide;
}

void SetResolution(Resolution resolution)
{
  Config::SetBase(RESOLUTION, static_cast<int>(resolution));
}

bool StretchesPicture()
{
  return Config::Get(STRETCH);
}

void SetStretchesPicture(bool stretches)
{
  Config::SetBase(STRETCH, stretches);
  SW::CTR::SetStretched(stretches);
}

u32 GetBrightness(Display::Screen screen)
{
  return std::clamp(Config::Get(GetBrightnessInfo(screen)), 0, int(Common::CTR::Firm::BRIGHTEST));
}

void SetBrightness(Display::Screen screen, u32 level)
{
  Config::SetBase(GetBrightnessInfo(screen), int(level));
  Display::UpdateBrightness();
}

bool ShowsDetails()
{
  return Config::Get(SHOW_DETAILS);
}

void SetShowsDetails(bool shows_details)
{
  Config::SetBase(SHOW_DETAILS, shows_details);
}
}  // namespace Dolphin3DS::Settings
