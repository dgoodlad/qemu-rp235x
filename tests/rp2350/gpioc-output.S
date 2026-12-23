/*
 * Run each entry of the generated table: load known values into OUT and OE,
 * run one GPIO coprocessor instruction as Secure or Non-secure code, and
 * record r0, r1 and the four registers.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
.syntax unified
.cpu cortex-m33
.thumb
.section .vectors, "a"
.word 0x20080000
.word Reset_Handler
.rept 14
.word fault
.endr
.text
.thumb_func
.global Reset_Handler
Reset_Handler:
    ldr r0, =0xd0000000
    ldr r0, [r0]
    cbz r0, 1f
0:  wfe
    b 0b
1:  /* SAU: 0x20000c00 holds the Non-secure probes. */
    ldr r0, =0xe000edd8
    movs r1, #0
    str r1, [r0]
    ldr r1, =0x20000c00
    str r1, [r0, #4]
    ldr r1, =0x20000fe1
    str r1, [r0, #8]
    ldr r0, =0xe000edd0
    movs r1, #1
    str r1, [r0]
    ldr r0, =0xe000ed88 /* CPACR and CPACR_NS: allow coprocessor 0. */
    movs r1, #3
    str r1, [r0]
    ldr r0, =0xe002ed88
    str r1, [r0]
    ldr r0, =0xe000ed8c /* NSACR */
    movs r1, #1
    str r1, [r0]
    ldr r0, =0x4006000c /* GPIO_NSMASK0, 1 */
    ldr r1, =NSMASK0
    str r1, [r0]
    ldr r1, =NSMASK1
    str r1, [r0, #4]
    ldr r0, =0x40023000 /* Release the pins, give GPIO25 to SIO. */
    mov r1, #0x240
    str r1, [r0]
    ldr r0, =0x40038068
    movs r1, #0x16
    str r1, [r0]
    ldr r0, =0x400280cc
    movs r1, #5
    str r1, [r0]
    dsb
    isb

    ldr r4, =table
    ldr r5, =0x20010000
    ldr r6, =0xd0000000
loop:
    ldm r4!, {r0, r1, r7}
    cbz r7, done
    ldr r2, =OUT0
    str r2, [r6, #0x10]
    ldr r2, =OUT1
    str r2, [r6, #0x14]
    ldr r2, =OE0
    str r2, [r6, #0x30]
    ldr r2, =OE1
    str r2, [r6, #0x34]
    ldr r2, =0x20000c00
    cmp r7, r2
    blo 2f
    bic r7, r7, #1
    blxns r7
    b 3f
2:  blx r7
3:  ldr r2, [r6, #0x10]
    str r2, [r5, #8]
    ldr r2, [r6, #0x14]
    str r2, [r5, #12]
    ldr r2, [r6, #0x30]
    str r2, [r5, #16]
    ldr r2, [r6, #0x34]
    str r2, [r5, #20]
    str r0, [r5], #4
    str r1, [r5], #20
    b loop
done:
    ldr r0, =0x20001000
    ldr r1, =0x434f4d50
    str r1, [r0]
0:  wfe
    b 0b

/* Return CFSR in r0 and skip the four-byte instruction. */
.thumb_func
fault:
    ldr r2, =0xe000ed28
    ldr r3, [r2]
    str r3, [r2]
    str r3, [sp]
    ldr r3, [sp, #24]
    adds r3, #4
    str r3, [sp, #24]
    bx lr
