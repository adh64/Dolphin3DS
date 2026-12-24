// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Gives the left and the right channel a part of each other, like the GameCube SDK's sound library
// does it after its best reverb: with the same registers at the start of each round. So the JIT's
// own code for that loop has to give the same results as this one.

#include "known_loop.inc"

    .set FRAME_SIZE, 48
    .set CONVERSIONS, 8     // four of them
    .set SAVED_FPR, 40

    .set SAMPLES, 160

// Four samples: first the left one, then the right one. They get into r6-r9.
.macro CONVERT
    xoris   r6, r6, 0x8000
    xoris   r7, r7, 0x8000
    xoris   r8, r8, 0x8000
    xoris   r9, r9, 0x8000
    stw     r6, CONVERSIONS + 4(r1)
    stw     r7, CONVERSIONS + 12(r1)
    stw     r8, CONVERSIONS + 20(r1)
    stw     r9, CONVERSIONS + 28(r1)
    .irp    i, 0, 1, 2, 3
    lfd     5 + \i, CONVERSIONS + 8 * \i(r1)
    fsubs   5 + \i, 5 + \i, f0
    .endr
.endm

// In all rounds but the last one, the samples of the next one get loaded.
.macro ROUND is_last
    ps_merge00 f9, f5, f6
    ps_merge00 f10, f7, f8
    .if     \is_last
    addi    r3, r3, 8
    addi    r4, r4, 8
    .else
    lwzu    r6, 8(r3)
    lwzu    r7, 8(r4)
    lwz     r8, 4(r3)
    lwz     r9, 4(r4)
    .endif
    ps_mul  f11, f9, f3
    ps_mul  f12, f9, f4
    ps_mul  f13, f10, f3
    ps_mul  f14, f10, f4
    .if     \is_last == 0
    CONVERT
    .endif
    .irp    i, 11, 12, 13, 14
    ps_sum0 \i, \i, \i, \i
    fctiw   \i, \i
    .endr
    stfiwx  f11, r10, r3
    stfiwx  f12, r10, r4
    stfiwx  f13, r11, r3
    stfiwx  f14, r11, r4
.endm

// r3, r4: the channels' samples, f1: how much each channel gets of the other, f2: and of itself.
.macro CROSSTALK name, multiply=ps_muls0
    .balign 32
\name:
    stwu    r1, -FRAME_SIZE(r1)
    stfd    f14, SAVED_FPR(r1)
.Lload_bias_\name:
    lfd     f0, (bias_\name - small_data)(r2)
    lis     r5, 0x4330
    .irp    i, 0, 1, 2, 3
    stw     r5, CONVERSIONS + 8 * \i(r1)
    .endr
    lis     r5, volume_\name@ha
    lfs     f5, volume_\name@l(r5)
    ps_merge00 f3, f2, f1
    ps_merge00 f4, f1, f2
    \multiply f4, f4, f5
    li      r10, -8
    li      r11, -4
    lwz     r6, 0(r3)
    lwz     r7, 0(r4)
    lwz     r8, 4(r3)
    lwz     r9, 4(r4)
    CONVERT
    li      r5, SAMPLES / 2 - 1
    mtctr   r5
.Lround_\name:
    ROUND   0
    bdnz+   .Lround_\name
.Lend_\name:
    ROUND   1
    // (Of a result of fctiw, only the lower half is defined.)
    .irp    i, 11, 12, 13
    fmr     \i, f0
    .endr
    lfd     f14, SAVED_FPR(r1)
    addi    r1, r1, FRAME_SIZE
    blr
.endm

    .text
    CROSSTALK usual
    .space  12
    CROSSTALK elsewhere
    // (A constant is the same in both halves of its register.)
    CROSSTALK with_other_code, ps_muls1
    CROSSTALK with_other_constant

    .set    ROUND_CYCLES, (.Lend_usual - .Lround_usual) / 4

    .data
    .balign 8
    .irp    name, usual, elsewhere, with_other_code, with_other_constant
bias_\name:
    .ifc    \name, with_other_constant
    .long   0x43300000, 0x80000001
    .else
    .long   0x43300000, 0x80000000
    .endif
volume_\name:
    .float  0.6
    .float  0
    .endr
small_data:

    PARAMETERS 2, .Lload_bias_usual, usual, ROUND_CYCLES
