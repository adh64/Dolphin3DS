// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// For programs with a loop that the JIT has code of its own for (see ../loops.inc). They have the
// function with that loop several times:
//   usual, elsewhere: as different linkers would place it, which the JIT may not care about
//   with_other_code, with_other_constant: with changes that it has to notice
// Each of them has the labels .Lround_NAME and .Lend_NAME at the start of the loop and behind it.

// Runs one of the functions several times.
    .text
    .globl  main
main:
    mflr    r28
    b       .Lbegin     // (A block that begins with mftb has the exact time.)
.Lbegin:
    lis     r2, small_data@ha
    addi    r2, r2, small_data@l
    lis     r27, parameters@ha
    addi    r27, r27, parameters@l
    lwz     r26, CALLS(r27)
    lwz     r25, FUNCTION(r27)
    mftb    r24
.Lagain:
    mtctr   r25
    lwz     r3, ARGUMENTS(r27)
    lwz     r4, ARGUMENTS + 4(r27)
    lwz     r5, ARGUMENTS + 8(r27)
    lfs     f1, ARGUMENTS + 12(r27)
    lfs     f2, ARGUMENTS + 16(r27)
    bctrl
    addic.  r26, r26, -1
    bne     .Lagain
    b       .Lfinish
.Lfinish:
    mftb    r3
    subf    r3, r24, r3
    stw     r3, TIME(r27)
    mtlr    r28
    li      r3, 0
    li      r24, 0
    blr

    .set CALLS, 0
    .set FUNCTION, 4
    .set ARGUMENTS, 8
    .set TIME, 28

// What the test has to know, and what it changes. \kind is a number of KnownLoop::Kind. Then there
// are the labels (without the function's name) where the function loads two constants, and how many
// instructions there are in each round, and only in some of them.
.macro PARAMETERS kind, constant, other_constant, round, pre_delay=0, inputs=0, outputs=0
    .data
    .balign 4
    .ascii  "KNOWN LOOP: "
parameters:
    .long   0           // how often main calls the function
    .long   0           // the function
    .long   0, 0, 0     // its arguments
    .float  0, 0
    .long   0           // the result: how long that took
    .long   main
    .long   usual, elsewhere, with_other_code, with_other_constant
    .long   \kind
    .long   (.Lround_usual - usual) / 4
    .long   (.Lend_usual - usual) / 4
    .long   (\constant - usual) / 4
    .long   (\other_constant - usual) / 4
    .long   \round, \pre_delay, \inputs, \outputs
.endm
