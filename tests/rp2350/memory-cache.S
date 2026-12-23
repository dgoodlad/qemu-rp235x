/* SPDX-License-Identifier: GPL-2.0-or-later */
.syntax unified
.cpu cortex-m33
.thumb
.section .vectors, "a"
#if MODE == 6
.word 0x20081000
#else
.word 0x20080000
#endif
.word Reset_Handler
.rept 14
.word cache_fault
.endr
.text
.thumb_func
.global Reset_Handler
Reset_Handler:
    ldr r0, =0xd0000000
    ldr r0, [r0]
    cbnz r0, cache_park
    b main
.thumb_func
cache_park:
    wfe
    b cache_park
.thumb_func
cache_fault:
    tst lr, #64
    ite eq
    mrseq r0, msp_ns
    mrsne r0, msp
    mrs r1, ipsr
    mov r2, lr
    b record_fault
.thumb_func
.global ns_cached_call
ns_cached_call:
    push {r4, lr}
    ldr r4, =ns_cached_fetch
    bic r4, r4, #1
    blxns r4
    pop {r4, pc}
.section .ns_vectors, "a"
.word 0x20070000
.word ns_stop
.rept 14
.word ns_stop
.endr
.section .ns_text, "ax"
.thumb_func
ns_cached_fetch:
    ldr r0, =0x20080ff1
    bx r0
.thumb_func
ns_stop:
    wfe
    b ns_stop
