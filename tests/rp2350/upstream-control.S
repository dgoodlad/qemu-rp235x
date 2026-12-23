/* Unaffected M33/IDAU/FPU control on upstream mps2-an505.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
.syntax unified
.cpu cortex-m33
.fpu fpv5-sp-d16
.thumb
.section .vectors, "a"
.word 0x20004000
.word Reset_Handler
.rept 14
.word handler
.endr
.text
.thumb_func
.global Reset_Handler
Reset_Handler:
    ldr r4, =0xe000e01c
#ifdef CALIBRATION_ONLY
    /* Preserve automatic reload-style TENMS: 1MHz * 10ms - 1 = 9999. */
    ldr r0, =9999
#else
    /* mps2-an505/an547 supply no external SysTick reference. */
    ldr r0, =0x80000000
#endif
    ldr r5, [r4]
    cmp r0, r5
    bne fail
    ldr r1, =0x5e913c47
    str r1, [r4]
    ldr r5, [r4]
    cmp r0, r5
    bne fail
#ifdef CALIBRATION_ONLY
    b success
#else
    ldr r4, =0xe002e01c
    ldr r5, [r4]
    cmp r0, r5
    bne fail
#endif
    ldr r4, =0xe000ed98
    movs r0, #3
    str r0, [r4]
    ldr r5, [r4]
    cmp r5, #3
    bne fail
    movs r0, #0x100
    str r0, [r4] /* Out-of-range RNR masks, rather than preserving region 3. */
    ldr r5, [r4]
    cmp r5, #0
    bne fail
    ldr r6, [r4, #-8] /* MPU_TYPE.DREGION, also exercise a 12-region MPU. */
    ubfx r6, r6, #8, #8
    subs r6, #1
    movs r0, #31
    str r0, [r4]
    ldr r5, [r4]
    cmp r5, r6 /* Mask by count-1, not the next power-of-two width. */
    bne fail
    movs r0, #0
    str r0, [r4] /* MPU_RNR */
    ldr r0, =0x20000010
    str r0, [r4, #8] /* RLAR bit 4 is RES0 on M33, PXN on v8.1-M. */
    ldr r5, [r4, #8]
#ifndef EXPECT_V81M
    bic r0, r0, #0x10
#endif
    cmp r0, r5
    bne fail
    ldr r4, =0xe000ed88
    ldr r0, =0x00f0c000
    str r0, [r4]
    dsb
    isb
    ldr r5, [r4]
    ldr r0, =0x00f00000
    cmp r0, r5 /* CP7 must remain RAZ/WI without a coprocessor provider. */
    bne fail
    vmov.f32 s0, #1.0
    vadd.f32 s0, s0, s0
    vmov r5, s0
    ldr r0, =0x40000000
    cmp r0, r5
    bne fail
    ldr r0, =0xe000ed24
    ldr r1, =0x40000
    str r1, [r0] /* enable UsageFault */
    movs r6, #0
    mrc p7, #1, r0, c0, c0, #0
    cmp r6, #1
    bne fail
success:
    ldr r0, =0x20000000
    movs r1, #0x5a
    str r1, [r0]
    movs r0, #4
    ldr r1, =passed
    bkpt #0xab
    ldr r1, =exit_success
    b exit
fail:
    ldr r0, =0x20000000
    movs r1, #0xee
    str r1, [r0]
    ldr r1, =exit_failure
exit:
    movs r0, #0x20
    bkpt #0xab
    b exit
.thumb_func
handler:
    mrs r0, ipsr
    cmp r0, #6
    bne fail
    ldr r0, =0xe000ed28
    ldr r1, [r0]
    ldr r2, =0x80000
    cmp r1, r2
    bne fail
    str r2, [r0]
    movs r6, #1
    ldr r0, [sp, #24]
    adds r0, #4
    str r0, [sp, #24]
    bx lr
.align 2
exit_success: .word 0x20026, 0
exit_failure: .word 0x20026, 1
passed: .asciz "M33-CONTROL-PASS\n"
