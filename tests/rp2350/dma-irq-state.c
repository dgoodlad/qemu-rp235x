/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Release8 12.6.3.3,12.6.5,Tables1259/1272-1287: quiet/null/error IRQs. */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define SYNC REG(0x20001200)
#define READY(c) REG(0x20001240 + (c) * 4)
#ifndef REFERENCE_MODE
#define REFERENCE_MODE 0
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

static void check_irqs(unsigned bank, uint32_t selected)
{
    for (unsigned other = 0; other < 4; other++) {
        if (REG(0x5000040c + other * 16) != (other == bank ? selected : 0)) {
            fail();
        }
    }
}

void record_fault(uint32_t *frame, uint32_t exception)
{
    volatile Result *r = result();
    r->faults++; r->exception = exception;
    r->cfsr = REG(0xe000ed28); r->sfsr = REG(0xe000ede4);
    r->bfar = r->cfsr & 0x8000 ? REG(0xe000ed38) : 0;
    fail();
}

static void sequence(unsigned quiet, unsigned bad)
{
    unsigned core = CORE, n = core ? 15 : 0;
    uint32_t ch = 0x50000000 + n * 64, bit = 1u << n;
    uint32_t source = 0x20004000 + core * 0x100;
    uint32_t dest = 0x20005000 + core * 0x100;
    uint32_t value = 0x9b35e701 + core * 0x01020304;
    uint32_t ctrl = 0x007e0059 | n << 13 | quiet << 23;
    uint32_t expected_irq = bad || !quiet ? bit : 0;
#if REFERENCE_MODE == 1
    expected_irq = bit; /* Wrong: quiet suppresses no completion requests. */
#elif REFERENCE_MODE < 0 || REFERENCE_MODE > 3
#error invalid REFERENCE_MODE
#endif
    /* Previous sequence is quiescent before any buffer reuse/W1C. */
    REG(source - 4) = 0x61e4a79b; REG(source + 4) = 0xd39a07c5;
    REG(dest - 4) = 0x5f198c3d; REG(dest + 4) = 0x2a67b095;
    REG(source) = value; REG(dest) = 0x8316d9a7;
    REG(ch + 16) = (ctrl & ~1u) | 0x60000000u;
    REG(0x50000400) = bit;
    REG(ch) = bad ? 0x20082000 : source;
    REG(ch + 4) = dest; REG(ch + 8) = 1;
    __asm__ volatile("dmb" ::: "memory");
    REG(ch + 12) = ctrl;
    while (REG(ch + 12) & (1u << 26)) { __asm__ volatile("yield"); }
    __asm__ volatile("dmb" ::: "memory");
    if ((REG(ch + 12) & 0xe7ffffffu) != (ctrl | (bad ? 0xc0000000u : 0)) ||
        (REG(0x50000400) & bit) != expected_irq ||
        REG(source) != value || REG(dest) != (bad ? 0x8316d9a7 : value) ||
        REG(source - 4) != 0x61e4a79b || REG(source + 4) != 0xd39a07c5 ||
        REG(dest - 4) != 0x5f198c3d || REG(dest + 4) != 0x2a67b095 ||
        REG(0x50000480 + n * 4) != 4) { fail(); }
    if (!bad && (REG(ch + 8) || REG(ch) != source + 4 ||
                 REG(ch + 4) != dest + 4)) { fail(); }
    if (bad) { result()->value[3] = REG(ch + 12) & 0xe7ffffffu; }
    result()->value[0]++;
}

void main(void)
{
    unsigned core = CORE, n = core ? 15 : 0;
    uint32_t ch = 0x50000000 + n * 64, bit = 1u << n, control, ipsr;
    volatile Result *r = result();
    volatile uint32_t *t = (volatile uint32_t *)(0x20002000 + core * 0x100);
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) {
        ((volatile uint32_t *)r)[k] = 0;
    }
    for (unsigned k = 0; k < 16; k++) { t[k] = 0; }
    r->core = core; r->case_id = 73;
    r->guard0 = 0x13579bdf; r->guard1 = 0x2468ace0;
    REG(0xe000ed24) = 0xf0000;
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr"
                     : "=r"(control), "=r"(ipsr));
    if (control || ipsr || REG(0xe000e100) || REG(0xe000e104) ||
        REG(0xe002e100) || REG(0xe002e104) ||
        (REG(0xe000e380) & 0x3c00) ||
        (REG(0xe000e010) & 3) || (REG(0xe002e010) & 3) ||
        REG(0xe000ed28) || REG(0xe000ede4)) { fail(); }
    if (!core) {
        if (!(REG(0x40020000) & 4)) { fail(); }
        REG(0x40023000) = 4;
        while (!(REG(0x40020008) & 4)) { __asm__ volatile("yield"); }
        if (REG(0x50000468) != 16 || REG(0x50000500)) { fail(); }
        for (unsigned k = 0; k < 8; k++) {
            if (REG(0x50000508 + k * 8) & 1) { fail(); }
        }
        for (unsigned k = 0; k < 4; k++) {
            if (REG(0x50000404 + k * 16) || REG(0x50000408 + k * 16) ||
                REG(0x5000040c + k * 16)) { fail(); }
        }
        __asm__ volatile("dmb" ::: "memory"); SYNC = 1;
        __asm__ volatile("dsb" ::: "memory");
    } else {
        /* All four bank registers have one owner at a time. */
        while (!SYNC || !READY(0)) { __asm__ volatile("yield"); }
        __asm__ volatile("dmb" ::: "memory");
    }
    REG(0x50000480 + n * 4) = 0;
    sequence(1, 0); /* Quiet successful transfer: no raw completion request. */
    for (unsigned bank = 0; bank < 4; bank++) {
        uint32_t irq = 0x50000400 + bank * 16;
        REG(ch + 28) = 0; /* AL1_TRANS_COUNT_TRIG null; must not restart. */
        t[bank * 4] = REG(0x50000400) & bit;
        unsigned expected = bit;
#if REFERENCE_MODE == 2
        expected = 0; /* Wrong: null trigger never raises quiet IRQ. */
#endif
        if (t[bank * 4] != expected || REG(ch + 8) ||
            REG(ch) != 0x20004004 + core * 0x100 ||
            REG(ch + 4) != 0x20005004 + core * 0x100 ||
            (REG(ch + 12) & 0x04000000)) { fail(); }
        r->value[2] = t[bank * 4];
        REG(irq + 4) = bit;
        check_irqs(bank, bit);
        REG(irq + 4) = 0;
        t[bank * 4 + 1] = REG(irq + 12);
        if (t[bank * 4 + 1] || (REG(0x50000400) & bit) != bit) { fail(); }
        check_irqs(bank, 0);
        REG(irq + 8) = bit;
        check_irqs(bank, bit);
        REG(irq + 12) = bit; /* W1C raw, not the independent forced latch. */
        t[bank * 4 + 2] = REG(irq + 12);
        expected = bit;
#if REFERENCE_MODE == 3
        expected = 0; /* Wrong: acknowledging INTS clears INTF too. */
#endif
        if (REG(0x50000400) & bit || REG(irq + 8) != bit ||
            t[bank * 4 + 2] != expected) { fail(); }
        check_irqs(bank, bit);
        REG(irq + 8) = 0;
        t[bank * 4 + 3] = REG(irq + 12);
        if (t[bank * 4 + 3]) { fail(); }
        for (unsigned other = 0; other < 4; other++) {
            if (REG(0x50000404 + other * 16) ||
                REG(0x50000408 + other * 16) ||
                REG(0x5000040c + other * 16)) { fail(); }
        }
        if (REG(0x20005000 + core * 0x100) !=
            0x9b35e701 + core * 0x01020304) { fail(); }
        r->value[0]++; r->value[1]++;
    }
    sequence(1, 1); /* Bus error raises raw IRQ even when IRQ_QUIET is set. */
    sequence(0, 0); /* Error W1C/rearm, ordinary completion raises raw IRQ. */
    if ((REG(0x50000400) & bit) != bit) { fail(); }
    REG(0x50000010 + n * 64) = 0x007e0058 | n << 13;
    REG(0x50000400) = bit;
    r->value[4] = REG(0x50000400) & bit;
    r->value[6] = REG(0x50000480 + n * 4);
    r->value[7] = REG(0x20005000 + core * 0x100);
    __asm__ volatile("dmb" ::: "memory"); READY(core) = 1;
    __asm__ volatile("dsb" ::: "memory");
    while (!READY(core ^ 1)) { __asm__ volatile("yield"); }
    __asm__ volatile("dmb" ::: "memory");
    /* Both bank owners finished: all DMA IRQ lines low before NVIC cleanup. */
    REG(0xe000e280) = 0x3c00;
    __asm__ volatile("dsb; isb" ::: "memory");
    r->value[5] = REG(0xe000e200) & 0x3c00;
    r->cfsr = REG(0xe000ed28); r->sfsr = REG(0xe000ede4);
    if (r->value[4] || r->value[5] || r->cfsr || r->sfsr) { fail(); }
    r->done = 0x434f4d50;
    __asm__ volatile("dmb; sev\n.global completed_thread_stop\n"
                     "completed_thread_stop: 1: wfe\nb.w 1b" ::: "memory");
    __builtin_unreachable();
}
