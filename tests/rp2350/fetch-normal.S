/* SPDX-License-Identifier: GPL-2.0-or-later */
.syntax unified
.cpu cortex-m33
.thumb
.section .vectors, "a"
.word __stack0_top
.word Reset_Handler
.rept 14
.word fault_handler
.endr
.text
.thumb_func
.global Reset_Handler
Reset_Handler:
    ldr r0, =0xd0000000
    ldr r0, [r0]
    ldr r1, =__stack0_top
    sub r1, r1, r0, lsl #12
    mov sp, r1
    b main
.thumb_func
fault_handler:
    mov r0, sp
    mrs r1, ipsr
    mov r2, lr
    push {r4, lr}
    bl record_fault
    pop {r4, lr}
    bx lr
.section .trampoline, "ax"
.thumb_func
.global probe_fetch
probe_fetch:
    push {r4, lr}
    blx r0
.thumb_func
.global fetch_resume
fetch_resume:
    pop {r4, pc}
