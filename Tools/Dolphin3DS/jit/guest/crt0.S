// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

    .section .vectors,"ax"
    .org 0x900                  # decrementer: save everything, do some work, restore
dec_handler:
    mtspr 272,3                 # SPRG0
    li 3,0x1800                 # physical: translation is off here
    stw 0,0(3)
    stw 1,4(3)
    stw 2,8(3)
    mfspr 0,272
    stw 0,12(3)
    stmw 4,16(3)
    mfcr 0
    stw 0,128(3)
    mflr 0
    stw 0,132(3)
    mfctr 0
    stw 0,136(3)
    mfxer 0
    stw 0,140(3)
    mfspr 0,26
    stw 0,144(3)
    mfspr 0,27
    stw 0,148(3)
    mfmsr 0
    ori 0,0,0x2010              # FP and data translation on
    mtmsr 0
    isync
    lis 3,0x8000                # and virtual addresses from here on
    ori 3,3,0x1800
    stfd 0,160(3)
    stfd 1,168(3)
    stfd 13,176(3)
    mffs 0
    stfd 0,184(3)
    # clobber registers
    lwz 4,152(3)
    addi 4,4,1
    stw 4,152(3)
    li 5,-1
    mtctr 5
    mtlr 5
    mtcr 5
    li 6,0
    addic 6,6,-1
    li 7,20
    mtctr 7
1:  add 8,8,7
    xor 9,9,8
    mullw 10,9,8
    bdnz 1b
    lis 11,0x4000
    stw 11,192(3)
    lfs 0,192(3)
    fadds 1,0,0
    fmul 13,1,0
    lis 12,0x1234
    ori 13,12,0x5678
    mr 14,13
    mr 31,13
    lfd 0,184(3)
    mtfsf 0xff,0
    lfd 0,160(3)
    lfd 1,168(3)
    lfd 13,176(3)
    lwz 0,144(3)
    mtspr 26,0
    lwz 0,148(3)
    mtspr 27,0
    lwz 0,140(3)
    mtxer 0
    lwz 0,136(3)
    mtctr 0
    lwz 0,132(3)
    mtlr 0
    lwz 0,128(3)
    mtcr 0
    lmw 4,16(3)
    lwz 0,0(3)
    lwz 1,4(3)
    lwz 2,8(3)
    lwz 3,12(3)
    rfi

    .org 0xC00                  # system call: r3 = r3 + 1, r4 = SRR0
    addi 3,3,1
    mfspr 4,26
    rfi

    .section .init,"ax"
    .globl _start
_start:
    lis 1,0x8170
    li 0,0
    stw 0,0(1)
    stw 0,4(1)
    lis 13,_SDA_BASE_@ha
    addi 13,13,_SDA_BASE_@l
    lis 2,_SDA2_BASE_@ha
    addi 2,2,_SDA2_BASE_@l
    li 3,0
    li 4,0
    bl main
    .globl _exit
_exit:
    lis 4,exit_code@ha
    stw 3,exit_code@l(4)
    lis 5,0x8000
    ori 5,5,0x2F00
    mtlr 5
    # leave no stale compiler temporaries: they don't matter
    blr
    .comm exit_code,4,4
