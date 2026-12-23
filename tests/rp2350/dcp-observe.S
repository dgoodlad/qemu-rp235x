/*
 * Non-destructive RAM diagnostic; requires separate device/run authorization.
 * Records raw DCP observations, NOT an independent oracle or passing test.
 * Encodings: pinned SDK hardware/dcp_instr.inc.S; datasheet section 3.6.2.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
.syntax unified
.cpu cortex-m33
.thumb

.macro snapshot
    mrrc2 p4, #0, r0, r1, c8
    stmia r4!, {r0, r1}
    mrrc2 p4, #0, r0, r1, c9
    stmia r4!, {r0, r1}
    mrrc2 p4, #0, r0, r1, c10
    stmia r4!, {r0, r1}
.endm

.text
.thumb_func
.global main
main:
    ldr r5, =0xd0000000
    ldr r5, [r5]
    ldr r6, =0x20004000
    add r6, r6, r5, lsl #10
    mov r4, r6
    movs r0, #0
    movs r1, #128
1:  str r0, [r4], #4
    subs r1, #1
    bne 1b
    str r5, [r6, #4]
    add r4, r6, #16
    ldr r0, =0xe000ed88
    ldr r1, [r0]
    orr r1, r1, #0x300
    str r1, [r0]
    dsb
    isb

    cdp p4, #0, c0, c0, c0, #0 /* INIT. */
    snapshot                       /* words4..9: initial six raw words. */
    ldr r7, =operands
    movs r5, #6
2:  ldmia r7!, {r0, r1, r2, r3}
    mcrr p4, #1, r0, r1, c0     /* WXUP. */
    mcrr p4, #1, r2, r3, c1     /* WYUP. */
    cdp p4, #0, c0, c0, c1, #0 /* ADD0. */
    snapshot
    mrc2 p4, #0, r0, c0, c0, #1 /* PCMP, twice to observe peek retention. */
    mrc2 p4, #0, r1, c0, c0, #1
    mrc p4, #0, r2, c0, c0, #1  /* RCMP. */
    mrc2 p4, #0, r3, c0, c0, #1 /* PCMP after consuming read. */
    stmia r4!, {r0, r1, r2, r3}
    subs r5, #1
    bne 2b

    /* Direct mantissa writes/readbacks, independent of processed packing. */
    ldr r0, =0x13c79a5e
    ldr r1, =0xe6b24108
    ldr r2, =0x8d32f705
    ldr r3, =0x49a06cbe
    mcrr p4, #0, r0, r1, c0
    mcrr p4, #0, r2, r3, c1
    snapshot                       /* words70..75. */
    ldr r0, =0x44435030
    dsb
    str r0, [r6]
    dsb
.global dcp_observe_wait
dcp_observe_wait:
3:  wfe
    b.w 3b

.thumb_func
.global record_fault
record_fault:
    str r1, [r6, #8]
    ldr r2, =0xe000ed28
    ldr r2, [r2]
    str r2, [r6, #12]
    ldr r2, [r0, #24]
    str r2, [r6, #304]           /* word76: stacked fault PC. */
    ldr r2, =0xdead0430
    dsb
    str r2, [r6]
    dsb
3:  wfe
    b 3b

.section .rodata
.align 2
operands:
    .word 0, 0x3ff40000, 0, 0x40040000 /* +1.25 < +2.5 */
    .word 0, 0x400e0000, 0, 0xc0000000 /* +3.75 > -2 */
    .word 0, 0xc0140000, 0, 0xc0080000 /* -5 < -3 */
    .word 0, 0x80000000, 0, 0          /* -0 == +0 */
    .word 0x13579, 0x7ff80000, 0, 0x3ff00000 /* qNaN, +1 */
    .word 0, 0x7ff00000, 0, 0xfff00000 /* +inf > -inf */
