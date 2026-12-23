// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once
// Offsets in Context, and what lies where in low memory.
#define CTX_GPR 0x000
#define CTX_CR 0x080
#define CTX_LR 0x084
#define CTX_CTR 0x088
#define CTX_XER 0x08C
#define CTX_FPR 0x090
#define CTX_FPSCR 0x190
#define CTX_SRR0 0x198
#define CTX_SRR1 0x19C
#define CTX_STATE 0x1A2
#define CTX_GQR 0x1A4
#define CTX_PSF 0x1C8
#define STATE_EXC 2
#define PHYSICAL_CONTEXT 0xC0
#define VIRTUAL_CONTEXT 0xD4
#define FPU_CONTEXT 0xD8
#define CURRENT_THREAD 0xE4
#define EXCEPTION_TABLE 0x1700
