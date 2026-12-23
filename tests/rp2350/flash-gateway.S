/* Unchanged-ROM boot and actual NSC permission/buffer validation diagnostic.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#if defined(INVALID_ENTRY) && defined(UNPRIVILEGED_CALLER)
#error Select one gateway variant
#endif
#include "boot/picobin.h"
.syntax unified
.cpu cortex-m33
.thumb
.section .vectors,"a"
.word 0x20080000
.word boot_entry
#ifdef INVALID_ENTRY
.rept 5
.word fault
.endr
.word secure_fault
.rept 8
#else
.rept 14
#endif
.word fault
.endr
.section .embedded_block,"a"
.balign 4
block:
.word PICOBIN_BLOCK_MARKER_START
.byte PICOBIN_BLOCK_ITEM_1BS_IMAGE_TYPE, 1
.hword PICOBIN_IMAGE_TYPE_IMAGE_TYPE_AS_BITS(EXE) | PICOBIN_IMAGE_TYPE_EXE_SECURITY_AS_BITS(S) | PICOBIN_IMAGE_TYPE_EXE_CPU_AS_BITS(ARM) | PICOBIN_IMAGE_TYPE_EXE_CHIP_AS_BITS(RP2350)
.byte PICOBIN_BLOCK_ITEM_2BS_LAST
.hword (block_end - block - 16) / 4
.byte 0
.word 0
.word PICOBIN_BLOCK_MARKER_END
block_end:
.section .text,"ax"
.global boot_entry
.thumb_func
boot_entry:
    ldr r4, =0x2007f000
    /* Real SDK lookup convention: halfword pointer at ROM offset0x16. */
    movs r0, #0x16
    ldrh r7, [r0]
    movw r0, #0x5347 /* GS */
    movs r1, #0x10 /* RT_FLAG_FUNC_ARM_NONSEC */
    blx r7
    cmp r0, #0
    beq fault
    mov r8, r0
    movw r0, #0x5053 /* SP */
    movs r1, #4 /* RT_FLAG_FUNC_ARM_SEC */
    blx r7
    cmp r0, #0
    beq fault
    mov r9, r0
    /* Only this SRAM window becomes NS. Retain ROM's real NSC attribution. */
    ldr r0, =0xe000edd8
    movs r1, #0
    str r1, [r0]
    ldr r1, =0x20060000
    str r1, [r0, #4]
    ldr r1, =0x2006ffe1
    str r1, [r0, #8]
    dsb
    isb
    /* Copy the small NS caller; no synthetic SG or ROM/BOOTRAM patch. */
    adr r0, ns_caller
    ldr r1, =0x20060000
    adr r2, ns_caller_end
1:  ldr r3, [r0], #4
    str r3, [r1], #4
    cmp r0, r2
    blo 1b
    ldr r0, =0x20068000
    msr msp_ns, r0
#ifdef UNPRIVILEGED_CALLER
    movs r0, #1 /* NS Thread uses MSP with nPRIV set. */
#else
    movs r0, #0
#endif
    msr control_ns, r0
    ldr r5, =0x20061000
    ldr r0, =0x51a7c03d
    str r0, [r5]
    ldr r0, =0x7326a9e1
    str r0, [r5, #4]
    ldr r0, =0x9c4d8f16
    str r0, [r5, #8]
    ldr r0, =0xa1375ec9
    str r0, [r5, #12]
    movs r0, #0
    str r0, [r5, #16] /* NS call counter, not a Secure acknowledgement. */
#ifdef INVALID_ENTRY
    str r0, [r4, #96] /* Actual SecureFault count. */
    ldr r0, =0xe000ede4
    movs r1, #1
    str r1, [r0] /* Clear stale INVEP before the deliberate bad entry. */
    ldr r0, =0xe000ed24
    ldr r1, [r0]
    orr r1, #0x80000
    str r1, [r0] /* Enable SecureFault, not escalation/NOCP suppression. */
#endif
    bl deny
    str r0, [r4, #4]
    add r0, r5, #4
    bl call_ns
    str r0, [r4, #8]
    ldm r5, {r0-r3}
    add r6, r4, #12
    stm r6, {r0-r3}
    movs r0, #0 /* BOOTROM_NS_API_get_sys_info */
    movs r1, #1
    blx r9
    str r0, [r4, #28]
    add r0, r5, #4
    bl call_ns
    str r0, [r4, #32]
    ldr r0, [r5, #4]
    str r0, [r4, #36]
    ldr r0, [r5, #8]
    str r0, [r4, #40]
    ldr r6, =0x20070000 /* Secure, outside the NS SAU window. */
    ldr r0, =0x81b942e7
    str r0, [r6]
    ldr r0, =0x4cd63a19
    str r0, [r6, #4]
    mov r0, r6
    bl call_ns
    str r0, [r4, #44]
    ldm r6, {r0-r1}
    str r0, [r4, #48]
    str r1, [r4, #52]
    ldr r6, =0x2006fffc /* Starts NS, ends Secure. */
    ldr r0, =0xab8e2197
    str r0, [r6]
    ldr r0, =0xcd71f632
    str r0, [r6, #4]
    mov r0, r6
    bl call_ns
    str r0, [r4, #56]
    ldm r6, {r0-r1}
    str r0, [r4, #60]
    str r1, [r4, #64]
    bl deny
    str r0, [r4, #68]
    add r0, r5, #4
    bl call_ns
    str r0, [r4, #72]
    ldr r0, [r5, #4]
    str r0, [r4, #76]
    ldr r0, [r5, #8]
    str r0, [r4, #80]
#ifdef INVALID_ENTRY
    movs r0, #0
    movs r1, #1
    blx r9
    str r0, [r4, #116]
    add r8, #4 /* Enter after SG: this must not execute the ROM body. */
    add r0, r5, #4
    bl call_ns
    str r0, [r4, #120]
    sub r8, #4
    add r0, r5, #4
    bl call_ns /* A legitimate gateway must still work after fault return. */
    str r0, [r4, #124]
    ldr r0, [r5, #4]
    str r0, [r4, #128]
    ldr r0, [r5, #8]
    str r0, [r4, #132]
#endif
    ldr r0, [r5]
    str r0, [r4, #84]
    ldr r0, [r5, #12]
    str r0, [r4, #88]
    ldr r0, [r5, #16]
    str r0, [r4, #92]
#ifdef UNPRIVILEGED_CALLER
    ldr r0, [r5, #20]
    str r0, [r4, #96] /* Actual NS CONTROL, not the Secure setup value. */
    ldr r0, [r5, #24]
    str r0, [r4, #100] /* Actual NS IPSR: privilege claim is Thread-only. */
#endif
    ldr r0, =0x4e534330
    str r0, [r4]
    dsb
.global gateway_wait
gateway_wait:
    wfe
    b gateway_wait
.thumb_func
deny:
    movs r0, #0
    movs r1, #0
    bx r9
.thumb_func
call_ns:
    push {r6, lr}
    movs r1, #2 /* Two output words: supported flags and CPU architecture. */
    movs r2, #4 /* SYS_INFO_CPU_INFO */
    mov r3, r8
    ldr r6, =0x20060000 /* BLXNS requires bit0 clear. */
    blxns r6
    pop {r6, pc}
#ifdef INVALID_ENTRY
.thumb_func
secure_fault:
    ldr r0, =0x2007f000
    ldr r1, [r0, #96]
    adds r1, #1
    str r1, [r0, #96]
    mrs r1, ipsr
    str r1, [r0, #100]
    ldr r2, =0xe000ede4
    ldr r1, [r2]
    str r1, [r0, #104]
    str r1, [r2] /* W1C; exact observed SFSR remains in the result. */
    ldr r2, =0xe002ed28
    ldr r1, [r2]
    str r1, [r0, #108]
    mrs r2, msp_ns
    ldr r1, [r2, #24]
    str r1, [r0, #112] /* Exact faulting ROM PC, not an inferred address. */
    ldr r1, [r2, #20] /* Stacked LR points after the NS wrapper's BLX. */
    bic r1, #1
    str r1, [r2, #24]
    dsb
    bx lr
#endif
.thumb_func
fault:
    b fault
.ltorg
.balign 4
ns_caller:
    push {r4, lr}
    ldr r4, =0x20061010
    ldr r12, [r4]
    add r12, #1
    str r12, [r4]
#ifdef UNPRIVILEGED_CALLER
    mrs r12, control
    str r12, [r4, #4]
    mrs r12, ipsr
    str r12, [r4, #8]
#endif
    blx r3 /* Actual ROM NSC entry selected by GS/ARM_NONSEC lookup. */
    pop {r4, lr}
    bx lr /* FNC_RETURN from BLXNS; no custom return gateway. */
.ltorg
.balign 4
ns_caller_end:
