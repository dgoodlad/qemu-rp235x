/* SPDX-License-Identifier: GPL-2.0-or-later */
.syntax unified
.cpu cortex-m33
.thumb
.section .vectors,"a"
.word 0x20080000
.word Reset_Handler
.rept 14
.word hold_fault
.endr
.text
.thumb_func
.global Reset_Handler
Reset_Handler:
    cpsid i
    ldr r0, =0xd0000000
    ldr r0, [r0]
    ldr r1, =0x20080000
    sub r1, r1, r0, lsl #12
    mov sp, r1
    b main
.thumb_func
hold_fault:
    ldr r0, =0x20002000
    ldr r1, =0x42414421
    str r1, [r0]
1:  wfi
    b 1b
