/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * RAM guest for rp2350-time-paths-test.py; built by that test.
 *
 * Core 0 runs clk_sys from the 150 MHz PLL, counts SysTick down from
 * 0xffffff as a phase reference and starts free-running PIO0 programs.
 * Each round arms TIMER0 alarm 0 a pseudo-random number of microseconds
 * ahead, does WORK loop iterations and waits for the alarm, asleep in WFE
 * or spinning. After each wake it logs four words at 0x20010000: TIMERAWL,
 * SysTick CVR, the wait loop's pass count mixed with a checksum, and PIO
 * state. Rounds repeat until the host stops the machine.
 *
 * Knobs, set with -D by the test:
 *   MODE     0 waits in WFE, 1 spins
 *   PIO      CTRL enable bits: 1 is SM0, a pin change every 32 PIO cycles
 *            on GPIO 22; 2 is SM1, a countdown with no outside effect;
 *            4 is SM2, fed by DMA channel 0 with countdown lengths and
 *            drained by channel 1, whose progress core 0 logs at each wake
 *   DIV      SM0's CLKDIV
 *   DELAY    delay cycles after each of SM0's pin changes, 31 by default
 *   CORE1    0 powers core 1 off through the PSM, 1 leaves it in WFI
 *   WORK     loop iterations after arming the alarm
 *   TOUCH    while spinning: 1 reads TIMERAWL, 2 folds SM0_ADDR, SM1_ADDR
 *            and DBG_PADOUT into the checksum, every pass
 *   PIOW     1 restarts SM0 on odd rounds and SM1's divider on even ones
 *   BASE_US, SPREAD_US  alarm distance: BASE_US + random % SPREAD_US
 *   NUDGE    1 runs one more instruction between the wake and the log
 *   T0_START TIMER0's count when the rounds begin
 */
#ifndef DELAY
#define DELAY 31
#endif
.syntax unified
.cpu cortex-m33
.thumb
.section .vectors, "a"
.word 0x20080000, Reset_Handler
.rept 14
.word fault
.endr
.word alarm         /* IRQ 0, TIMER0_IRQ_0 */
.text
.thumb_func
alarm:
    ldr r0, =0x400b0000
    movs r1, #1
    str r1, [r0, #0x3c]      /* INTR: clear alarm 0 */
    ldr r0, =0x2001ffe0
    str r1, [r0]             /* fired */
    bx lr

.thumb_func
fault:
    ldr r0, =0x2001fff0
    ldr r1, =0xdead0002
    str r1, [r0]
1:  b 1b

.thumb_func
.global Reset_Handler
Reset_Handler:
    cpsid i
    ldr r0, =0xd0000000      /* SIO CPUID */
    ldr r0, [r0]
    cbz r0, 2f
1:  wfi                      /* core 1: never interrupted, so WFI waits */
    b 1b
2:  ldr r0, =0xe000ed08      /* VTOR */
    ldr r1, =0x20000000
    str r1, [r0]
#if !CORE1
    ldr r0, =0x40018004      /* PSM: force core 1 off */
    mov r1, #0x1000000
    str r1, [r0]
    dsb
    isb
#endif
    ldr r0, =0x40048000      /* XOSC */
    movs r1, #47
    str r1, [r0, #12]
    ldr r1, =0xfabaa0
    str r1, [r0]
    ldr r0, =0x40023000      /* release IO, pads, PIO0, PLL_SYS, TIMER0 */
    ldr r1, =0x804a44
    str r1, [r0]
    ldr r0, =0x40050000      /* PLL_SYS 12 MHz * 125 / (5 * 2) */
    movs r1, #1
    str r1, [r0]
    movs r1, #125
    str r1, [r0, #8]
    movs r1, #12
    str r1, [r0, #4]
    ldr r1, =0x52000
    str r1, [r0, #12]
    movs r1, #4
    str r1, [r0, #4]
1:  ldr r2, [r0]             /* wait for LOCK */
    tst r2, #0x80000000
    beq 1b
    ldr r0, =0x40010030
    movs r1, #2
    str r1, [r0]             /* clk_ref from the crystal */
    movs r1, #1
    str r1, [r0, #12]        /* clk_sys from the PLL */
    ldr r0, =0x40108018      /* TIMER0 tick: 12 clk_ref cycles, 1 us */
    movs r1, #12
    str r1, [r0, #4]
    movs r1, #1
    str r1, [r0]
    ldr r11, =0xe000e010     /* SysTick: free-running at clk_sys */
    ldr r0, =0xffffff
    str r0, [r11, #4]
    movs r0, #0
    str r0, [r11, #8]
    movs r0, #5
    str r0, [r11]
    ldr r5, =0x50200000
#if PIO & 1
    ldr r0, =0x400280b4      /* GPIO 22 to PIO0 */
    movs r1, #6
    str r1, [r0]
    ldr r0, =0x4003805c
    movs r1, #0
    str r1, [r0]
    /* SM0 at 0..1: set pins, 0 [31]; set pins, 1 [31]. */
    ldr r0, =0x040002c0
    str r0, [r5, #0xdc]
    movw r0, #0xe081         /* set pindirs, 1 */
    str r0, [r5, #0xd8]
    movw r0, #(0xe000 | DELAY << 8)
    str r0, [r5, #0x48]
    movw r0, #(0xe001 | DELAY << 8)
    str r0, [r5, #0x4c]
    movs r0, #0x1000
    str r0, [r5, #0xcc]
    ldr r0, =DIV
    str r0, [r5, #0xc8]
#endif
#if PIO & 2
    /* SM1 at 8: jmp x-- 8 [5], wrapping to itself. */
    movw r0, #0x0548
    str r0, [r5, #0x68]
    movw r0, #0x8400
    str r0, [r5, #0xe4]
    movs r0, #8              /* jmp 8 */
    str r0, [r5, #0xf0]
#endif
#if PIO & 4
    /* SM2 at 16: pull; mov x, osr; jmp x-- 18 [2]; mov isr, osr; push;
     * irq set 0, wrapping. */
    ldr r1, =0x50200088
    movw r0, #0x80a0
    str r0, [r1], #4
    movw r0, #0xa027
    str r0, [r1], #4
    movw r0, #0x0252
    str r0, [r1], #4
    movw r0, #0xa0c7
    str r0, [r1], #4
    movw r0, #0x8020
    str r0, [r1], #4
    movw r0, #0xc000
    str r0, [r1], #4
    ldr r0, =0x15800
    str r0, [r5, #0xfc]
    movs r0, #16             /* jmp 16 */
    str r0, [r5, #0x108]
    ldr r1, =0x50000000      /* DMA */
    ldr r0, =lengths
    str r0, [r1]
    ldr r0, =0x50200018      /* TXF2 */
    str r0, [r1, #4]
    ldr r0, =0x0fffffff
    str r0, [r1, #8]
    str r0, [r1, #0x48]
    ldr r0, =0x50200028      /* RXF2 */
    str r0, [r1, #0x40]
    ldr r0, =0x2001e000
    str r0, [r1, #0x44]
    ldr r0, =0xc3849         /* words to a 256-byte ring, DREQ 6 */
    str r0, [r1, #0x4c]
    ldr r0, =0x40619         /* words from a 64-byte ring, DREQ 2 */
    str r0, [r1, #0xc]
#endif
    movs r0, #PIO
    str r0, [r5]
    ldr r6, =0x400b0000      /* TIMER0 */
    movw r0, #(T0_START & 0xffff)
    movt r0, #(T0_START >> 16)
    str r0, [r6, #4]         /* TIMELW, then TIMEHW loads the count */
    movs r0, #0
    str r0, [r6]
    ldr r7, =0x20010000      /* log */
    ldr r8, =2463534242      /* xorshift32 state */
    movs r4, #0              /* round */
    mov r9, #0               /* checksum */
    ldr r10, =0x2001ffe0     /* fired */
    movs r0, #1
    str r0, [r6, #0x40]      /* INTE: alarm 0 */
    ldr r1, =0xe000e100      /* NVIC: enable TIMER0_IRQ_0 */
    str r0, [r1]
    cpsie i
round:
    eor r8, r8, r8, lsl #13
    eor r8, r8, r8, lsr #17
    eor r8, r8, r8, lsl #5
    movs r0, #0
    str r0, [r10]
    ldr r2, =SPREAD_US
    udiv r1, r8, r2
    mls r1, r1, r2, r8
    ldr r2, =BASE_US
    add r1, r2
    ldr r0, [r6, #0x28]      /* TIMERAWL */
    add r0, r1
    str r0, [r6, #0x10]      /* ALARM0 */
    ldr r0, =WORK
    cbz r0, 2f
1:  eor r1, r0, r8
    add r9, r1
    subs r0, #1
    bne 1b
2:  movs r3, #0
3:  ldr r0, [r10]
    cbnz r0, 4f
#if MODE == 0
    /*
     * Exception return sets the event register, so the WFE after a wake
     * returns at once and the next one sleeps. The pass count logs that.
     */
    wfe
#elif TOUCH == 1
    ldr r0, [r6, #0x28]
    add r9, r0
#elif TOUCH == 2
    ldr r0, [r5, #0xd4]      /* SM0_ADDR */
    ldr r1, [r5, #0xec]      /* SM1_ADDR */
    ldr r2, [r5, #0x3c]      /* DBG_PADOUT */
    rsb r9, r9, r9, lsl #5
    add r9, r0
    add r9, r9, r1, lsl #5
    add r9, r9, r2, lsr #22
#endif
    adds r3, #1
    b 3b
4:
#if NUDGE
    nop
#endif
#if PIOW
    tst r4, #1
    ite ne
    movne r0, #(PIO | 0x10)  /* restart SM0 */
    moveq r0, #(PIO | 0x200) /* restart SM1's clock divider */
    str r0, [r5]
#endif
#if PIO & 4
    ldr r1, =0x50000000
    ldr r0, [r1, #8]         /* channel 0 count, then read address */
    rsb r9, r9, r9, lsl #5
    add r9, r0
    ldr r0, [r1]
    rsb r9, r9, r9, lsl #5
    add r9, r0
    ldr r0, [r1, #0x48]      /* channel 1 count */
    rsb r9, r9, r9, lsl #5
    add r9, r0
    ldr r0, [r5, #0xc]       /* FLEVEL */
    rsb r9, r9, r9, lsl #5
    add r9, r0
    ldr r0, [r5, #0x30]      /* IRQ, then clear flag 0 */
    add r9, r0
    movs r0, #1
    str r0, [r5, #0x30]
#endif
    ldr r0, =0x20018000
    cmp r7, r0
    bhs 5f
    ldr r0, [r6, #0x28]
    str r0, [r7], #4
    ldr r0, [r11, #8]        /* SysTick CVR */
    str r0, [r7], #4
    eor r0, r3, r9
    str r0, [r7], #4
    ldr r0, [r5, #0xd4]
    ldr r1, [r5, #0xec]
    orr r0, r0, r1, lsl #8
    ldr r1, [r5, #0x3c]
    orr r0, r0, r1, lsr #6   /* GPIO 22's level in bit 16 */
    str r0, [r7], #4
5:  adds r4, #1
    b round
#if PIO & 4
.ltorg
.balign 64
lengths:
    .word 3, 90, 17, 250, 0, 41, 133, 8, 77, 5, 199, 23, 1, 60, 310, 12
#endif
