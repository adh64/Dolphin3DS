// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

// Looks for keys in a table, one entry after the other, with the same loop as Super Mario Galaxy 2.

#include "known_loop.inc"

    .set FRAME_SIZE, 48
    .set SAVED_GPRS, 20

// r3: the keys, r4: where the table is, how many entries it has, and how many keys there are,
// r5: gets the results.
.macro SEARCH name, compare=cmplw, key_offset=20
    .balign 32
\name:
    stwu    r1, -FRAME_SIZE(r1)
    stmw    r25, SAVED_GPRS(r1)
    mr      r31, r4
    subi    r30, r3, 4
    subi    r29, r5, 4
    lwz     r28, 8(r31)
.Lsearch_\name:
    lwz     r0, 4(r31)
    mtctr   r0
    lwzu    r3, 4(r30)
    li      r4, 0
    li      r6, 0
.Lround_\name:
    lwz     r0, 0(r31)
    add     r5, r0, r4
    lwz     r0, \key_offset(r5)
    \compare r0, r3
    bne-    .Lis_other_\name
    mr      r3, r6
    b       .Lfound_\name
.Lis_other_\name:
    addi    r6, r6, 1
    addi    r4, r4, 24
    bdnz+   .Lround_\name
.Lend_\name:
    li      r3, -1
.Lfound_\name:
    // All registers are results.
    mfcr    r7
    mfctr   r8
    .irp    i, 0, 3, 4, 5, 6, 7, 8
    stwu    r\i, 4(r29)
    .endr
    addic.  r28, r28, -1
    bne+    .Lsearch_\name
    lmw     r25, SAVED_GPRS(r1)
    addi    r1, r1, FRAME_SIZE
    blr
.endm

    .text
    SEARCH  usual
    .space  12
    SEARCH  elsewhere
    SEARCH  with_other_code, cmpw
    SEARCH  with_other_constant, cmplw, 16

    // Two instructions are only for the right key.
    .set    ROUND_CYCLES, (.Lend_usual - .Lround_usual) / 4 - 2

    .data
small_data:

    PARAMETERS 3, usual, usual, ROUND_CYCLES
