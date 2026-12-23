/*
 * Standalone flash boot diagnostic, not an SDK runtime or silicon oracle.
 * Metadata uses the pinned SDK boot/picobin.h definitions and single-block
 * layout from pico_crt0/embedded_start_block.inc.S.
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
ldr r0, =0x2007f000
ldr r1, =0xb007a4c0
str r1, [r0]
dsb
1: wfe
b 1b
.thumb_func
fault:
b fault
