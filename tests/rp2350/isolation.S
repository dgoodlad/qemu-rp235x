/* SPDX-License-Identifier: GPL-2.0-or-later */
.syntax unified
.cpu cortex-m33
.thumb
.section .vectors, "a"
.word 0x20080000
.word Reset_Handler
.rept 14
.word secure_fault
.endr
.text
.thumb_func
.global Reset_Handler
Reset_Handler:
    bl mailbox
    ldr r0, =0x20080000
    sub r0, r0, r5, lsl #12
    mov sp, r0
    movs r0, #0
    movs r1, #18
    mov r2, r4
1:  str r0, [r2], #4
    subs r1, #1
    bne 1b
    str r5, [r4, #4]
    movs r0, #CASE
    str r0, [r4, #8]
    ldr r0, =0x13579bdf
    str r0, [r4, #12]
    ldr r0, =0x2468ace0
    str r0, [r4, #68]
    ldr r0, =0x20004000
    add r0, r0, r5, lsl #8
    ldr r1, =0x39a7c5e1
    add r1, r5
    str r1, [r0]
    movs r1, #0
    str r1, [r0, #4]
#if CASE == 47
    ldr r0, =0x20001800
    add r0, r0, r5, lsl #6
    ldr r1, =0x47702069
    add r1, r5
    str r1, [r0]
    ldr r1, =0x51a7c03d
    add r1, r5
    str r1, [r0, #4]
#endif
    ldr r0, =0xe000ed24
    ldr r1, =0xf0000
    str r1, [r0]
    ldr r0, =0xe002ed24
    str r1, [r0]
    ldr r0, =0xe000ed38
    movs r1, #0
    str r1, [r0]
    ldr r0, =0xe002ed38
    str r1, [r0]
    ldr r0, =0xe000edd8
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
    movs r1, #2
    str r1, [r0]
    ldr r1, =0x20000600
    str r1, [r0, #4]
    ldr r1, =0x20000663 /* 128-byte NSC region, ENABLE and NSC. */
    str r1, [r0, #8]
    ldr r0, =0xe000edd0
    movs r1, #1
    str r1, [r0]
    ldr r0, =0xe002ed08
    ldr r1, =0x20000800
    str r1, [r0]
    ldr r0, =0x20070000
    sub r0, r0, r5, lsl #12
    msr msp_ns, r0
    movs r0, #0
    msr control_ns, r0
    dsb
    isb
    ldr r0, =ns_start
    bic r0, r0, #1
    bxns r0
.thumb_func
mailbox:
    ldr r5, =0xd0000000
    ldr r5, [r5]
    ldr r4, =0x20001000
    add r4, r4, r5, lsl #8
    bx lr
.thumb_func
secure_target:
    movs r0, #0x75 /* Ordinary Secure code is not an NS entry point. */
    bx lr
.thumb_func
secure_fault:
    push {r3, lr}
    bl mailbox
#if CASE == 46
    ldr r2, [r4, #48]
    adds r2, #1
    str r2, [r4, #48]
    cmp r2, #3
    bhi fail
    mrs r1, ipsr
    str r1, [r4, #52]
    cmp r1, #7
    bne fail
    ldr r1, =0xe000ed28
    ldr r1, [r1]
    str r1, [r4, #56]
    cmp r1, #0
    bne fail
    ldr r1, =0xe002ed28
    ldr r1, [r1]
    str r1, [r4, #32]
    cmp r1, #0
    bne fail
    ldr r1, =0xe000ede4
    ldr r1, [r1]
    str r1, [r4, #60]
    movs r3, #1 /* INVEP for either non-SG entry. */
    cmp r2, #3
    it eq
    moveq r3, #0x48 /* AUVIOL | SFARVALID for Secure data. */
    cmp r1, r3
    bne fail
    mrs r0, msp_ns
    ldr r1, [r0, #24]
    ldr r3, =gateway_body
    cmp r2, #1
    beq 2f
    ldr r3, =secure_target
    cmp r2, #2
    beq 2f
    ldr r3, =ns_secret_load
2:  bic r3, r3, #1
    cmp r1, r3
    bne fail
    ldr r3, =0x20004000
    add r3, r3, r5, lsl #8
    ldr r1, [r3]
    str r1, [r4, #28]
    ldr r0, =0x39a7c5e1
    add r0, r5
    cmp r1, r0
    bne fail
    ldr r1, [r3, #4]
    str r1, [r4, #24]
    cmp r1, #2
    bne fail
    cmp r2, #3
    bne 3f
    ldr r0, =0xe000ede8
    ldr r0, [r0]
    str r0, [r4, #36]
    cmp r0, r3
    bne fail
    b finish
3:  mrs r0, msp_ns
    ldr r1, =ns_after_invalid1
    cmp r2, #2
    it eq
    ldreq r1, =ns_after_invalid2
    bic r1, r1, #1
    str r1, [r0, #24]
    ldr r0, =0xe000ede4
    ldr r1, [r0]
    str r1, [r0]
    pop {r3, lr}
    bx lr
#else
    b fail /* NS MemManage must not route to the Secure bank. */
#endif
fail:
    movs r0, #0
    str r0, [r4, #12]
finish:
    ldr r0, =0x434f4d50
    str r0, [r4]
    dmb
    sev
4:  wfe
    b 4b
.ltorg

.section .gateway, "ax"
.balign 32
.thumb_func
gateway:
    sg
.thumb_func
gateway_body:
    ldr r2, =0xd0000000
    ldr r2, [r2]
    ldr r1, =0x20004000
    add r1, r1, r2, lsl #8
    ldr r2, [r1]
    eors r0, r2
    ldr r2, [r1, #4]
    adds r2, #1
    str r2, [r1, #4]
#if CASE == 47
    ldr r2, =0xe000ed28
    ldr r2, [r2]
    str r2, [r4, #32] /* Actual Secure CFSR, not the NS bank. */
    ldr r2, =0xe000ede4
    ldr r2, [r2]
    str r2, [r4, #60]
#endif
    bxns lr
.ltorg

.section .ns_vectors, "a"
.word 0x20070000
.word ns_start
.rept 14
.word ns_fault
.endr
.section .ns_text, "ax"
.thumb_func
ns_start:
#if CASE == 46
    ldr r0, =0x1269ac53
    add r0, r5
    ldr r3, =gateway
    blx r3
    str r0, [r4, #16]
    ldr r0, =0x58e31b79
    add r0, r0, r5, lsl #8
    ldr r3, =gateway
    blx r3
    str r0, [r4, #20]
    ldr r3, =gateway_body
    blx r3
ns_after_invalid1:
    ldr r3, =secure_target
    blx r3
ns_after_invalid2:
    ldr r0, =0x20004000
    add r0, r0, r5, lsl #8
ns_secret_load:
    ldr r0, [r0]
    b ns_fail
#else
    ldr r6, =0x20001800
    add r6, r6, r5, lsl #6
    orr r3, r6, #1
    blx r3
    str r0, [r4, #28]
    ldr r0, =0xe000edc0
    movs r1, #0xff
    str r1, [r0]
    ldr r0, =0xe000ed98
    movs r1, #0
    str r1, [r0]
    ldr r1, =0x20000802 /* NS code/mailboxes, user RW/X. */
    str r1, [r0, #4]
    ldr r1, =0x200017e1
    str r1, [r0, #8]
    movs r1, #1
    str r1, [r0]
    orr r1, r6, #5 /* Protected32 bytes, privileged RO/XN. */
    str r1, [r0, #4]
    orr r1, r6, #1
    str r1, [r0, #8]
    movs r1, #2
    str r1, [r0]
    add r1, r6, #32
    orr r1, r1, #3 /* Adjacent32 bytes, user RW/XN. */
    str r1, [r0, #4]
    add r1, r6, #33
    str r1, [r0, #8]
    movs r1, #3
    str r1, [r0]
    ldr r1, =0x20060003 /* NS stacks, user RW/XN. */
    str r1, [r0, #4]
    ldr r1, =0x20071fe1
    str r1, [r0, #8]
    ldr r0, =0xe000ed94
    movs r1, #5
    str r1, [r0]
    dsb
    isb
    ldr r0, [r6, #4]
    str r0, [r4, #16]
    ldr r1, =0xdeadbeef
ns_mpu_store:
    str r1, [r6, #4]
    ldr r0, [r6, #4]
    str r0, [r4, #20]
    orr r3, r6, #1
    blx r3 /* Still privileged: XN, not AP, must reject this fetch. */
ns_after_mpu_fetch:
    movs r0, #1
    msr control, r0
    isb
ns_mpu_load:
    ldr r0, [r6, #4]
    ldr r1, =0x9135ac20
    add r1, r5
    str r1, [r6, #32]
    ldr r0, [r6, #32]
    str r0, [r4, #24]
    mrs r0, control
    str r0, [r4, #40]
    ldr r0, =0x7326a9e1
    add r0, r0, r5, lsl #12
    ldr r3, =gateway
    blx r3
    str r0, [r4, #44]
    b ns_finish
#endif
.thumb_func
ns_fault:
#if CASE == 47
    push {r3, lr}
    add r0, sp, #8
    ldr r2, [r4, #48]
    adds r2, #1
    str r2, [r4, #48]
    cmp r2, #3
    bhi ns_fail
    mrs r1, ipsr
    str r1, [r4, #52]
    cmp r1, #4
    bne ns_fail
    ldr r1, =0xe000ed28
    ldr r1, [r1]
    str r1, [r4, #56]
    movs r3, #0x82
    cmp r2, #2
    it eq
    moveq r3, #1
    cmp r1, r3
    bne ns_fail
    ldr r1, =0xe000ed38
    ldr r1, [r1]
    str r1, [r4, #64]
    cmp r1, #0
    bne ns_fail
    ldr r1, [r0, #24]
    ldr r3, =ns_mpu_store
    cmp r2, #1
    beq 5f
    mov r3, r6
    cmp r2, #2
    beq 5f
    ldr r3, =ns_mpu_load
5:  cmp r1, r3
    bne ns_fail
    cmp r2, #2
    beq 6f
    ldr r1, =0xe000ed34
    ldr r1, [r1]
    str r1, [r4, #36]
    add r3, r6, #4
    cmp r1, r3
    bne ns_fail
    ldr r1, [r0, #24]
    adds r1, #2 /* These data probes are explicit16-bit instructions. */
    b 7f
6:  ldr r1, =ns_after_mpu_fetch
7:  str r1, [r0, #24]
    movs r1, #0
    str r1, [r0]
    ldr r1, =0xe000ed28
    ldr r2, [r1]
    str r2, [r1]
    pop {r3, lr}
    bx lr
#else
    b ns_fail
#endif
ns_fail:
    movs r0, #0
    str r0, [r4, #12]
ns_finish:
    ldr r0, =0x434f4d50
    str r0, [r4]
    dmb
    sev
8:  wfe
    b 8b
.ltorg
