/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Release8 12.6.2.2/12.6.3.1-2: next reload differs from BUSY live count. */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define SYNC REG(0x20001200)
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

void record_fault(uint32_t *frame, uint32_t exception)
{
    volatile Result *r = result();
    r->faults++; r->exception = exception;
    r->cfsr = REG(0xe000ed28); r->sfsr = REG(0xe000ede4);
    r->bfar = r->cfsr & 0x8000 ? REG(0xe000ed38) : 0;
    fail();
}

static uint32_t pattern(unsigned core, unsigned index)
{
    return 0x5d31a9c7u + core * 0x01020304 + index * 0x0305070b;
}

static void buffers(unsigned copied, unsigned source_done)
{
    unsigned core = CORE;
    uint32_t source = 0x20004000 + core * 0x400;
    for (unsigned k = 0; k < 20; k++) {
        if (REG(source + k * 4) != (0x3157a9c1u + core * 0x1020304 + k) ||
            REG(source + 0x1000 + k * 4) != pattern(core, k) ||
            REG(source + 0x2000 + k * 4) !=
                (k < copied ? pattern(core, k) : 0xa7a7a7a7) ||
            REG(source + 0x3000 + k * 4) !=
                (source_done && !k ? 0x3157a9c1u + core * 0x1020304 : 0xa7a7a7a7)) {
            fail();
        }
    }
    for (unsigned k = 0; k < 4; k++) {
        if (REG(source + k * 0x1000 - 4) != (0x61e4a79b ^ k) ||
            REG(source + k * 0x1000 + 80) != (0xd39a07c5 ^ k)) { fail(); }
    }
}

void main(void)
{
    unsigned core = CORE, sn = core * 8, tn = sn + 7;
    uint32_t sc = 0x50000000 + sn * 64, tc = 0x50000000 + tn * 64;
    uint32_t sb = 1u << sn, tb = 1u << tn;
    uint32_t timer = 0x50000440 + core * 4;
    uint32_t source = 0x20004000 + core * 0x400;
    uint32_t sctrl = 0x007e0059 | tn << 13;
    uint32_t tctrl = 0x59 | (59 + core) << 17 | tn << 13;
    volatile Result *r = result();
    volatile uint32_t *diag = (volatile uint32_t *)(0x20002000 + core * 0x100);
    uint32_t control, ipsr;
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) { ((volatile uint32_t *)r)[k] = 0; }
    for (unsigned k = 0; k < 16; k++) { diag[k] = 0; }
    r->core = core; r->case_id = 76; r->guard0 = 0x13579bdf; r->guard1 = 0x2468ace0;
    REG(0xe000ed24) = 0xf0000;
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr" : "=r"(control), "=r"(ipsr));
    if (control || ipsr || REG(0xe000e100) || REG(0xe000e104) ||
        REG(0xe002e100) || REG(0xe002e104) ||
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
        __asm__ volatile("dmb" ::: "memory"); SYNC = 1;
        __asm__ volatile("dsb" ::: "memory");
    } else {
        while (!SYNC) { __asm__ volatile("yield"); }
        __asm__ volatile("dmb" ::: "memory");
    }
    for (unsigned k = 0; k < 20; k++) {
        REG(source + k * 4) = 0x3157a9c1u + core * 0x1020304 + k;
        REG(source + 0x1000 + k * 4) = pattern(core, k);
        REG(source + 0x2000 + k * 4) = 0xa7a7a7a7;
        REG(source + 0x3000 + k * 4) = 0xa7a7a7a7;
    }
    for (unsigned k = 0; k < 4; k++) {
        REG(source + k * 0x1000 - 4) = 0x61e4a79b ^ k;
        REG(source + k * 0x1000 + 80) = 0xd39a07c5 ^ k;
    }
    if (REG(timer) || REG(0x50000800 + tn * 64)) { fail(); }
    REG(tc) = source + 0x1000; REG(tc + 4) = source + 0x2000;
    REG(tc + 8) = 5;
    __asm__ volatile("dmb" ::: "memory"); REG(tc + 12) = tctrl;
    if (REG(tc + 12) != (tctrl | 0x04000000) || REG(tc + 8) != 5) { fail(); }
    r->value[0] = 1;
    for (unsigned alias = 0; alias < 4; alias++) {
        unsigned offset = alias == 0 ? 8 : alias == 1 ? 28 : alias == 2 ? 36 : 56;
        REG(tc + offset) = 7 + alias * 2;
        unsigned live = 5;
#if REFERENCE_MODE == 1
        live = 7 + alias * 2; /* Wrong: next reload changes current count. */
#elif REFERENCE_MODE < 0 || REFERENCE_MODE > 3
#error invalid REFERENCE_MODE
#endif
        diag[alias] = REG(tc + 8);
        if (diag[alias] != live || REG(0x50000804 + tn * 64) != 7 + alias * 2 ||
            REG(tc) != source + 0x1000 || REG(tc + 4) != source + 0x2000 ||
            REG(tc + 12) != (tctrl | 0x04000000)) { fail(); }
    }
    buffers(0, 0); r->value[0] = 2; r->value[1] = REG(tc + 8);
    r->value[2] = REG(0x50000804 + tn * 64);
    REG(sc) = source; REG(sc + 4) = source + 0x3000; REG(sc + 8) = 1;
    __asm__ volatile("dmb" ::: "memory"); REG(sc + 12) = sctrl;
    while (REG(sc + 12) & 0x04000000) { __asm__ volatile("yield"); }
    unsigned expected = 5;
#if REFERENCE_MODE == 2
    expected = 13; /* Wrong: chain reloads an already BUSY target. */
#endif
    r->value[3] = REG(tc + 8); diag[4] = REG(tc + 8); diag[5] = REG(0x50000804 + tn * 64);
    if (r->value[3] != expected || REG(tc + 12) != (tctrl | 0x04000000) ||
        REG(tc) != source + 0x1000 || REG(tc + 4) != source + 0x2000 ||
        REG(0x50000800 + tn * 64) || REG(timer) ||
        REG(sc + 8) || REG(sc + 12) != sctrl ||
        (REG(0x50000400) & (sb | tb)) != sb) { fail(); }
    buffers(0, 1); r->value[0] = 3;
    REG(0x50000400) = sb;
    REG(timer) = 0x00010001;
    while (REG(tc + 12) & 0x04000000) { __asm__ volatile("yield"); }
    __asm__ volatile("dmb" ::: "memory");
    if (REG(tc + 8) || REG(tc) != source + 0x1014 ||
        REG(tc + 4) != source + 0x2014 || REG(tc + 12) != tctrl ||
        (REG(0x50000400) & (sb | tb)) != tb) { fail(); }
    buffers(5, 1); diag[6] = REG(tc); diag[7] = REG(tc + 4);
    r->value[0] = 4; REG(0x50000400) = tb;
    REG(0x50000450) = tb; /* Fresh trigger now consumes the unchanged reload13. */
    while (REG(tc + 12) & 0x04000000) { __asm__ volatile("yield"); }
    __asm__ volatile("dmb" ::: "memory");
    unsigned total = 18;
#if REFERENCE_MODE == 3
    total = 10; /* Wrong: next sequence still uses the original reload5. */
#endif
    if (REG(tc + 8) || REG(tc) != source + 0x1000 + total * 4 ||
        REG(tc + 4) != source + 0x2000 + total * 4 || REG(tc + 12) != tctrl ||
        (REG(0x50000400) & (sb | tb)) != tb ||
        REG(0x50000480 + sn * 4) != 7 || REG(0x50000480 + tn * 4) != 7) { fail(); }
    buffers(total, 1);
    r->value[0] = 5; r->value[4] = REG(tc); r->value[5] = REG(tc + 4);
    r->value[6] = REG(tc + 12); r->value[7] = REG(source + 0x2044);
    diag[8] = REG(tc); diag[9] = REG(tc + 4);
    diag[10] = REG(sc); diag[11] = REG(sc + 4);
    diag[12] = REG(sc + 12); diag[13] = REG(0x50000804 + tn * 64);
    REG(sc + 16) = (sctrl & ~0x1e001u) | sn << 13;
    REG(tc + 16) = tctrl & ~1u; REG(timer) = 0; REG(0x50000400) = tb;
    diag[14] = REG(timer); diag[15] = REG(0x50000400) & (sb | tb);
    r->cfsr = REG(0xe000ed28); r->sfsr = REG(0xe000ede4);
    if (diag[14] || diag[15] || r->cfsr || r->sfsr) { fail(); }
    r->done = 0x434f4d50;
    __asm__ volatile("dmb; sev\n.global completed_thread_stop\n"
                     "completed_thread_stop: 1: wfe\nb.w 1b" ::: "memory");
    __builtin_unreachable();
}
