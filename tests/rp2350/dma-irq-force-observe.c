/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Separate diagnostic81: preserve first force-check observations before cleanup. */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define SYNC REG(0x20001200)
#define READY(c) REG(0x20001210 + (c) * 4)
#ifndef OBSERVATION_CONTROL
#define OBSERVATION_CONTROL 0
#endif

typedef struct Result {
    uint32_t done, core, case_id, guard0, value[8];
    uint32_t faults, exception, cfsr, sfsr, bfar, guard1;
} Result;

static volatile Result *result(void)
{
    return (volatile Result *)(0x20001000 + CORE * 0x100);
}

__attribute__((noreturn, noinline)) static void fail(void)
{
    result()->guard0 = 0;
    __asm__ volatile(".global unexpected_fault_stop\n"
                     "unexpected_fault_stop: 1: wfe\nb.w 1b"
                     ::: "memory");
    __builtin_unreachable();
}

void record_fault(uint32_t *frame, uint32_t exception)
{
    volatile Result *r = result();
    r->faults++; r->exception = exception;
    r->cfsr = REG(0xe000ed28); r->sfsr = REG(0xe000ede4);
    r->bfar = r->cfsr & 0x8000 ? REG(0xe000ed38) : 0;
    fail();
}

static void sequence(unsigned level, uint32_t source, uint32_t dest,
                     unsigned read, unsigned denied)
{
    unsigned n = CORE * 8 + level;
    uint32_t ch = 0x50000000 + n * 64, bit = 1u << n;
    uint32_t ctrl = (read ? 0x007e0049 : 0x007e0019) | n << 13;
    REG(ch + 16) = (ctrl & ~1u) | 0x60000000;
    REG(ch) = source; REG(ch + 4) = dest; REG(ch + 8) = 1;
    __asm__ volatile("dmb" ::: "memory"); REG(ch + 12) = ctrl;
    while (REG(ch + 12) & 0x04000000) { __asm__ volatile("yield"); }
    __asm__ volatile("dmb" ::: "memory");
    uint32_t errors = denied ? read ? 0xc0000000 : 0xa0000000 : 0;
    if (REG(ch + 12) != (ctrl | errors) ||
        (REG(0x50000400) & (255u << (CORE * 8))) != bit ||
        REG(0x50000480 + n * 4) != (level | 4)) { fail(); }
    if (!denied && (REG(ch + 8) || REG(ch) != source + (read ? 0 : 4) ||
        REG(ch + 4) != dest + (read ? 4 : 0))) { fail(); }
    /* Error BUSY0 precedes W1C/reprogramming; no exact error pointer/count. */
    REG(ch + 16) = (ctrl & ~1u) | 0x60000000;
    REG(0x50000400) = bit;
    if (REG(0x50000400) & (255u << (CORE * 8))) { fail(); }
    result()->value[denied ? read ? 2 : 3 : 1]++;
}

static void check_banks(unsigned bank, uint32_t expected)
{
    for (unsigned k = 0; k < 4; k++) {
        uint32_t irq = 0x50000400 + k * 16;
        uint32_t value = k == bank ? expected : 0;
        if (REG(irq + 4) || REG(irq + 8) != value || REG(irq + 12) != value) {
            fail();
        }
    }
}

/* Sequential samples, not an atomic snapshot. No peripheral writes here. */
__attribute__((noinline)) static void observe_banks(void)
{
    unsigned core = CORE, first = core * 8, victim = first + 4;
    uint32_t source = 0x20004000 + core * 0x400, dest = source + 0x1000;
    volatile uint32_t *o = (volatile uint32_t *)(0x20002000 + core * 0x200);
    volatile Result *r = result();
    o[1] = 1; o[2] = core; o[3] = r->value[0]; o[4] = r->value[4];
    o[5] = 0xffffffff;
    for (unsigned k = 0; k < 12; k++) {
        uint32_t addr = 0x50000404 + k / 3 * 16 + k % 3 * 4;
        uint32_t expected = k == 1 || k == 2 ? 1u << victim : 0;
#if OBSERVATION_CONTROL == 4
        if (k == 2) { expected = 0; } /* Host-only wrong status expectation. */
#endif
        uint32_t actual = REG(addr);
        o[16 + k] = expected; o[28 + k] = actual;
        if (actual != expected) {
            o[70] |= 1u << k;
            if (o[5] == 0xffffffff) {
                o[5] = k; o[6] = addr; o[7] = expected; o[8] = actual;
            }
        }
    }
    o[9] = REG(0x50000400); o[10] = 0;
    if (o[9]) {
        o[70] |= 1u << 12;
        if (o[5] == 0xffffffff) {
            o[5] = 12; o[6] = 0x50000400; o[7] = 0; o[8] = o[9];
        }
    }
    uint32_t control, ipsr, msp;
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr\nmrs %2, msp"
                     : "=r"(control), "=r"(ipsr), "=r"(msp));
    o[11] = control; o[12] = ipsr;
    o[13] = REG(0xe000ed28); o[14] = REG(0xe000ede4);
    o[15] = REG(0x40060044);
    uint32_t ch = 0x50000000 + first * 64;
    o[40] = first; o[41] = REG(ch + 12);
    o[42] = REG(0x50000480 + first * 4);
    o[43] = REG(ch); o[44] = REG(ch + 4); o[45] = REG(ch + 8);
    o[46] = REG(0x50000804 + first * 64); o[47] = REG(0x500004d0);
    for (unsigned k = 0; k < 4; k++) {
        o[48 + k] = REG(0x500004c0 + k * 4);
        o[52 + k] = REG(0x50000480 + (victim + k) * 4);
        o[56 + k] = REG(source - 4 + k * 4);
    }
    for (unsigned k = 0; k < 6; k++) { o[60 + k] = REG(dest - 4 + k * 4); }
    o[66] = msp; o[67] = 0x007e0018 | first << 13;
    o[68] = REG(0x20001ffc + core * 0x200);
    o[69] = REG(0x20002120 + core * 0x200);
    if (o[56] != 0x61e4a79b || o[57] != (15u << victim) || o[58] ||
        o[59] != 0xd39a07c5 || o[60] != 0x5f198c3d ||
        o[65] != 0x2a67b095 || o[68] != 0x13579bdf ||
        o[69] != 0x2468ace0) { o[70] |= 1u << 13; }
    for (unsigned k = 0; k < 4; k++) {
        if (o[61 + k] != 0x9381a7c5u + k) { o[70] |= 1u << 13; }
        if (o[48 + k] != k || o[52 + k] != (k | 4)) { o[70] |= 1u << 14; }
    }
    if (o[15] != 0xff || o[41] != o[67] || o[42] != 4 ||
        o[43] != source + 4 || o[44] != 0x50000408 || o[45] ||
        o[46] != 1 || o[47] != 0x3ff) { o[70] |= 1u << 14; }
    if (control || ipsr || o[13] || o[14]) { o[70] |= 1u << 15; }
    /* Commit last; a CPU fault during collection leaves no complete record. */
    __asm__ volatile("dmb" ::: "memory"); o[0] = 0x4f425331;
    __asm__ volatile("dsb" ::: "memory");
    r->value[5] = o[70]; r->value[6] = o[6]; r->value[7] = o[8];
    if (o[70]) { fail(); }
}

void main(void)
{
    unsigned core = CORE, first = core * 8, victim = first + 4;
    uint32_t source = 0x20004000 + core * 0x400;
    uint32_t dest = 0x20005000 + core * 0x400, mask = 15u << victim;
    volatile Result *r = result();
    uint32_t control, ipsr;
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) { ((volatile uint32_t *)r)[k] = 0; }
    r->core = core; r->case_id = 81; r->guard0 = 0x13579bdf; r->guard1 = 0x2468ace0;
    for (unsigned k = 0; k < 72; k++) { REG(0x20002000 + core * 0x200 + k * 4) = 0; }
    REG(0x20001ffc + core * 0x200) = 0x13579bdf;
    REG(0x20002120 + core * 0x200) = 0x2468ace0;
    REG(0xe000ed24) = 0xf0000;
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr" : "=r"(control), "=r"(ipsr));
    if (control || ipsr || REG(0xe000e100) || REG(0xe000e104) ||
        REG(0xe002e100) || REG(0xe002e104) ||
        (REG(0xe000e010) & 3) || (REG(0xe002e010) & 3) ||
        (REG(0xe000e380) & 0x3c00) ||
        REG(0xe000ed28) || REG(0xe000ede4)) { fail(); }
    if (!core) {
        if (!(REG(0x40020000) & 4) || REG(0x40060044) != 0xfc) { fail(); }
        REG(0x40023000) = 4;
        while (!(REG(0x40020008) & 4)) { __asm__ volatile("yield"); }
        if (REG(0x50000468) != 16 || REG(0x50000500)) { fail(); }
        for (unsigned k = 0; k < 8; k++) {
            if (REG(0x50000508 + k * 8) & 1) { fail(); }
        }
        REG(0x40060044) = 0xacce00ff;
        __asm__ volatile("dmb" ::: "memory"); SYNC = 1;
        __asm__ volatile("dsb" ::: "memory");
    } else {
        while (!SYNC || !READY(0)) { __asm__ volatile("yield"); }
        __asm__ volatile("dmb" ::: "memory");
    }
    check_banks(0, 0);
    for (unsigned k = 0; k < 4; k++) {
        REG(0x500004c0 + k * 4) = k;
        REG(0x50000480 + (first + k) * 4) = k;
        REG(0x50000480 + (victim + k) * 4) = k;
        REG(0x50000010 + (victim + k) * 64) = 0x00fe0008 | (victim + k) << 13;
    }
    REG(source) = mask; REG(source + 4) = 0;
    REG(source - 4) = 0x61e4a79b; REG(source + 8) = 0xd39a07c5;
    REG(dest - 4) = 0x5f198c3d; REG(dest + 16) = 0x2a67b095;
    for (unsigned k = 0; k < 4; k++) { REG(dest + k * 4) = 0x9381a7c5u + k; }
    r->value[4] = 1;
    /* Preserve79's first pair, including writer-error/raw acknowledgement order. */
    sequence(0, source, 0x50000408, 0, 0);
#if OBSERVATION_CONTROL == 1
    REG(0x50000404) = 1u << victim; /* Host-only unexpected INTE. */
#elif OBSERVATION_CONTROL == 2
    REG(0x50000408) = 0; /* Host-only missing force. */
#elif OBSERVATION_CONTROL == 3
    REG(0x50000418) = 1u << victim; /* Host-only nonselected bank force. */
#elif OBSERVATION_CONTROL == 5
    REG(0x50000408) = 1u << victim; /* Host-only benign same-value write. */
#elif OBSERVATION_CONTROL == 6
    REG(0x5000001c + victim * 64) = 0; /* Host-only extra raw request. */
#elif OBSERVATION_CONTROL == 7
    REG(source - 4) = 0; /* Host-only damaged source guard. */
#elif OBSERVATION_CONTROL == 8
    REG(0x500004c0) = 1; /* Host-only changed bank security. */
#elif OBSERVATION_CONTROL < 0 || OBSERVATION_CONTROL > 8
#error invalid OBSERVATION_CONTROL
#endif
    observe_banks();
    /* Only a matching observation permits ordinary force cleanup/peer release. */
    REG(0x50000408) = 0; check_banks(0, 0);
    r->value[0] = 1;
    for (unsigned k = 0; k < 4; k++) { REG(0x500004c0 + k * 4) = 3; }
    __asm__ volatile("dmb" ::: "memory"); READY(core) = 1;
    __asm__ volatile("dsb" ::: "memory");
    while (!READY(0) || !READY(1)) { __asm__ volatile("yield"); }
    if (!core) { REG(0x40060044) = 0xacce00fc; }
    REG(0xe000e280) = 0x3c00;
    r->cfsr = REG(0xe000ed28); r->sfsr = REG(0xe000ede4);
    if (r->value[7] || r->cfsr || r->sfsr ||
        (REG(0xe000e200) & 0x3c00)) { fail(); }
    r->done = 0x434f4d50;
    __asm__ volatile("dmb; sev\n.global completed_thread_stop\n"
                     "completed_thread_stop: 1: wfe\nb.w 1b" ::: "memory");
    __builtin_unreachable();
}
