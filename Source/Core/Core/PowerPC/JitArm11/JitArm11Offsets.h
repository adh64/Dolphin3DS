// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Where generated code finds things. Only for JitArm11's own source files.

#pragma once

#include <cstddef>

#include "Common/CommonTypes.h"
#include "Core/PowerPC/Gekko.h"
#include "Core/PowerPC/JitArm11/JitArm11.h"
#include "Core/PowerPC/PowerPC.h"

// PowerPCState is not standard-layout, but its layout is fixed (as in the other JITs).
#pragma GCC diagnostic ignored "-Winvalid-offsetof"

namespace JitArm11Offsets
{
// r4 points at the condition register, which puts it and the GPRs within reach of LDRD and STRD,
// the paired singles and the JIT's own data within reach of VLDR and VSTR, and the GQRs within
// reach of LDR.
constexpr s32 PPC_BIAS = static_cast<s32>(offsetof(PowerPC::PowerPCState, cr));
}  // namespace JitArm11Offsets

#define PPCSTATE_OFF(member)                                                                       \
  (static_cast<s32>(offsetof(PowerPC::PowerPCState, member)) - JitArm11Offsets::PPC_BIAS)
#define CTX_OFF(member)                                                                            \
  (PPCSTATE_OFF(jit_context) + static_cast<s32>(offsetof(JitArm11Context, member)))

namespace JitArm11Offsets
{
constexpr s32 CROffset(u32 field)
{
  return PPCSTATE_OFF(cr) + static_cast<s32>(field * 8);
}

constexpr s32 SPROffset(u32 spr)
{
  return PPCSTATE_OFF(spr) + static_cast<s32>(spr * 4);
}

// The bits of a CR field's 64-bit value (see ConditionRegister.h) in its high word.
constexpr u32 CR_HIGH_SO = 1U << (PowerPC::CR_EMU_SO_BIT - 32);
constexpr u32 CR_HIGH_NOT_GT = 1U << (63 - 32);
constexpr u32 CR_HIGH_LT = 1U << (PowerPC::CR_EMU_LT_BIT - 32);
constexpr u32 CR_HIGH_NOT_ZERO = 1;  // means nothing by itself, but keeps the value from being 0

// The guest registers of the register cache: r0-r31, CTR, LR.
constexpr s32 GuestOffset(u32 guest)
{
  if (guest < 32)
    return PPCSTATE_OFF(gpr) + static_cast<s32>(guest * 4);
  return guest == 32 ? PPCSTATE_OFF(ctr) : PPCSTATE_OFF(lr);
}

// The FPRs, in both formats of ps0 (see PowerPC::PairedSingles).
constexpr s32 FPROffset(u32 fpr)
{
  return PPCSTATE_OFF(ps.slots) + static_cast<s32>(fpr * sizeof(PowerPC::PairedSingles::Slot));
}
constexpr s32 PS0DoubleOffset(u32 fpr)
{
  return FPROffset(fpr) + static_cast<s32>(offsetof(PowerPC::PairedSingles::Slot, ps0_double));
}
constexpr s32 SingleOffset(u32 fpr, u32 half)
{
  return FPROffset(fpr) + static_cast<s32>(half == 0 ?
                                               offsetof(PowerPC::PairedSingles::Slot, ps0_single) :
                                               offsetof(PowerPC::PairedSingles::Slot, ps1));
}

static_assert(CROffset(0) == 0 && CROffset(7) < 256);
static_assert(FPROffset(0) >= -1020 && FPROffset(32) <= 1020);
static_assert(SingleOffset(0, 1) == SingleOffset(0, 0) + 4, "VLDR.64 has to get both singles");
static_assert(CTX_OFF(integer_high_word) >= -1020 && CTX_OFF(timing) > -4096);
static_assert(GuestOffset(0) >= -255 && GuestOffset(0) % 8 == 0, "for LDRD and STRD");
static_assert(GuestOffset(32) < 4096 && GuestOffset(33) < 4096);
static_assert(PPCSTATE_OFF(pc) > -4096 && PPCSTATE_OFF(downcount) < 4096);
static_assert(SPROffset(SPR_GQR0 + 7) < 4096);

inline u32 GetSPR(UGeckoInstruction inst)
{
  return (inst.SPRU << 5) | (inst.SPRL & 0x1F);
}
}  // namespace JitArm11Offsets
