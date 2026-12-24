// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// A reverb that does the same as the best one of the Wii SDK's sound library, with the same data
// and registers at the start of each round. So the JIT's own code for that loop has to give the
// same results as this one.

#include "known_loop.inc"

// The effect's data.
    .set EARLY_LINES, 0
    .set EARLY_POSITIONS, 12
    .set EARLY_LENGTH, 24
    .set EARLY_FACTORS, 32
    .set PRE_DELAY_LINES, 44
    .set PRE_DELAY_POSITION, 56
    .set PRE_DELAY_LENGTH, 60
    .set COMB_LINES, 68
    .set COMB_POSITIONS, 104
    .set COMB_LENGTHS, 116
    .set COMB_FACTORS, 140
    .set ALL_PASS_LINES, 152
    .set ALL_PASS_POSITIONS, 176
    .set ALL_PASS_LENGTHS, 184
    .set LAST_LINES, 200
    .set LAST_POSITIONS, 212
    .set LAST_LENGTHS, 224
    .set ALL_PASS_FACTOR, 248
    .set LOW_PASS, 252
    .set DAMPING, 264
    .set CROSSTALK, 300
    .set WET, 308
    .set INPUTS, 312
    .set OUTPUTS, 316
    .set VOLUME, 320
    .set OUTPUTS_VOLUME, 324

// The function's stack.
    .set FRAME_SIZE, 112
    .set INPUT_POINTERS, 8
    .set RESULTS, 20
    .set SAMPLE_POINTERS, 44
    .set CONVERSION, 64
    .set SAVED_REGISTERS, 80

// Registers that have the same in all rounds, or something for the next one: r3, r5 and r6 (where
// more results go), r4 (the effect), r29 (0), r31 (the number of rounds), f0 (2^52 + 2^31), f1 (the
// low-pass's feedback), f3 (the all-pass filters' factor), f4 (the low-pass's input), f5 (the
// reverb's volume), f6 (what each channel gets of the others).

// Loads \value from a line. Its address is in r9 then, and the offset in r10.
.macro LOAD_DELAYED value, line, position
    lwz     r9, \line(r4)
    lwz     r10, \position(r4)
    slwi    r10, r10, 2
    lfsx    \value, r9, r10
.endm

// \value is the filter's input, and its result afterwards.
.macro ALL_PASS value, line, position
    LOAD_DELAYED f11, \line, \position
    fmuls   f12, f11, f3
    fadds   f12, \value, f12
    stfsx   f12, r9, r10
    fmuls   f12, f12, f3
    fsubs   \value, f11, f12
.endm

.macro ADVANCE position, length
    lwz     r7, \position(r4)
    addi    r7, r7, 1
    stw     r7, \position(r4)
    lwz     r8, \length(r4)
    cmplw   r7, r8
    blt-    .Lgoes_on\@
    stw     r29, \position(r4)
.Lgoes_on\@:
.endm

.macro STORE_INTEGER value, volume, pointer
    fmuls   f13, \value, \volume
    fctiwz  f13, f13
    stfd    f13, 72(r1)
    lwz     r7, 76(r1)
    stw     r7, 0(\pointer)
    addi    \pointer, \pointer, 4
.endm

.macro PROCESS_CHANNEL name, channel, first_factor
    lwz     r7, SAMPLE_POINTERS + 4 * \channel(r1)
    lwz     r8, INPUTS(r4)
    lwz     r7, 0(r7)
    cmpwi   r8, 0
    beq-    .Lno_input\@
    lwz     r9, INPUT_POINTERS + 4 * \channel(r1)
    lwz     r8, 0(r9)
    addi    r9, r9, 4
    stw     r9, INPUT_POINTERS + 4 * \channel(r1)
    add     r7, r7, r8
.Lno_input\@:
    xoris   r7, r7, 0x8000
    stw     r7, CONVERSION + 4(r1)
    lfd     f7, CONVERSION(r1)
    fsubs   f7, f7, f0

    LOAD_DELAYED f8, EARLY_LINES + 4 * \channel, EARLY_POSITIONS
    lfs     f9, \first_factor(r4)
    fmuls   f8, f9, f8
    LOAD_DELAYED f9, EARLY_LINES + 4 * \channel, EARLY_POSITIONS + 4
    lfs     f10, EARLY_FACTORS + 4(r4)
    fmuls   f9, f9, f10
    fadds   f8, f8, f9
    LOAD_DELAYED f9, EARLY_LINES + 4 * \channel, EARLY_POSITIONS + 8
    lfs     f10, EARLY_FACTORS + 8(r4)
    stfsx   f7, r9, r10
    fmuls   f9, f9, f10
    fadds   f8, f8, f9

    lwz     r8, PRE_DELAY_LENGTH(r4)
    cmpwi   r8, 0
    beq-    .Lno_pre_delay\@
    LOAD_DELAYED f9, PRE_DELAY_LINES + 4 * \channel, PRE_DELAY_POSITION
    stfsx   f7, r9, r10
    fmr     f7, f9
.Lno_pre_delay\@:

.Lload_zero_\name\channel:
    lfs     f10, (zero_\name - small_data)(r2)
    .irp    comb, 0, 1, 2
    LOAD_DELAYED f11, COMB_LINES + 12 * \channel + 4 * \comb, COMB_POSITIONS + 4 * \comb
    lfs     f12, COMB_FACTORS + 4 * \comb(r4)
    fadds   f10, f10, f11
    fmuls   f12, f11, f12
    fadds   f12, f7, f12
    stfsx   f12, r9, r10
    .endr

    .irp    i, 0, 4
    ALL_PASS f10, ALL_PASS_LINES + 8 * \channel + \i, ALL_PASS_POSITIONS + \i
    .endr
    lfs     f11, LOW_PASS + 4 * \channel(r4)
    fmuls   f10, f10, f4
    fmuls   f11, f11, f1
    fadds   f10, f10, f11
    stfs    f10, LOW_PASS + 4 * \channel(r4)
    ALL_PASS f10, LAST_LINES + 4 * \channel, LAST_POSITIONS + 4 * \channel
    ADVANCE LAST_POSITIONS + 4 * \channel, LAST_LENGTHS + 4 * \channel

    fmuls   f10, f10, f5
    fadds   f10, f10, f8
    stfs    f10, RESULTS + 4 * \channel(r1)
.endm

.macro REVERB name, first_factor=EARLY_FACTORS
    .balign 32
\name:
    stwu    r1, -FRAME_SIZE(r1)
    mflr    r0
    stw     r0, FRAME_SIZE + 4(r1)
    bl      save_\name
    lwz     r7, 0(r3)
    lwz     r8, 4(r3)
    lwz     r9, 8(r3)
    stw     r7, SAMPLE_POINTERS(r1)
    stw     r8, SAMPLE_POINTERS + 4(r1)
    stw     r9, SAMPLE_POINTERS + 8(r1)
    lwz     r7, INPUTS(r4)
    cmpwi   r7, 0
    beq-    .Lno_inputs\@
    lwz     r8, 0(r7)
    lwz     r9, 4(r7)
    lwz     r10, 8(r7)
    stw     r8, INPUT_POINTERS(r1)
    stw     r9, INPUT_POINTERS + 4(r1)
    stw     r10, INPUT_POINTERS + 8(r1)
.Lno_inputs\@:
    lwz     r7, OUTPUTS(r4)
    cmpwi   r7, 0
    beq-    .Lno_outputs\@
    lwz     r3, 0(r7)
    lwz     r5, 4(r7)
    lwz     r6, 8(r7)
.Lno_outputs\@:
    li      r29, 0
    li      r31, 0
    lis     r0, 0x4330
    stw     r0, CONVERSION(r1)
    lis     r7, one_\name@ha
    lfs     f7, one_\name@l(r7)
    lfs     f1, DAMPING(r4)
    lfs     f3, ALL_PASS_FACTOR(r4)
    fsubs   f4, f7, f1
    lfs     f5, WET(r4)
    lfs     f6, CROSSTALK(r4)
.Lload_bias_\name:
    lfd     f0, (bias_\name - small_data)(r2)

.Lround_\name:
    mr      r8, r4
    .irp    channel, 0, 1, 2
    PROCESS_CHANNEL \name, \channel, \first_factor
    .endr
    lfs     f7, RESULTS(r1)
    lfs     f8, RESULTS + 4(r1)
    lfs     f9, RESULTS + 8(r1)
    fadds   f10, f8, f9
    fadds   f11, f7, f9
    fadds   f12, f7, f8
    fmuls   f10, f10, f6
    fmuls   f11, f11, f6
    fmuls   f12, f12, f6
    fadds   f10, f7, f10
    fadds   f11, f8, f11
    fadds   f12, f9, f12

    lfs     f9, VOLUME(r4)
    .irp    channel, 0, 1, 2
    lwz     r8, SAMPLE_POINTERS + 4 * \channel(r1)
    STORE_INTEGER f1\channel, f9, r8
    stw     r8, SAMPLE_POINTERS + 4 * \channel(r1)
    .endr
    lwz     r7, OUTPUTS(r4)
    cmpwi   r7, 0
    beq-    .Lno_more_results\@
    lfs     f9, OUTPUTS_VOLUME(r4)
    STORE_INTEGER f10, f9, r3
    STORE_INTEGER f11, f9, r5
    STORE_INTEGER f12, f9, r6
.Lno_more_results\@:

    .irp    i, 0, 4, 8
    ADVANCE EARLY_POSITIONS + \i, EARLY_LENGTH
    ADVANCE COMB_POSITIONS + \i, COMB_LENGTHS + \i
    .endr
    .irp    i, 0, 4
    ADVANCE ALL_PASS_POSITIONS + \i, ALL_PASS_LENGTHS + \i
    .endr
    lwz     r7, PRE_DELAY_LENGTH(r4)
    cmpwi   r7, 0
    beq-    .Lno_pre_delay_position\@
    ADVANCE PRE_DELAY_POSITION, PRE_DELAY_LENGTH
.Lno_pre_delay_position\@:
    addi    r31, r31, 1
    cmplwi  r31, 96
    blt+    .Lround_\name
.Lend_\name:

    // (Of a result of fctiwz, only the lower half is defined.)
    stw     r29, 72(r1)
    lfs     f13, 72(r1)
    bl      restore_\name
    lwz     r0, FRAME_SIZE + 4(r1)
    mtlr    r0
    addi    r1, r1, FRAME_SIZE
    blr
.endm

.macro SAVE_AND_RESTORE name
save_\name:
    stw     r29, SAVED_REGISTERS(r1)
    stw     r31, SAVED_REGISTERS + 4(r1)
    blr
restore_\name:
    lwz     r29, SAVED_REGISTERS(r1)
    lwz     r31, SAVED_REGISTERS + 4(r1)
    blr
.endm

    .text
    SAVE_AND_RESTORE usual
    REVERB  usual
    REVERB  elsewhere
    SAVE_AND_RESTORE elsewhere
    REVERB  with_other_code, EARLY_FACTORS + 4
    SAVE_AND_RESTORE with_other_code
    REVERB  with_other_constant
    SAVE_AND_RESTORE with_other_constant

// How many instructions of a round only run if there are such samples, or if a position gets back
// to the start of its line.
    .set    PRE_DELAY_CYCLES, CHANNELS * 6 + 6
    .set    INPUTS_CYCLES, CHANNELS * 5
    .set    OUTPUTS_CYCLES, 1 + CHANNELS * 6
    .set    LINES_CYCLES, 3 + 2 * 3 + 2 + 1
    .set    CHANNELS, 3
    .set    ROUND_CYCLES, (.Lend_usual - .Lround_usual) / 4 - PRE_DELAY_CYCLES - INPUTS_CYCLES - OUTPUTS_CYCLES - LINES_CYCLES

    .data
    .balign 8
    .irp    name, usual, elsewhere, with_other_code, with_other_constant
bias_\name:
    .long   0x43300000, 0x80000000
zero_\name:
    .ifc    \name, with_other_constant
    .float  0.5
    .else
    .float  0
    .endif
one_\name:
    .float  1
    .endr
small_data:

    PARAMETERS 0, .Lload_bias_usual, .Lload_zero_usual0, ROUND_CYCLES, PRE_DELAY_CYCLES, INPUTS_CYCLES, OUTPUTS_CYCLES
