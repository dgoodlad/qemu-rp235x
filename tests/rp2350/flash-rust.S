/* Standalone firmware startup, not Pico SDK or cortex-m-rt startup.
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
.word PICOBIN_BLOCK_MARKER_START
.byte PICOBIN_BLOCK_ITEM_1BS_IMAGE_TYPE, 1
.hword PICOBIN_IMAGE_TYPE_IMAGE_TYPE_AS_BITS(EXE) | PICOBIN_IMAGE_TYPE_EXE_SECURITY_AS_BITS(S) | PICOBIN_IMAGE_TYPE_EXE_CPU_AS_BITS(ARM) | PICOBIN_IMAGE_TYPE_EXE_CHIP_AS_BITS(RP2350)
.byte PICOBIN_BLOCK_ITEM_2BS_LAST
.hword 1
.byte 0
.word 0
.word PICOBIN_BLOCK_MARKER_END
.section .text,"ax"
.global boot_entry
.thumb_func
boot_entry:
/* Poison BSS to distinguish real clearing from fresh-process SRAM zeros. */
ldr r0, =_sbss
ldr r1, =_ebss
ldr r2, =0xa96735ce
1: cmp r0, r1
bhs 2f
str r2, [r0], #4
b 1b
2: ldr r0, =_sidata
ldr r1, =_sdata
ldr r2, =_edata
3: cmp r1, r2
bhs 4f
ldr r3, [r0], #4
str r3, [r1], #4
b 3b
4: ldr r0, =_sbss
ldr r1, =_ebss
movs r2, #0
5: cmp r0, r1
bhs 6f
str r2, [r0], #4
b 5b
6: ldr r0, =0x2007f000
bl rust_main
ldr r1, =0x2007f000
str r0, [r1]
dsb
.global rust_wait
rust_wait: wfe
b rust_wait
.thumb_func
fault: b fault
.section .note.GNU-stack,"",%progbits
