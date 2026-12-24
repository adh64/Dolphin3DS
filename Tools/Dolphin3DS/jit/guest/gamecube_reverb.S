// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A reverb that does the same as the best one of the GameCube SDK's sound library, with the same
// data and registers at the start of each round. So the JIT's own code for that loop has to give
// the same results as this one.

#include "known_loop.inc"

// The effect's data. Each delay line has these.
    .set WRITE_OFFSET, 0
    .set READ_OFFSET, 4
    .set LENGTH, 8
    .set ADDRESS, 12
    .set LAST, 16
    .set LINE_SIZE, 20

    .set ALL_PASSES, 0          // three for each channel
    .set COMBS, 180             // three for each channel
    .set ALL_PASS_FACTOR, 360
    .set COMB_FACTORS, 364      // three for each channel
    .set LOW_PASS, 400
    .set LEVEL, 412
    .set DAMPING, 416
    .set PRE_DELAY_LENGTH, 420
    .set PRE_DELAY_LINES, 428
    .set PRE_DELAY_POSITIONS, 440

// The function's stack.
    .set FRAME_SIZE, 192
    .set SAVED_GPRS, 8
    .set CHANNEL, 80
    .set EFFECT, 84
    .set CONVERSION, 88
    .set SAVED_FPRS, 96

    .set SAMPLES, 160

// What the loop has in its registers: the lines of the comb filters (their addresses, lengths, and
// offsets), and the same for the all-pass filters, but not all of it.
    .set COMB_LINE_0, r4
    .set COMB_LINE_1, r5
    .set COMB_LINE_2, r6
    .set COMB_LENGTH_0, r25
    .set COMB_LENGTH_1, r24
    .set COMB_LENGTH_2, r23
    .set COMB_WRITE_0, r21
    .set COMB_WRITE_1, r19
    .set COMB_WRITE_2, r17
    .set COMB_READ_0, r20
    .set COMB_READ_1, r18
    .set COMB_READ_2, r16
    .set ALL_PASS_LENGTH_0, r15
    .set ALL_PASS_LENGTH_1, r14
    .set ALL_PASS_WRITE_0, r12
    .set ALL_PASS_WRITE_1, r10
    .set ALL_PASS_WRITE_2, r8
    .set ALL_PASS_READ_0, r11
    .set ALL_PASS_READ_1, r9
    .set ALL_PASS_READ_2, r7
// Also r3 (where the current sample is), r22 (offset of the last sample of the pre-delay's line),
// r27 (the channel's all-pass filters), r28 (effect + 4 * channel), CTR (rounds left), cr7 (equal:
// there's no pre-delay), f2 (the all-pass filters' factor), f3 (the reverb's volume), f4 (the
// sample's), f5 (2^52 + 2^31), f6 and f15 (the low-pass's input and feedback), f12 (the sample),
// f16-f18 and f19-f21 (what came out of the lines last), f22-f24 (the comb filters' factors), and
// f25 (the low-pass's last result).

// Moves an offset on to the next sample of a line.
.macro ADVANCE offset, length
    addi    \offset, \offset, 4
    cmpw    \offset, \length
    bne+    .Lgoes_on\@
    li      \offset, 0
.Lgoes_on\@:
.endm

// Something goes into a comb filter, and the next sample comes out of its line.
.macro COMB line, factor, last, next
    fmadds  f8, \factor, \last, f13
    stfsx   f8, COMB_LINE_\line, COMB_WRITE_\line
    lfsx    \next, COMB_LINE_\line, COMB_READ_\line
    ADVANCE COMB_WRITE_\line, COMB_LENGTH_\line
    ADVANCE COMB_READ_\line, COMB_LENGTH_\line
.endm

// f14 is the filter's input, and its result afterwards. The line's address is in r26 then.
.macro ALL_PASS line, length, last
    lwz     r26, ALL_PASSES + LINE_SIZE * \line + ADDRESS(r27)
    fmadds  f9, f2, \last, f14
    stfsx   f9, r26, ALL_PASS_WRITE_\line
    fnmsubs f14, f2, f9, \last
    lfsx    \last, r26, ALL_PASS_READ_\line
    ADVANCE ALL_PASS_WRITE_\line, \length
    ADVANCE ALL_PASS_READ_\line, \length
.endm

// All of them but the last one also load the next sample.
.macro ROUND is_last
    fmr     f13, f12
    beq-    cr7, .Lno_pre_delay\@
    lwz     r30, PRE_DELAY_LINES(r28)
    lwz     r29, PRE_DELAY_POSITIONS(r28)
    lfs     f13, 0(r29)
    stfs    f12, 0(r29)
    addi    r29, r29, 4
    add     r31, r22, r30
    cmpw    r29, r31
    bne+    .Lis_in_line\@
    mr      r29, r30
.Lis_in_line\@:
    stw     r29, PRE_DELAY_POSITIONS(r30)   // (The library has this mistake. It should be r28.)
.Lno_pre_delay\@:

    COMB    0, f22, f16, f14
    fmr     f16, f14                        // (Only copies one half.)
    COMB    1, f23, f17, f17
    fadds   f14, f14, f17
    COMB    2, f24, f18, f18
    fadds   f14, f14, f18
    ALL_PASS 0, ALL_PASS_LENGTH_0, f19
    ALL_PASS 1, ALL_PASS_LENGTH_1, f20
    fmuls   f14, f14, f6
    fmadds  f14, f15, f25, f14
    fmr     f25, f14
    lwz     r31, ALL_PASSES + LINE_SIZE * 2 + LENGTH(r27)
    ALL_PASS 2, r31, f21
    fmuls   f8, f4, f12
    fmadds  f14, f3, f14, f8
    fctiwz  f14, f14
    .if     \is_last
    stfiwx  f14, 0, r3
    .else
    lwzu    r29, 4(r3)
    li      r31, -4
    xoris   r29, r29, 0x8000
    stw     r29, CONVERSION + 4(r1)
    lfd     f10, CONVERSION(r1)
    fsubs   f12, f10, f5
    stfiwx  f14, r3, r31
    .endif
.endm

// r3: a channel's samples, r4: the effect, r5: which channel.
.macro REVERB name, first_factor=COMB_FACTORS
    .balign 32
\name:
    stwu    r1, -FRAME_SIZE(r1)
    stmw    r14, SAVED_GPRS(r1)
    .irp    i, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11
    stfd    14 + \i, SAVED_FPRS + 8 * \i(r1)
    .endr
    stw     r5, CHANNEL(r1)
    stw     r4, EFFECT(r1)

    lfs     f2, ALL_PASS_FACTOR(r4)
    lis     r31, volume_\name@ha
    lfs     f9, volume_\name@l(r31)
    lfs     f8, LEVEL(r4)
    fmuls   f3, f8, f9
    fsubs   f4, f9, f3
.Lload_bias_\name:
    lfd     f5, (bias_\name - small_data)(r2)
    lis     r31, low_pass_input_\name@ha
    lfs     f6, low_pass_input_\name@l(r31)
    lfs     f15, DAMPING(r4)
    slwi    r28, r5, 2
    add     r28, r28, r4
    lfs     f25, LOW_PASS(r28)
    mulli   r31, r5, 12
    add     r31, r31, r4
    lfs     f22, \first_factor(r31)
    lfs     f23, COMB_FACTORS + 4(r31)
    lfs     f24, COMB_FACTORS + 8(r31)
    lwz     r31, PRE_DELAY_LENGTH(r4)
    cmpwi   cr7, r31, 0
    subi    r22, r31, 1
    slwi    r22, r22, 2
    mulli   r31, r5, 3 * LINE_SIZE
    add     r27, r4, r31

    // (The last one that changes r4-r6 is the last one that needs them.)
    .irp    line, 0, 1, 2
    lwz     COMB_LENGTH_\line, COMBS + LINE_SIZE * \line + LENGTH(r27)
    lwz     COMB_WRITE_\line, COMBS + LINE_SIZE * \line + WRITE_OFFSET(r27)
    lwz     COMB_READ_\line, COMBS + LINE_SIZE * \line + READ_OFFSET(r27)
    lwz     COMB_LINE_\line, COMBS + LINE_SIZE * \line + ADDRESS(r27)
    lwz     ALL_PASS_WRITE_\line, ALL_PASSES + LINE_SIZE * \line + WRITE_OFFSET(r27)
    lwz     ALL_PASS_READ_\line, ALL_PASSES + LINE_SIZE * \line + READ_OFFSET(r27)
    .endr
    .irp    line, 0, 1, 2
    lfs     16 + \line, COMBS + LINE_SIZE * \line + LAST(r27)
    lfs     19 + \line, ALL_PASSES + LINE_SIZE * \line + LAST(r27)
    .endr
    lwz     ALL_PASS_LENGTH_0, ALL_PASSES + LINE_SIZE * 0 + LENGTH(r27)
    lwz     ALL_PASS_LENGTH_1, ALL_PASSES + LINE_SIZE * 1 + LENGTH(r27)

    lis     r30, 0x4330
    stw     r30, CONVERSION(r1)
    lwz     r29, 0(r3)
    xoris   r29, r29, 0x8000
    stw     r29, CONVERSION + 4(r1)
    lfd     f12, CONVERSION(r1)
    fsubs   f12, f12, f5
    li      r31, SAMPLES - 1
    mtctr   r31
.Lround_\name:
    ROUND   0
    bdnz+   .Lround_\name
.Lend_\name:
    ROUND   1

    .irp    line, 0, 1, 2
    stw     COMB_WRITE_\line, COMBS + LINE_SIZE * \line + WRITE_OFFSET(r27)
    stw     COMB_READ_\line, COMBS + LINE_SIZE * \line + READ_OFFSET(r27)
    stw     ALL_PASS_WRITE_\line, ALL_PASSES + LINE_SIZE * \line + WRITE_OFFSET(r27)
    stw     ALL_PASS_READ_\line, ALL_PASSES + LINE_SIZE * \line + READ_OFFSET(r27)
    stfs    16 + \line, COMBS + LINE_SIZE * \line + LAST(r27)
    stfs    19 + \line, ALL_PASSES + LINE_SIZE * \line + LAST(r27)
    .endr
    stfs    f25, LOW_PASS(r28)
    .irp    i, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11
    lfd     14 + \i, SAVED_FPRS + 8 * \i(r1)
    .endr
    lmw     r14, SAVED_GPRS(r1)
    addi    r1, r1, FRAME_SIZE
    blr
.endm

    .text
    REVERB  usual
    .space  12
    REVERB  elsewhere
    REVERB  with_other_code, COMB_FACTORS + 4
    REVERB  with_other_constant

// How many instructions of a round only run if there's a pre-delay, if that's at its line's end, or
// if an offset gets back to the start of a line.
    .set    PRE_DELAY_CYCLES, 9
    .set    END_CYCLES, 1 + 2 * 6
    .set    ROUND_CYCLES, (.Lend_usual - .Lround_usual) / 4 - PRE_DELAY_CYCLES - END_CYCLES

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
low_pass_input_\name:
    .float  0.3
    .endr
small_data:

    PARAMETERS 1, .Lload_bias_usual, usual, ROUND_CYCLES, PRE_DELAY_CYCLES
