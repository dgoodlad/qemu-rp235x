/* SPDX-License-Identifier: GPL-2.0-or-later */
.syntax unified
.cpu cortex-m33
.thumb
.text
.macro probe name, insn:vararg
.thumb_func
.global \name
\name:
    \insn
    bx lr
.endm
probe gpioc_lo, mrc p0, #0, r0, c0, c8
probe gpioc_hi, mrc p0, #0, r0, c0, c9
probe gpioc_pair, mrrc p0, #0, r0, r1, c8
probe gpioc_bad_op, mrc p0, #1, r0, c0, c8
probe gpioc_bad_form, mrc2 p0, #0, r0, c0, c8
probe gpioc_reserved, mrc p0, #0, r0, c0, c2
probe gpioc_write, mcr p0, #0, r0, c0, c8
probe gpioc_cdp, cdp p0, #0, c0, c0, c8, #0
probe gpioc_bad_pair, mrrc p0, #1, r0, r1, c8
/* DDI0553A.m C2.4.94/95: UNPREDICTABLE SP operands. Model rejects them. */
probe gpioc_sp, .inst.w 0xee10d018
probe gpioc_pair_sp0, .inst.w 0xec51d008
probe gpioc_pair_sp1, .inst.w 0xec5d0008
.thumb_func
.global gpioc_flags
gpioc_flags:
    mrc p0, #0, pc, c0, c8
    mrs r0, apsr
    and r0, r0, #0xf0000000
    bx lr

.macro ns_call name, target
.thumb_func
.global \name
\name:
    push {r4, lr}
    ldr r3, =\target
    bic r3, r3, #1
    blxns r3
    pop {r4, pc}
.endm
ns_call gpioc_ns_sample, ns_gpioc_sample
ns_call gpioc_ns_probe, ns_gpioc_probe

.section .ns_text, "ax"
.thumb_func
.global ns_gpioc_probe
ns_gpioc_probe:
    mrc p0, #0, r0, c0, c8
    bx lr
.thumb_func
ns_gpioc_sample:
    mrc p0, #0, r0, c0, c8
    mrc p0, #0, r1, c0, c9
    mrrc p0, #0, r2, r3, c8
    cmp r0, r2
    bne 1f
    cmp r1, r3
    bne 1f
    bx lr
1:  movs r0, #0
    movs r1, #0
    bx lr
