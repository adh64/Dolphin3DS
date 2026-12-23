// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Include libctru (and optionally citro3d) from code that also uses Dolphin's integer types.
//
// libctru declares global typedefs such as u32/s32 as uint32_t/int32_t, which newlib on ARM EABI
// defines as 'unsigned long'/'long'. Dolphin pins u32/s32 to 'unsigned int'/'int' on the 3DS
// (see Common/CommonTypes.h), so both sets of typedefs cannot coexist under the same name. We
// include libctru with its integer typedefs renamed to ctru_*. The two spellings have identical
// size, alignment and calling convention, and libctru is a C library, so this is ABI-neutral.
//
// Define DOLPHIN_CTR_WANT_CITRO3D before including this header to also pull in citro3d.

#pragma once

#ifndef __3DS__
#error "Common/CTR/CTRInclude.h is only meant for Nintendo 3DS builds"
#endif

#define u8 ctru_u8
#define u16 ctru_u16
#define u32 ctru_u32
#define u64 ctru_u64
#define s8 ctru_s8
#define s16 ctru_s16
#define s32 ctru_s32
#define s64 ctru_s64
#define vu8 ctru_vu8
#define vu16 ctru_vu16
#define vu32 ctru_vu32
#define vu64 ctru_vu64
#define vs8 ctru_vs8
#define vs16 ctru_vs16
#define vs32 ctru_vs32
#define vs64 ctru_vs64

#include <3ds.h>
#ifdef DOLPHIN_CTR_WANT_CITRO3D
#include <citro3d.h>
#endif

#undef u8
#undef u16
#undef u32
#undef u64
#undef s8
#undef s16
#undef s32
#undef s64
#undef vu8
#undef vu16
#undef vu32
#undef vu64
#undef vs8
#undef vs16
#undef vs32
#undef vs64
