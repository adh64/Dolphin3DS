// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// mbedtls user config for Nintendo 3DS builds (MBEDTLS_USER_CONFIG_FILE, set in CMakeLists.txt).
// Horizon has neither /dev/urandom nor the Unix timing APIs, and libctru's socket layer lacks
// IPv6/getaddrinfo pieces net_sockets.c expects. Entropy comes from the PS service's hardware RNG
// and the two socket helpers Dolphin uses (mbedtls_net_send/recv) are provided by
// Source/Core/Dolphin3DS/MbedtlsCTR.cpp.

#pragma once

#undef MBEDTLS_TIMING_C
#undef MBEDTLS_NET_C
#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_ENTROPY_HARDWARE_ALT

// Match the configuration of devkitPro's mbedtls 2.28 portlib, which libcurl (also a portlib) was
// compiled against, so that the structs libcurl allocates have the same layout as ours.
#define MBEDTLS_CMAC_C
#undef MBEDTLS_SELF_TEST
