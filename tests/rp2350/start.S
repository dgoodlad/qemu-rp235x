/* SPDX-License-Identifier: GPL-2.0-or-later */
.syntax unified
.cpu cortex-m33
.thumb
.section .vectors, "a"
#if CASE == 72
.word 0x20070000
#else
.word 0x20080000
#endif
.word Reset_Handler
.rept 14
.word fault_handler
.endr
#if CASE == 42
.rept 10
.word fault_handler
.endr
.rept 4
.word dma_irq_handler
.endr
.rept 38
.word fault_handler
.endr
#elif CASE == 43
.rept 4
.word timer_irq_handler
.endr
.rept 48
.word fault_handler
.endr
#endif
.text
.thumb_func
.global Reset_Handler
Reset_Handler:
    ldr r0, =0xd0000000
    ldr r0, [r0]
#if CASE == 72
    ldr r1, =0x20070000
#else
    ldr r1, =0x20080000
#endif
    sub r1, r1, r0, lsl #12
    mov sp, r1
#if CASE == 53 || CASE == 54 || (CASE >= 56 && CASE <= 61)
    ldr r1, =0x20070000
    sub r1, r1, r0, lsl #12
    msr msp_ns, r1
    ldr r0, =0xe000edd8
    movs r1, #0
    str r1, [r0]
    ldr r1, =0x20000800
    str r1, [r0, #4]
    ldr r1, =0x20001fe1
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
    ldr r0, =0xe002ed08
    ldr r1, =0x20000800
    str r1, [r0]
    dsb
    isb
#endif
    b main

.thumb_func
.global fault_handler
fault_handler:
#if CASE == 53
    mrs r0, msp_ns
#elif CASE >= 56 && CASE <= 61
    ldr r0, =0xd0000000
    ldr r0, [r0]
    ldr r1, =0x20001280
    add r0, r1, r0, lsl #4
    ldr r0, [r0, #12]
    cbz r0, 1f
    mrs r0, msp_ns
    b 2f
1:  mov r0, sp
2:
#else
    mov r0, sp
#endif
    mrs r1, ipsr
    b record_fault

#if CASE == 42
.thumb_func
dma_irq_handler:
    push {r4, lr}
    bl record_dma_irq
    pop {r4, pc}
#elif CASE == 43
.thumb_func
timer_irq_handler:
    push {r4, lr}
    bl record_timer_irq
    pop {r4, pc}
#endif

.thumb_func
.global probe_load
probe_load:
#if CASE == 53
    push {r4, lr}
    ldr r3, =ns_probe_load
    bic r3, r3, #1
    blxns r3
    pop {r4, pc}
#else
    ldr r0, [r0]
    bx lr
#endif

.thumb_func
.global probe_store
probe_store:
#if CASE == 53
    push {r4, lr}
    ldr r3, =ns_probe_store
    bic r3, r3, #1
    blxns r3
    pop {r4, pc}
#else
    str r1, [r0]
    bx lr
#endif

.thumb_func
.global probe_rcp
probe_rcp:
    mrc p7, #1, r0, c0, c0, #0
    bx lr

.thumb_func
.global probe_rcp_flags
probe_rcp_flags:
    mrc p7, #1, pc, c0, c0, #0
    mrs r0, apsr
    and r0, r0, #0xf0000000
    bx lr

#if CASE == 62
.macro sp_probe name, encoding
.thumb_func
.global \name
\name:
    .inst.w \encoding
    bx lr
.endm
/* Deliberately unsupported operands, not mandatory silicon faults. */
sp_probe probe_rcp_status_sp, 0xee30d710
sp_probe probe_rcp_canary_sp, 0xee15d73b
sp_probe probe_rcp_salt_sp0, 0xec41d780
sp_probe probe_rcp_salt_sp1, 0xec4d0780
#endif

.thumb_func
.global probe_panic
probe_panic:
    cdp p7, #0, c0, c0, c0, #1
    bx lr

.thumb_func
.global probe_cp6
probe_cp6:
    mrc p6, #1, r0, c0, c0, #0
    bx lr

.thumb_func
.global probe_fetch
probe_fetch:
    push {lr}
    blx r0
.global fetch_resume
fetch_resume:
    pop {pc}

#if CASE == 56 || CASE == 57
.thumb_func
.global probe_ns_load
probe_ns_load:
    push {r4, lr}
    ldr r3, =ns_probe_load
    bic r3, r3, #1
    blxns r3
    pop {r4, pc}
#endif

#if CASE == 58 || CASE == 59
.thumb_func
.global probe_ns_store
probe_ns_store:
    push {r4, lr}
    ldr r3, =ns_probe_store
    bic r3, r3, #1
    blxns r3
    pop {r4, pc}
#endif

#if CASE == 53 || CASE == 54 || (CASE >= 56 && CASE <= 61)
.section .ns_vectors, "a"
.word 0x20070000
.word ns_fail
.rept 14
.word ns_fail
.endr
.section .ns_text, "ax"
.thumb_func
.global ns_probe_load
ns_probe_load:
    ldr r0, [r0]
    bx lr /* FNC_RETURN restores the Secure caller, not a gateway bypass. */
.thumb_func
.global ns_probe_store
ns_probe_store:
    str r1, [r0]
    bx lr
.thumb_func
ns_fail:
    b ns_fail
#endif
