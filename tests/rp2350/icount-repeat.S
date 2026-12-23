/* Guests for test_icount_repeat.py. Every case loads at 0x20000000 with no
 * ROM; SRAM outside the image survives a chip reset.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
.syntax unified
.cpu cortex-m33
.thumb
.word 0x20040000
.rept 14
.word start + 1
.endr
.word tick + 1
.equ MIX, 0x20001000        /* +0 mixed word, +4 armed, +8 core 1 up, +12 order */

.macro put address, value
ldr r0, =\address
ldr r1, =\value
str r1, [r0]
.endm

.macro watchdog microseconds
put 0x40108034, 12          /* TICKS.WATCHDOG: 12 clk_ref cycles, then enable */
put 0x40108030, 1
put 0x400d8004, \microseconds
put 0x400da000, 0x40000000  /* WATCHDOG.CTRL.ENABLE */
.endm

/* Both cores hash the order of their unlocked updates into one word. */
.macro mix
ldr r2, [r6]
muls r2, r4, r2
adds r2, r2, r7
adds r2, #1
str r2, [r6]
.endm

start:
ldr r0, =0xd0000000
ldr r7, [r0]                /* SIO CPUID */
ldr r6, =MIX
movs r4, #33

.if CASE == 1               /* Mix a fixed number of times, then sleep. */
ldr r3, =60000000
1: mix
subs r3, #1
bne 1b
movs r2, #1
adds r3, r6, #4
strb r2, [r3, r7]
sleep: wfi
b sleep

.elseif CASE == 2 || CASE == 3  /* Watchdog chip reset; busy or asleep. */
ldr r0, [r6, #4]
cbnz r0, second
cbnz r7, core1
1: ldr r0, [r6, #8]
cmp r0, #0
beq 1b
movs r0, #1
str r0, [r6, #4]
put 0x40018008, 0x01ffffff  /* PSM.WDSEL: every stage */
put 0x40100030, 0x5afe1000  /* POWMAN.WDSEL: RESET_PSM, so the whole chip */
watchdog 20000
b wait
core1:
movs r0, #1
str r0, [r6, #8]
wait:
.if CASE == 2
mix
.else
wfi
.endif
b wait
second:                     /* One hex digit per core, in start order. */
ldr r0, [r6, #12]
lsls r0, r0, #4
adds r0, r0, r7
adds r0, #1
str r0, [r6, #12]
sleep: wfi
b sleep

.elseif CASE == 4           /* Core 0 sleeps between 20 SysTick interrupts. */
cbnz r7, sleep
put 0xe000ed08, 0x20000000
put 0xe000e014, 11999
put 0xe000e018, 0
put 0xe000e010, 7
1: wfi
ldr r0, [r6, #4]            /* Count returns from WFI. */
adds r0, #1
str r0, [r6, #4]
b 1b
sleep: wfi
b sleep

.elseif CASE == 5           /* Core 1 sleeps; core 0 reaches a breakpoint. */
cbnz r7, sleep
watchdog 20000
ldr r3, =500000
1: subs r3, #1
bne 1b
.global stop
stop: nop
1: b 1b
sleep: wfi
b sleep
.endif

tick:
ldr r0, =MIX
ldr r1, [r0]
adds r1, #1
str r1, [r0]
bx lr
.ltorg
