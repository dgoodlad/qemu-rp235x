/*
 * Unchanged-ROM flash-to-DMA isolation diagnostic, not an SDK runtime.
 * Uses real flash reads, SRAM writes, channel attributes and MPU checks.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "boot/picobin.h"
.syntax unified
.cpu cortex-m33
.thumb
.section .vectors,"a"
.word 0x20080000
.word boot_entry
.rept 14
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
    ldr r5, =0x50000000
    ldr r6, =0x40060000
    ldr r7, =0x20080100
    ldr r0, =0x40023000
    movs r1, #4
    str r1, [r0] /* Release the actual DMA peripheral reset. */
    movs r1, #0
    str r1, [r5, #0x480] /* NSU channel; not CPU/debugger attributes. */
    ldr r0, =payload
    str r0, [r5]
    str r7, [r5, #4]
    movs r0, #2
    str r0, [r5, #8]
    ldr r0, =0x007e0059 /* Permanent, words, both addresses increment. */
    str r0, [r5, #12]
    bl wait_done
    ldr r0, [r7]
    str r0, [r4, #4]
    ldr r0, [r7, #4]
    str r0, [r4, #8]
    ldr r0, =0x51a7c03d
    str r0, [r7, #8]
    ldr r0, =0xacce00bf
    str r0, [r6, #0x18] /* Deny only DMA; CPU still executes cached flash. */
    ldr r0, =payload
    str r0, [r5]
    add r0, r7, #8
    str r0, [r5, #4]
    movs r0, #1
    str r0, [r5, #8]
    ldr r0, =0x007e0059
    str r0, [r5, #12]
    bl wait_done
    str r0, [r4, #12] /* Read error from warmed XIP source. */
    ldr r0, =0xacce00ff
    str r0, [r6, #0x18]
    str r7, [r5, #0x504]
    orr r0, r7, #7
    str r0, [r5, #0x508] /* MPU requires SP for the SRAM destination. */
    ldr r0, =payload
    str r0, [r5]
    add r0, r7, #8
    str r0, [r5, #4]
    ldr r0, =0x407e0059 /* W1C read error and restart. */
    str r0, [r5, #12]
    bl wait_done
    str r0, [r4, #16] /* Write error; neither CPU nor DMA did a raw copy. */
    ldr r0, [r7, #8]
    str r0, [r4, #20]
    ldr r0, =0x444d4130
    str r0, [r4]
    dsb
.global dma_wait
dma_wait:
    wfe
    b dma_wait
.thumb_func
wait_done:
    ldr r0, [r5, #12]
    tst r0, #0x4000000
    bne wait_done
    bx lr
.thumb_func
fault:
    b fault
.balign 4
payload:
    .word 0x7326a9e1, 0x5e913c47
