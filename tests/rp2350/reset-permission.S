/* SPDX-License-Identifier: GPL-2.0-or-later */
.syntax unified
.cpu cortex-m33
.thumb
.section .vectors, "a"
.word 0x20080000
.word Reset_Handler
.rept 14
.word fail
.endr
.text
.thumb_func
.global Reset_Handler
Reset_Handler:
    ldr r5, =0xd0000000
    ldr r5, [r5]
    ldr r4, =0x20001000
    add r4, r4, r5, lsl #8
    ldr r0, =0x20080000
    sub r0, r0, r5, lsl #12
    mov sp, r0
    ldr r6, =0x20001240
    ldr r0, [r6, r5, lsl #2]
    adds r0, #1
    str r0, [r6, r5, lsl #2]
    dmb
    sev
    cmp r0, #2
    beq rebooted
    cmp r0, #1
    bne fail
    movs r0, #0
    movs r1, #18
    mov r2, r4
1:  str r0, [r2], #4
    subs r1, #1
    bne 1b
    str r5, [r4, #4]
    movs r0, #49
    str r0, [r4, #8]
    ldr r0, =0x13579bdf
    str r0, [r4, #12]
    ldr r0, =0x2468ace0
    str r0, [r4, #68]
    /* Core1 must stay on its first boot while core0 resets. */
    cmp r5, #0
    bne wait_core0
1:  ldr r0, [r6, #4]
    cmp r0, #1
    beq configure
    wfe
    b 1b
wait_core0:
    ldr r0, =0x20001250
1:  ldr r1, [r0]
    cmp r1, #1
    beq configure
    wfe
    b 1b
configure:
    ldr r0, =0xe000ed0c
    ldr r1, =0x05fa0008 /* Secure-only reset requests. */
    str r1, [r0]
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
    movs r1, #2
    str r1, [r0]
    ldr r1, =0x20000600
    str r1, [r0, #4]
    ldr r1, =0x20000663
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
    dsb
    isb
    ldr r0, =ns_start
    bic r0, r0, #1
    bxns r0
rebooted:
    /* Mailbox observations must survive, not be reconstructed after reset. */
    ldr r0, =0xe000ed0c
    ldr r0, [r0]
    and r0, r0, #8
    str r0, [r4, #44]
    ldr r0, [r6, r5, lsl #2]
    str r0, [r4, #36]
    cmp r5, #0
    bne peer_done
    ldr r0, [r6, #4]
    cmp r0, #1
    bne fail
    ldr r0, =0x20001250
    movs r1, #1
    str r1, [r0]
    dmb
    sev
1:  ldr r0, [r6, #4]
    cmp r0, #2
    beq peer_done
    wfe
    b 1b
peer_done:
    eor r0, r5, #1
    ldr r0, [r6, r0, lsl #2]
    str r0, [r4, #40]
    ldr r0, =0x434f4d50
    dmb
    str r0, [r4]
    dsb
1:  wfe
    b 1b
.thumb_func
fail:
    b fail
.ltorg
.section .gateway, "ax"
.thumb_func
gateway:
    sg
    ldr r0, =0xe000ed0c
    ldr r1, [r0]
    and r1, r1, #8
    str r1, [r4, #20] /* NS writes must not clear the Secure-only gate. */
    ldr r1, =0x05fa0000
    str r1, [r0]
    dsb
    isb
    ldr r1, [r0]
    and r1, r1, #8
    str r1, [r4, #32]
    bxns lr
.ltorg
.section .ns_vectors, "a"
.word 0x20070000
.word ns_start
.rept 14
.word ns_fail
.endr
.section .ns_text, "ax"
.thumb_func
ns_start:
    ldr r0, =0xe000ed0c
    ldr r1, [r0]
    and r1, r1, #8
    str r1, [r4, #24] /* Secure-only policy bit is RAZ in NS. */
    ldr r1, =0x05fa000c /* Attempt to set policy and request reset from NS. */
    str r1, [r0]
    dsb
    isb
    movs r1, #1
    str r1, [r4, #16]
    ldr r1, =0x05fa0004 /* Attempt to clear policy and request reset. */
    str r1, [r0]
    dsb
    isb
    movs r1, #2
    str r1, [r4, #16]
    bl gateway
    ldr r0, =0xe000ed0c
    ldr r1, =0x05fb0004 /* Wrong key, now with NS resets permitted. */
    str r1, [r0]
    dsb
    isb
    movs r1, #1
    str r1, [r4, #28]
    ldr r1, =0x05fa0004
    str r1, [r0]
    dsb
    isb
.thumb_func
ns_fail:
    b ns_fail /* Missing permitted reset or unexpected exception times out. */
.ltorg
