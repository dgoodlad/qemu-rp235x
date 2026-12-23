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
probe probe_dcp, mrc p4, #0, r0, c0, c0, #1
probe probe_dcp5, mrc p5, #0, r0, c0, c0, #1
probe probe_dcp_add, cdp p4, #0, c0, c0, c1, #0
probe probe_dcp_write, mcr p4, #0, r0, c0, c0, #1
probe probe_dcp_unpack, mcrr p4, #1, r0, r1, c0
/* SP operands are deliberately unsupported, not silicon fault oracles. */
probe probe_dcp_sp, .inst.w 0xee10d430
probe probe_dcp_read_sp0, .inst.w 0xec51d408
probe probe_dcp_read_sp1, .inst.w 0xec5d0408
probe probe_dcp_write_sp0, .inst.w 0xec41d400
probe probe_dcp_write_sp1, .inst.w 0xec4d0400
probe probe_dcp_y_sp, .inst.w 0xec51d409
probe probe_dcp5_sp, .inst.w 0xee10d530
.thumb_func
.global probe_ns_dcp
probe_ns_dcp:
    push {r4, lr}
    ldr r4, =ns_dcp_control
    bic r4, r4, #1
    blxns r4
    pop {r4, pc}

.section .ns_text, "ax"
.thumb_func
ns_dcp_control:
    mrrc2 p4, #0, r2, r3, c8
    ldr r0, =0x7326a9e1
    ldr r1, =0x5e913c47
    mcrr p4, #0, r0, r1, c0
    mov r0, r2
    mov r1, r3
    bx lr
