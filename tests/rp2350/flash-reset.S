/* Real-ROM dual-core launch, processor-only watchdog reset, then relaunch.
 * No SDK runtime, synthetic boot protocol, or physical reset qualification.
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
ldr r0, =0x2007f000
ldr r1, [r0, #4]
adds r1, #1
str r1, [r0, #4]
cmp r1, #2
bhi dead
ldr r4, =0xd0000000
adr r5, commands
movs r6, #0
/* Same launch protocol as flash-dual.S; the actual ROM consumes each word. */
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
ldr r5, =0x2007f000
ldr r0, [r5, #4]
cmp r0, #1
ite eq
ldreq r7, =0x13e7b9a2
ldrne r7, =0x5e913c47
bl fifo_push
bl fifo_pop
ldr r0, [r5, #4]
cmp r0, #1
bne second_boot
/* First reply and peer observations must survive the subsequent reset. */
str r7, [r5, #24]
ldr r1, [r5, #8]
cmp r1, #1
bne dead
ldr r1, =0x8faa36b4
cmp r7, r1
bne dead
ldr r1, =0x40018008
ldr r0, =0x01800000
str r0, [r1]
ldr r1, =0x400d800c
ldr r0, =0x72a91c53
str r0, [r1]
dsb
ldr r1, =0x400da000
mov r0, #0x80000000
str r0, [r1]                 /* FORCE, not a QMP/global reset. */
dsb
b dead
second_boot:
str r7, [r5, #28]
ldr r1, =0x400d8008
ldr r0, [r1]
str r0, [r5, #12]
ldr r0, [r1, #4]
str r0, [r5, #16]
ldr r1, =0x40018008
ldr r0, [r1]
str r0, [r5, #20]
ldr r0, [r4]
str r0, [r5, #40]
ldr r0, =0x52535430
str r0, [r5]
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
ldr r5, =0x2007f000
ldr r0, [r5, #8]
adds r0, #1
str r0, [r5, #8]
cmp r0, #2
bhi dead
mov r1, sp
str r1, [r5, #32]
ldr r1, =0xe000ed08
ldr r1, [r1]
str r1, [r5, #36]
ldr r1, [r4]
str r1, [r5, #44]
bl fifo_pop
ldr r1, =0x9c4d8f16
eors r7, r1
/* Publish observations before core0 can reset or complete. */
dmb
bl fifo_push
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
