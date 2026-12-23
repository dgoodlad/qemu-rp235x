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
    ldr r0, [r0]
    cmp r0, #0
    beq 1f
    ldr sp, =0x2007f000
    bl peer_main
    b park
1:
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
    msr msp_ns, r0
    dsb
    isb
    bl main
park:
    wfi
    b park
.thumb_func
fault:
    tst lr, #0x40
    ite eq
    mrseq r0, msp_ns
    mrsne r0, msp
    push {r4, lr}
    bl record_fault
    pop {r4, pc}
.thumb_func
.global probe_store
probe_store:
.global store_instruction
store_instruction:
    str.w r1, [r0]
    bx lr
.thumb_func
.global probe_load
probe_load:
    mov r1, r0
    ldr r0, =0x39a7c561
    ldr.w r0, [r1]
    bx lr
.thumb_func
.global probe_unpriv
probe_unpriv:
.global unpriv_instruction
unpriv_instruction:
    strt r1, [r0]
    bx lr
.thumb_func
.global probe_ns
probe_ns:
    push {r4, lr}
    ldr r4, =ns_access
    bic r4, #1
    blxns r4
    pop {r4, pc}
.ltorg
.section .ns_text, "ax"
.thumb_func
ns_access:
    cmp r2, #0
    bne 1f
    ldr r0, [r0]
    bx lr
1:  cmp r2, #2
    beq 2f
    str.w r1, [r0]
    bx lr
2:  strt r1, [r0]
    bx lr
