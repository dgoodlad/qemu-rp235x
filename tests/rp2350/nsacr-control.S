/* SPDX-License-Identifier: GPL-2.0-or-later */
.syntax unified
.cpu cortex-m33
.thumb
#ifndef CASE
#define CASE 6
#endif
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
    ldr r0, =0xe000ed24
#if CASE == 6
    ldr r1, =0x40000
#else
    ldr r1, =0x20000 /* Secure BusFault; AIRCR.BFHFNMINS reset value is zero. */
#if CASE == 29
    ldr r2, =0x40023000
    ldr r3, =0x6c0 /* IO and pad consumers in both banks. */
    str r3, [r2]
    ldr r2, =0x40060068
    ldr r3, =0xacce00ff
    str r3, [r2]
    str r3, [r2, #4]
    str r3, [r2, #8]
    str r3, [r2, #12]
    ldr r2, =0x4006000c
    ldr r3, =0x80010002
    str r3, [r2]
    ldr r3, =0x14000001
    str r3, [r2, #4]
#elif CASE == 40
    cmp r5, #0
    bne 8f
    ldr r2, =0x40023000
    movs r3, #4
    str r3, [r2]
    ldr r2, =0x40060044
    ldr r3, =0xacce00ff
    str r3, [r2]
    ldr r2, =0x50000504
    ldr r3, =0x10000000
    str r3, [r2]
    ldr r3, =0x10000007 /* Secure/privileged region hides its addresses. */
    str r3, [r2, #4]
    ldr r2, =0x20001200
    movs r3, #1
    str r3, [r2]
    dmb
    sev
8:  ldr r2, =0x20001200
    ldr r3, [r2]
    cmp r3, #0
    bne 9f
    wfe
    b 8b
9:  ldr r2, =0x50000488 /* Delegate channels2/3 as NSP before lock. */
    add r2, r2, r5, lsl #2
    movs r3, #1
    str r3, [r2]
    ldr r2, =0x50000000 /* Channels0/1 remain SP with a held canary. */
    add r2, r2, r5, lsl #6
    ldr r3, =0x915ac03d
    add r3, r5
    str r3, [r2]
    ldr r2, =0x20080100
    add r2, r2, r5, lsl #12
    ldr r3, =0x51a7c03d
    add r3, r5
    str r3, [r2]
#elif CASE == 38
    ldr r2, =0x20080004
    add r2, r2, r5, lsl #12
    ldr r3, =0x51a7c03d
    add r3, r5
    str r3, [r2]
#elif CASE == 33
    ldr r2, =0xd000011c
    add r2, r2, r5, lsl #2
    ldr r3, [r2] /* Hold Secure lock7/8 before actual NS entry. */
    ldr r2, =0xd0000054
    ldr r3, =0x915a0000
    add r3, r5
    str r3, [r2]
    ldr r2, =0xd0020054
    ldr r3, =0x6ac30000
    add r3, r5
    str r3, [r2]
    ldr r2, =0x20001200
    movs r3, #1
    str r3, [r2, r5, lsl #2]
    dmb
    sev
    eor r3, r5, #1
6:  ldr r3, [r2, r3, lsl #2]
    cmp r3, #0
    bne 7f
    wfe
    eor r3, r5, #1
    b 6b
7:
#elif CASE == 31 || CASE == 34
    /* XIP_MAIN defaults open; test the separate XIP_CTRL NS restriction. */
#else
#if CASE == 21
    ldr r2, =0x400600b0
    ldr r3, =0xacce00ba /* ACCESSCTRL explicitly permits NS privileged. */
    str r3, [r2]
    ldr r2, =0x401000b0
    movs r3, #0x2c
    mla r2, r5, r3, r2 /* Core0 SCRATCH0; core1 BOOT3. */
    ldr r3, =0x51a7c03d
    add r3, r3, r5
#else
    ldr r2, =0x400e0000
    ldr r3, =0x51a7c03d
#endif
    str r3, [r2]
#endif
#endif
    str r1, [r0] /* Secure UsageFault enabled. */
    ldr r0, =0xe002ed24
    str r1, [r0] /* NS UsageFault enabled so wrong-bank routing is observable. */
    ldr r0, =0xe002ed88
    ldr r1, =0xc000
    str r1, [r0] /* NS CPACR enables CP7. */
    ldr r0, =0xe000ed8c
    movs r1, #0
    str r1, [r0] /* Secure NSACR denies CP7. */
    ldr r0, =0xe000edd8
    str r1, [r0]
    ldr r0, =0xe000eddc
    ldr r1, =0x20000400
    str r1, [r0]
    ldr r0, =0xe000ede0
    ldr r1, =0x20081fe1
    str r1, [r0]
#if CASE == 31 || CASE == 34
    ldr r0, =0xe000edd8
    movs r1, #1
    str r1, [r0]
    ldr r0, =0xe000eddc
    ldr r1, =0x10000000
    str r1, [r0]
    ldr r0, =0xe000ede0
    ldr r1, =0x1dffffe1
    str r1, [r0]
#endif
    ldr r0, =0xe000edd0
    movs r1, #1
    str r1, [r0]
    ldr r0, =0xe002ed08
    ldr r1, =0x20000400
    str r1, [r0]
    ldr r0, =0x20070000
    sub r0, r0, r5, lsl #12
    msr msp_ns, r0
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
secure_fault:
#if CASE == 21
    push {lr}
#endif
    bl mailbox
    mrs r0, ipsr
    str r0, [r4, #52]
#if CASE == 6
    cmp r0, #6
#else
    cmp r0, #5
#endif
    bne fail
    ldr r0, =0xe000ed28
    ldr r1, [r0]
    str r1, [r4, #56]
#if CASE == 6
    ldr r0, =0x80000
#else
    ldr r0, =0x8200
#endif
    cmp r0, r1
    bne fail
    ldr r0, =0xe002ed28
    ldr r0, [r0]
    str r0, [r4, #16]
    cmp r0, #0
    bne fail
    mrs r0, msp_ns
    ldr r0, [r0, #24]
    ldr r1, =ns_probe
    cmp r0, r1
    bne fail
#if CASE != 6
    ldr r0, =0xe000ed38
    ldr r0, [r0]
    str r0, [r4, #64]
#if CASE == 29
    ldr r1, =0xd0020008
    cmp r0, r1
    bne fail
    ldr r1, =0x40028014 /* Hidden GPIO2 control. */
    cmp r5, #0
    it ne
    ldrne r1, =0x4003003c /* Hidden QSPI SD3 control. */
    ldr r0, [r1]
    str r0, [r4, #44]
    cmp r0, #31
    bne fail
    ldr r1, =0x4003800c /* Hidden GPIO2 pad. */
    ldr r2, =0x116
    cmp r5, #0
    beq 4f
    ldr r1, =0x40040014 /* Hidden QSPI SD3 pad, not IO order. */
    ldr r2, =0x15a
4:  ldr r0, [r1]
    cmp r0, r2
    bne fail
#elif CASE == 40
    ldr r1, =0x50000000
    add r1, r1, r5, lsl #6
    cmp r0, r1
    bne fail
    ldr r0, [r1]
    str r0, [r4, #40]
    ldr r1, =0x915ac03d
    add r1, r5
    cmp r0, r1
    bne fail
    ldr r0, =0x50000480
    add r0, r0, r5, lsl #2
    ldr r0, [r0]
    str r0, [r4, #44]
    cmp r0, #7
    bne fail
#elif CASE == 38
    ldr r1, =0x20080004
    add r1, r1, r5, lsl #12
    cmp r0, r1
    bne fail
    ldr r0, [r1]
    str r0, [r4, #36]
    ldr r1, =0x51a7c03d
    add r1, r5
    cmp r0, r1
    bne fail
    ldr r0, =0x4006003c
    add r0, r0, r5, lsl #2
    ldr r0, [r0]
    str r0, [r4, #40]
    cmp r0, #0xfe
    bne fail
#elif CASE == 33
    ldr r1, =0xd0020054
    cmp r0, r1
    bne fail
    ldr r0, =0xd000011c
    add r0, r0, r5, lsl #2
    ldr r0, [r0] /* NS release/reclaim must not release Secure canary. */
    cmp r0, #0
    bne fail
    ldr r0, =0xd0000058
    ldr r0, [r0]
    str r0, [r4, #36]
    eor r1, r5, #1
    ldr r2, =0x915a0000
    add r1, r2
    cmp r0, r1
    bne fail
    ldr r0, =0xd0020050
    ldr r0, [r0]
    str r0, [r4, #40]
    cmp r0, #2
    bne fail
#elif CASE == 31 || CASE == 34
#if CASE == 34
    ldr r1, =0x18000000
#else
    ldr r1, =0x1c000000
#endif
    cmp r0, r1
    bne fail
    ldr r0, [r4, #20]
    ldr r1, =0x10234567
    cmp r0, r1
    bne fail
#if CASE == 34
    ldr r0, =0x400d2000
    movs r1, #1
    str r1, [r0] /* Disconnect QMI before proving the NS-denied tag survived. */
    ldr r0, =0x10000000
    ldr r0, [r0]
    str r0, [r4, #24]
    ldr r1, =0x10234567
    cmp r0, r1
    bne fail
#endif
#else
#if CASE == 21
    ldr r1, =0x401000b0
    movs r2, #0x2c
    mla r1, r5, r2, r1
    ldr r2, [r4, #48]
    add r3, r1, r2, lsl #12
    cmp r0, r3
    bne fail
#else
    ldr r1, =0x400e0000
    cmp r0, r1
    bne fail
#endif
    ldr r0, [r1]
    str r0, [r4, #20]
    ldr r1, =0x51a7c03d
#if CASE == 21
    add r1, r1, r5
#endif
    cmp r0, r1
    bne fail
#endif
#endif
#if CASE == 21
    ldr r0, =0x40100000
    ldr r0, [r0] /* Rejection must precede password processing. */
    str r0, [r4, #24]
    cmp r0, #0
    bne fail
    adds r2, #1
    str r2, [r4, #48]
    cmp r2, #4
    beq complete
    ldr r0, =0xe000ed28
    ldr r1, =0x8200
    str r1, [r0]
    mrs r0, msp_ns
    ldr r1, [r0, #24]
    adds r1, #2
    str r1, [r0, #24]
    pop {pc}
#else
    movs r0, #1
    str r0, [r4, #48]
    b complete
#endif
fail:
    movs r0, #0
    str r0, [r4, #12]
complete:
    dmb
    ldr r0, =0x434f4d50
    str r0, [r4]
    dmb
    sev
2:  wfe
    b 2b
.section .ns_vectors, "a"
.word 0x20070000
.word ns_start
.rept 14
.word ns_fail
.endr
.section .ns_text, "ax"
.thumb_func
ns_start:
#if CASE == 40
    ldr r2, =0x50000488
    add r2, r2, r5, lsl #2
    movs r1, #3 /* NSP cannot set S and escalate its channel. */
    str r1, [r2]
    ldr r1, [r2]
    str r1, [r4, #20]
    movs r1, #0 /* NSP may delegate its unlocked channel to NSU. */
    str r1, [r2]
    ldr r0, =0x50000504
    ldr r1, [r0]
    str r1, [r4, #28]
    ldr r1, [r0, #4]
    str r1, [r4, #32]
    ldr r0, =0x50000080
    add r0, r0, r5, lsl #6
    ldr r1, =0x20080100
    add r1, r1, r5, lsl #12
    str r1, [r0]
    ldr r3, =0x20006100
    add r3, r3, r5, lsl #6
    str r3, [r0, #4]
    movs r1, #1
    str r1, [r0, #8]
    ldr r1, =0x007e4059
    orr r1, r1, r5, lsl #13
    str r1, [r0, #12]
10: ldr r1, [r0, #12]
    tst r1, #0x4000000
    bne 10b
    ldr r1, [r3]
    str r1, [r4, #36]
    movs r1, #3 /* Auto-lock must prevent any later reassignment. */
    str r1, [r2]
    ldr r1, [r2]
    str r1, [r4, #24]
    ldr r0, =0x50000000
    add r0, r0, r5, lsl #6
#elif CASE == 38
    ldr r0, =0x20080004
    add r0, r0, r5, lsl #12
    ldr r1, [r0]
    str r1, [r4, #20]
    ldrb r1, [r0, #2]
    str r1, [r4, #28]
    ldr r2, =0x4006003c
    add r2, r2, r5, lsl #2
    ldr r1, =0xacce0000 /* Only NSU may change, not any other field. */
    str r1, [r2]
    ldr r1, [r2]
    str r1, [r4, #24]
    movs r1, #1
    msr control, r1
    isb
    mrs r1, control
    str r1, [r4, #32]
#elif CASE == 33
    ldr r0, =0xd000011c
    add r0, r0, r5, lsl #2
    movs r2, #0x80
    lsl r2, r2, r5
    ldr r1, [r0] /* Actual NS selects its independent spinlock bank. */
    cmp r1, r2
    bne ns_fail
    movs r1, #0
    str r1, [r0]
    ldr r1, [r0]
    cmp r1, r2
    bne ns_fail
    str r1, [r4, #44]
    ldr r0, =0xd0000050
    ldr r1, [r0]
    str r1, [r4, #20]
    ldr r1, [r0, #8]
    str r1, [r4, #24]
    ldr r1, =0x34e10000
    add r1, r5
    str r1, [r0, #4] /* Actual NS write must target the NS bank. */
    ldr r2, =0x20001210
    movs r3, #1
    str r3, [r2, r5, lsl #2]
    dmb
    sev
    eor r3, r5, #1
8:  ldr r3, [r2, r3, lsl #2]
    cmp r3, #0
    bne 9f
    wfe
    eor r3, r5, #1
    b 8b
9:  ldr r1, [r0, #8]
    str r1, [r4, #28]
    ldr r1, [r0]
    str r1, [r4, #32]
    ldr r0, =0xd0020054
    ldr r1, =0xdeadbeef
#elif CASE == 31 || CASE == 34
#if CASE == 34
    ldr r0, =0x10000000
#else
    ldr r0, =0x14000000
#endif
    ldr r1, [r0] /* Real NS translated read succeeds through the flash. */
    str r1, [r4, #20]
#if CASE == 34
    ldr r0, =0x18000000
    movs r1, #0
#else
    ldr r0, =0x1c000000
#endif
#elif CASE == 29
    ldr r0, =0x4006000c
    ldr r1, =0xffffffff
    str r1, [r0] /* NS writes to masks must be ignored, without a password. */
    str r1, [r0, #4]
    ldr r0, =0xd0000004
    ldr r1, [r0]
    str r1, [r4, #20]
    ldr r1, [r0, #4]
    str r1, [r4, #24]
    ldr r0, =0x4002800c /* Visible GPIO1. */
    ldr r2, =0x40038008
    cmp r5, #0
    beq 5f
    ldr r0, =0x40030014 /* Visible QSPI SCLK. */
    ldr r2, =0x40040004
5:  ldr r1, =0x301f
    str r1, [r0]
    ldr r1, [r0]
    str r1, [r4, #28]
    cmp r5, #0
    ite eq
    addeq r0, #8
    addne r0, #40 /* Hidden GPIO2 / QSPI SD3. */
    add r0, #0x2000
    movs r1, #0xff
    str r1, [r0]
    ldr r1, [r0]
    str r1, [r4, #32]
    add r2, #0x3000
    mov r1, #0x100
    str r1, [r2] /* Clear ISO on the delegated pad. */
    ldr r1, [r2]
    str r1, [r4, #36]
    cmp r5, #0
    ite eq
    addeq r2, #4
    addne r2, #16 /* Hidden pad, in the different pad ordering. */
    ldr r1, =0xffffffff
    str r1, [r2]
    ldr r1, [r2]
    str r1, [r4, #40]
    ldr r0, =0xd0020008
#elif CASE != 6
#if CASE == 21
    ldr r0, =0x401000b0
    movs r3, #0x2c
    mla r0, r5, r3, r0
    movs r2, #0
#else
    ldr r0, =0x400e0000
#endif
    ldr r1, =0xdeadbeef
#endif
#if CASE == 21
ns_next:
    add r3, r0, r2, lsl #12
#endif
ns_probe:
#if CASE == 29 || CASE == 31 || CASE == 38 || CASE == 40
    ldr r0, [r0] /* This NS read must fault under its current permissions. */
#elif CASE == 6
    mrc p7, #1, r0, c0, c0, #0
#elif CASE == 12
    ldr r1, [r0]
#elif CASE == 21
    str r1, [r3]
    adds r2, #1
    cmp r2, #4
    bne ns_next
#else
    str r1, [r0]
#endif
    /* If NSACR is ignored or faults to NS, signal a sticky failure. */
.thumb_func
ns_fail:
    ldr r5, =0xd0000000
    ldr r5, [r5]
    ldr r4, =0x20001000
    add r4, r4, r5, lsl #8
    movs r0, #0
    str r0, [r4, #12]
    ldr r0, =0x434f4d50
    str r0, [r4]
    dmb
    sev
3:  wfe
    b 3b
