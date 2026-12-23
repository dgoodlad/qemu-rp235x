/* SPDX-License-Identifier: GPL-2.0-or-later */
.syntax unified
.cpu cortex-m33
.thumb
.section .vectors, "a"
.word 0x20080000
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
    ldr r1, =0x20080000
    sub r1, r1, r0, lsl #12
    mov sp, r1
    ldr r1, =0x20070000
    sub r1, r1, r0, lsl #12
    msr msp_ns, r1
    ldr r0, =0xe000edd8
    movs r1, #0
    str r1, [r0]
    ldr r1, =0x20000c00
    str r1, [r0, #4]
    ldr r1, =0x20000fe1
    str r1, [r0, #8]
    movs r1, #1
    str r1, [r0]
    ldr r1, =0x20002400
    str r1, [r0, #4]
    ldr r1, =0x200027e1
    str r1, [r0, #8]
    movs r1, #2
    str r1, [r0]
    ldr r1, =0x20060000
    str r1, [r0, #4]
    ldr r1, =0x20071fe1
    str r1, [r0, #8]
    ldr r0, =0xe000edd0
    movs r1, #1
    str r1, [r0]
    ldr r0, =0xe002ed08
    ldr r1, =0x20000c00
    str r1, [r0]
    dsb
    isb
    b main
.thumb_func
fault_handler:
    mrs r0, msp_ns
    mrs r1, ipsr
    mov r2, lr
    b record_fault
.thumb_func
.global ns_access
ns_access:
    push {r4, lr}
    cmp r2, #0
    ite eq
    ldreq r4, =ns_load
    ldrne r4, =ns_store
    bic r4, r4, #1
    blxns r4
    pop {r4, pc}
.section .ns_vectors, "a"
.word 0x20070000
.word ns_fail
.rept 14
.word ns_fail
.endr
.section .ns_text, "ax"
.macro context
    mrs r12, control
    str r12, [r3]
    mrs r12, ipsr
    str r12, [r3, #4]
    mov r12, sp
    str r12, [r3, #8]
.endm
.thumb_func
ns_load:
    context
    mov r2, r0
    ldr r0, =0x6d10e953
.global ns_load_instruction
ns_load_instruction:
    ldr r0, [r2]
/* Test-only readback witnesses; production has the original raw load/store. */
#if READBACK_MODE == 1
    orr r0, r0, #0x00010000
#elif READBACK_MODE == 2
    movw r12, #0xffff
    lsl r12, r12, #16
    orr r0, r0, r12
#elif READBACK_MODE == 8
    orr r0, r0, #0x8000
#endif
    str r0, [r3, #12]
#if READBACK_MODE == 9
    eor r12, r0, #0x00010000
    str r12, [r3, #12]
#endif
    bx lr
.thumb_func
ns_store:
    context
.global ns_store_instruction
ns_store_instruction:
    str r1, [r0]
    movs r0, #0
    str r0, [r3, #12]
    bx lr
.thumb_func
ns_fail:
    ldr r0, =0xd0000000
    ldr r0, [r0]
    ldr r1, =0x200027e0
    add r1, r1, r0, lsl #3
    mrs r0, ipsr
    str r0, [r1]
    mrs r0, msp
    str r0, [r1, #4]
1:  wfe
    b 1b
