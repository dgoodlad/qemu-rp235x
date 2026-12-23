/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * RAM guest for rp2350-pio-coalesce-test.py; built by that test.
 *
 * Core 0 starts the 150 MHz PLL, powers core 1 off, and runs PIO0 SM0 as a
 * 32-cycle-low, 32-cycle-high square wave, so most fabric cycles are silent.
 * SM1 waits for GPIO 5 to rise and fall, pulls a TX word, pushes its
 * inverse and raises IRQ flag 0, which PIO0_IRQ_0 delivers. Each of eight
 * rounds arms SysTick with its interrupt enabled and waits; the handlers log
 * what they read. After each wake the loop flips GPIO 5 through its input
 * override, feeds the TX FIFO, reads FIFO levels and SM0 registers, and
 * restarts SM0 on odd rounds, all while a span may be open.
 */
.syntax unified
.cpu cortex-m33
.thumb
.section .vectors, "a"
.word 0x20080000, Reset_Handler
.rept 13
.word halt
.endr
.word handler       /* SysTick */
.rept 15
.word halt
.endr
.word handler       /* IRQ 15, PIO0_IRQ_0 */
.text
.thumb_func
handler:
    ldr r0, =0x2001fff8
    ldr r1, [r0]
    mrs r2, ipsr
    str r2, [r1], #4
    ldr r3, =0x50200000
    ldr r2, [r3, #0x30]      /* IRQ */
    str r2, [r1], #4
    ldr r2, [r3, #0x0c]      /* FLEVEL */
    str r2, [r1], #4
    ldr r2, [r3, #0xd4]      /* SM0_ADDR */
    str r2, [r1], #4
    ldr r2, =0xe000e018
    ldr r2, [r2]             /* SysTick CVR */
    str r2, [r1], #4
    str r1, [r0]
    mrs r2, ipsr
    cmp r2, #31
    bne 1f
    movs r2, #1
    str r2, [r3, #0x30]      /* clear IRQ flag 0 */
1:  dsb
    bx lr

.thumb_func
.global Reset_Handler
Reset_Handler:
    cpsid i
    ldr r0, =0xd0000000
    ldr r0, [r0]
    cmp r0, #0
    bne halt
    ldr r0, =0xe000ed08      /* VTOR */
    ldr r1, =0x20000000
    str r1, [r0]
    ldr r0, =0x40018004      /* PSM: force core 1 off */
    mov r1, #0x1000000
    str r1, [r0]
    dsb
    isb
    ldr r0, =0x40048000      /* XOSC */
    movs r1, #47
    str r1, [r0, #12]
    ldr r1, =0xfabaa0
    str r1, [r0]
    ldr r0, =0x40023000      /* release IO, pads, PIO0, PLL_SYS */
    ldr r1, =0x4a40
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
    ldr r2, =700000
1:  subs r2, #1
    bne 1b
    ldr r2, [r0]
    tst r2, #0x80000000
    beq halt
    ldr r0, =0x4001003c      /* clk_sys from the PLL */
    movs r1, #1
    str r1, [r0]
    ldr r0, =0x400280b4
    movs r1, #6
    str r1, [r0]
    ldr r0, =0x4003805c
    movs r1, #0
    str r1, [r0]
    ldr r0, =0x40038018      /* GPIO 5 pad: input enabled, not isolated */
    movs r1, #0x40
    str r1, [r0]
    ldr r9, =0x4002802c      /* GPIO 5 CTRL: PIO0, input forced low */
    ldr r1, =0x20006
    str r1, [r9]
    ldr r0, =0x2001fff8
    ldr r1, =0x20018000
    str r1, [r0]
    ldr r5, =0x50200000
    ldr r6, =0xe000e010
    ldr r7, =0x20010000
    /* SM0: set pins 0 [31]; set pins 1 [31] at 0..1. */
    ldr r0, =0x040002c0
    str r0, [r5, #0xdc]
    movw r0, #0xe081
    str r0, [r5, #0xd8]
    movw r0, #0xff00
    str r0, [r5, #0x48]
    movw r0, #0xff01
    str r0, [r5, #0x4c]
    movs r0, #0x1000
    str r0, [r5, #0xcc]
    /*
     * SM1 at 8..13: wait 1 pin 0; wait 0 pin 0; pull block;
     * mov isr, ~osr; push block; irq set 0. IN base is GPIO 5.
     */
    movw r0, #0x20a0
    str r0, [r5, #0x68]
    movw r0, #0x2020
    str r0, [r5, #0x6c]
    movw r0, #0x80a0
    str r0, [r5, #0x70]
    movw r0, #0xa0cf
    str r0, [r5, #0x74]
    movw r0, #0x8020
    str r0, [r5, #0x78]
    movw r0, #0xc000
    str r0, [r5, #0x7c]
    ldr r0, =0x28000
    str r0, [r5, #0xf4]
    ldr r0, =0xd400
    str r0, [r5, #0xe4]
    movs r0, #8
    str r0, [r5, #0xf0]
    mov r0, #0x100           /* IRQ0_INTE: SM IRQ flag 0 */
    str r0, [r5, #0x170]
    ldr r0, =0xe000e100      /* NVIC: enable PIO0_IRQ_0 */
    mov r1, #0x8000
    str r1, [r0]
    movs r0, #3
    str r0, [r5]
    cpsie i
    movs r4, #8
again:
    /* Different phases relative to the PIO tick and SysTick. */
    add r0, r4, #508
    str r0, [r6, #4]
    movs r0, #0
    str r0, [r6, #8]
    movs r0, #7
    str r0, [r6]
    dsb
    /*
     * Exception return sets the event register, and QEMU lets a set event
     * register end WFI at once; SEV and WFE clear it so WFI really waits.
     */
    sev
    wfe
    wfi
    movs r0, #4
    str r0, [r6]
    /* Flip GPIO 5 through its input override: forced low or high. */
    ldr r0, [r9]
    eor r0, r0, #0x10000
    str r0, [r9]
    str r4, [r5, #0x14]      /* TXF1 */
    ldr r0, [r5, #0x0c]      /* FLEVEL */
    str r0, [r7], #4
    ldr r0, [r5, #0xd4]      /* SM0_ADDR */
    str r0, [r7], #4
    ldr r0, [r5, #0x04]      /* FSTAT */
    str r0, [r7], #4
    tst r4, #1
    beq 2f
    movs r0, #0x13           /* restart SM0, both SMs stay enabled */
    str r0, [r5]
2:  ldr r0, [r5, #0x24]      /* RXF1 */
    str r0, [r7], #4
    ldr r0, [r5, #0x16c]     /* INTR */
    str r0, [r7], #4
    subs r4, #1
    bne again
    cpsid i
    ldr r0, [r5, #0x08]      /* FDEBUG */
    str r0, [r7], #4
    ldr r0, [r5]
    str r0, [r7], #4
    ldr r0, =0x40022000      /* hold PIO0 in reset so the fabric stops */
    mov r1, #0x800
    str r1, [r0]
    /*
     * Disable and unpend both interrupts: a pending one would turn the
     * final WFI into a busy loop and the clock would never settle.
     */
    ldr r0, =0xe000e180      /* NVIC ICER */
    mov r1, #0x8000
    str r1, [r0]
    str r1, [r0, #0x100]     /* NVIC ICPR */
    ldr r0, =0xe000ed04      /* ICSR: PENDSTCLR */
    mov r1, #0x2000000
    str r1, [r0]
    dsb
    ldr r0, =0x2350cafe
    ldr r1, =0x2001fff0
    str r0, [r1]
.thumb_func
halt:
    sev
    wfe
    wfi
    b halt
