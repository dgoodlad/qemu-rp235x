/* SPDX-License-Identifier: GPL-2.0-or-later */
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
.macro pair
    ldr r0, [r6]
    str r0, [r4], #4
    ldr r0, [r7]
    str r0, [r4], #4
.endm
.macro ns_write value
    movs r1, #\value
    ldr r0, =ns_probe
    bic r0, #1
    blxns r0
.endm
.thumb_func
.global Reset_Handler
Reset_Handler:
    ldr r0, =0xd0000000
    ldr r0, [r0]
    cmp r0, #0
    bne park
    ldr r4, =0x20001000
    ldr r6, =0xe000ed10
    ldr r7, =0xe002ed10
    /* Executable NS page and NS mailbox/stack; no ALLNS shortcut. */
    ldr r0, =0xe000edd8
    movs r1, #0
    str r1, [r0]
    ldr r1, =0x20000c00
    str r1, [r0, #4]
    ldr r1, =0x20000fe1
    str r1, [r0, #8]
    movs r1, #1
    str r1, [r0]
    ldr r1, =0x20001000
    str r1, [r0, #4]
    ldr r1, =0x20001fe1
    str r1, [r0, #8]
    ldr r0, =0xe000edd0
    movs r1, #1
    str r1, [r0]
    ldr r0, =0x20002000
    msr msp_ns, r0
    dsb
    isb
    pair
    movs r0, #0x14 /* S SEVONPEND plus shared SLEEPDEEP. */
    str r0, [r6]
    pair
    ns_write 0x0a /* NS cannot set SLEEPDEEPS; can clear shared DEEP. */
    pair
    movs r0, #0x1c
    str r0, [r7] /* Secure NS alias obeys NS field permissions. */
    pair
    movs r0, #0x0e /* Secure-only DEEP, with asymmetric banked fields. */
    str r0, [r6]
    pair
    ns_write 0x1c
    pair
    ns_write 0
    pair
    movs r0, #4 /* Unlock shared DEEP. */
    str r0, [r6]
    pair
    ns_write 0x16
    pair
    mov r0, #-1 /* Reserved bits remain zero. */
    str r0, [r6]
    pair
    ns_write 0xff
    pair
    movs r0, #0
    str r0, [r6]
    pair
    movs r0, #0x1e /* Leave shared and both banks nonzero for reset. */
    str r0, [r6]
    pair
    ldr r0, =0x20001100
    ldr r1, =0x53435231
    dmb
    str r1, [r0]
park:
    wfi
    b park
.thumb_func
fault:
    ldr r0, =0x20001100
    movs r1, #0xee
    str r1, [r0]
    b park
.ltorg
.section .ns_text, "ax"
.thumb_func
ns_probe:
    str r1, [r6]
    ldr r0, [r6]
    str r0, [r4], #4
    bx lr
