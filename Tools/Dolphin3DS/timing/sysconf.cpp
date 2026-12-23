// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// The one Wii system setting that the video interface reads, without the rest of the Wii settings.
#include "Core/Config/SYSCONFSettings.h"
namespace Config
{
const Info<bool> SYSCONF_PROGRESSIVE_SCAN{{System::SYSCONF, "IPL", "PGS"}, true};
}
