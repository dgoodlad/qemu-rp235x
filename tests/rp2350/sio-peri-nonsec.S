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
.thumb_func
.global Reset_Handler
Reset_Handler:
    ldr r0, =0xd0000000
    ldr r5, [r0]
    ldr r4, =0x20001000
    add r4, r4, r5, lsl #10
    ldr r0, =0x20080000
    sub r0, r0, r5, lsl #12
    mov sp, r0
    ldr r0, [r4]
    adds r0, #1
    str r0, [r4]
    ldr r6, =0xd0000190
    cmp r0, #1
    bne rebooted
    ldr r0, [r6]
    str r0, [r4, #4]
    movs r0, #0
    str r0, [r6] /* Lockdown store and readback. */
    ldr r0, [r6]
    str r0, [r4, #16]
    movs r0, #0x21
    cmp r5, #0
    it ne
    movne r0, #2
    ldr r1, =0xffffffdc
    orrs r0, r1
    str r0, [r6]
    ldr r0, [r6]
    str r0, [r4, #8]
    /* Secure access to NS mirror, and absent delegated blocks in S bank. */
    ldr r2, =0xd0020190
    ldr r0, [r2]
    str r0, [r2]
    ldr r2, =0xd0000080
    ldr r0, [r2]
    str r0, [r2]
    ldr r2, =0xd0000200
    ldr r0, [r2]
    str r0, [r2]
    /* NS executable region and NS stack; no ALLNS shortcut. */
    ldr r0, =0xe000edd8
    movs r1, #0
    str r1, [r0]
    ldr r1, =0x20000c00
    str r1, [r0, #4]
    ldr r1, =0x20000fe1
    str r1, [r0, #8]
    movs r1, #1
    str r1, [r0]
    ldr r1, =0x20060000
    str r1, [r0, #4]
    ldr r1, =0x20071fe1
    str r1, [r0, #8]
    ldr r0, =0xe000edd0
    movs r1, #1
    str r1, [r0]
    ldr r0, =0x20070000
    sub r0, r0, r5, lsl #12
    msr msp_ns, r0
    dsb
    isb
    ldr r0, =ns_probe
    bic r0, #1
    blxns r0
rebooted:
    ldr r0, [r6]
    str r0, [r4, #20]
    movs r0, #1
    str r0, [r4, #24]
    ldr r0, [r4]
    dmb
    str r0, [r4, #28] /* Publish this boot only after all results. */
wait:
    ldr r0, [r4, #0x1f0]
    cmp r0, #1
    bne wait
    movs r0, #0
    str r0, [r4, #0x1f0]
    ldr r0, =0xe000ed0c
    ldr r1, =0x05fa0004
    str r1, [r0]
    dsb
    b .
.thumb_func
fault:
    /* Every deliberately faulting load/store is 16 bits. Capture the actual
     * syndrome before skipping that one instruction, never repair policy. */
    tst lr, #0x40
    ite eq
    mrseq r0, msp_ns
    mrsne r0, msp
    ldr r1, [r0, #24]
    adds r1, #2
    str r1, [r0, #24]
    ldr r1, [r4, #12]
    add r2, r1, r1, lsl #1
    add r2, r4, r2, lsl #2
    adds r2, #0x40
    adds r1, #1
    str r1, [r4, #12]
    ldr r0, =0xe000ed28
    ldr r1, [r0]
    str r1, [r2]
    str r1, [r0]
    ldr r1, [r0, #16]
    str r1, [r2, #4]
    mrs r1, ipsr
    str r1, [r2, #8]
    ldr r1, =0x40000000
    str r1, [r0, #4]
    bx lr
.ltorg
.section .ns_text, "ax"
.thumb_func
ns_probe:
    ldr r2, =0xd0000190
    ldr r0, [r2]
    str r0, [r2]
    ldr r2, =0xd0020190
    ldr r0, [r2]
    str r0, [r2]
    ldr r2, =0xd0000080
    ldr r0, [r2]
    str r0, [r2]
    ldr r2, =0xd0000200
    ldr r0, [r2]
    str r0, [r2]
    bx lr
.ltorg
