/* Standalone real-ROM CPU1 FIFO launch diagnostic; not an SDK runtime.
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
.word dead
.endr
.section .embedded_block,"a"
block:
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
ldr r4, =0xd0000000
adr r5, commands
movs r6, #0
send_next:
ldr r7, [r5, r6, lsl #2]
cmp r7, #0
bne push
drain:
ldr r0, [r4, #0x50]
lsls r0, r0, #31
bpl drained
ldr r0, [r4, #0x58]
b drain
drained:
sev
push:
ldr r0, [r4, #0x50]
lsls r0, r0, #30
bpl push
str r7, [r4, #0x54]
sev
pop:
ldr r0, [r4, #0x50]
lsls r0, r0, #31
bpl pop
ldr r0, [r4, #0x58]
cmp r0, r7
ite eq
addeq r6, #1
movne r6, #0
cmp r6, #6
bne send_next
/* Exchange asymmetric words after ROM, not merely the launch echoes. */
ldr r7, =0x13e7b9a2
bl fifo_push
bl fifo_pop
ldr r0, =0x2007f000
#ifdef RELAUNCH
/* Once core 1 has run, do what the SDK's multicore_reset_core1() does: hold
 * it in PSM.FRCE_OFF, release it, then wait for the ROM's zero. No salt is
 * written: the ROM needs the one from boot. Then launch core 1 again. */
ldr r1, [r0, #32]
cmp r1, #2
beq relaunched
ldr r1, =0x40018000
mov r2, #0x01000000
add r3, r1, #0x2000
str r2, [r3, #4]
held:
ldr r3, [r1, #4]
tst r3, r2
beq held
add r3, r1, #0x3000
str r2, [r3, #4]
bl fifo_pop
str r7, [r0, #36]
movs r6, #0
b send_next
relaunched:
#endif
str r7, [r0, #8]
ldr r1, [r4]
str r1, [r0, #24]
ldr r1, =0xc001a4c0
str r1, [r0]
dsb
.global core0_wait
.type core0_wait, %function
core0_wait: wfe
b core0_wait
.balign 4
commands:
.word 0, 0, 1, 0x10000000, 0x2007e000, core1
.thumb_func
core1:
ldr r4, =0xd0000000
bl fifo_pop
ldr r0, =0x2007f000
#ifdef RELAUNCH
ldr r1, [r0, #32]
adds r1, #1
str r1, [r0, #32]
#endif
str r7, [r0, #12]
mov r1, sp
str r1, [r0, #16]
ldr r1, =0xe000ed08
ldr r1, [r1]
str r1, [r0, #20]
ldr r1, [r4]
str r1, [r0, #28]
ldr r7, =0x9c4d8f16
bl fifo_push
ldr r1, =0xc101a4c1
str r1, [r0, #4]
dsb
.global core1_wait
.type core1_wait, %function
core1_wait: wfe
b core1_wait
.thumb_func
fifo_push:
ldr r1, [r4, #0x50]
lsls r1, r1, #30
bpl fifo_push
str r7, [r4, #0x54]
sev
bx lr
.thumb_func
fifo_pop:
ldr r1, [r4, #0x50]
lsls r1, r1, #31
bpl fifo_pop
ldr r7, [r4, #0x58]
bx lr
.thumb_func
dead: b dead
