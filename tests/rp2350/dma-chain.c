/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Release8 12.6.3.2/12.6.6.1: ordered chain admission and count reload. */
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

static uint32_t pattern(unsigned which, unsigned index, unsigned phase, unsigned core)
{
    return which ? 0x95a713e1u + phase * 0x12345 + core * 0x01020304 +
                   index * 0x0507090b :
                   0x3157a9c1u + phase * 0x100000 + core * 0x01020304 +
                   index * 0x10203;
}

static void phase(unsigned sl, unsigned tl, unsigned disabled)
{
    unsigned core = CORE, base = core * 8, sn = base + sl, tn = base + 4 + tl;
    uint32_t sc = 0x50000000 + sn * 64, tc = 0x50000000 + tn * 64;
    uint32_t sb = 1u << sn, tb = 1u << tn, own = 0xffu << base;
    uint32_t source = 0x20004000 + core * 0x400;
    uint32_t dest = 0x20005000 + core * 0x400;
    uint32_t tsrc = 0x20006000 + core * 0x400;
    uint32_t tdest = 0x20007000 + core * 0x400;
    uint32_t sctrl = 0x007e0459 | tn << 13;
    uint32_t tctrl = 0x007e0059 | tn << 13;
    uint32_t saved[8][5];
    volatile Result *r = result();
    volatile uint32_t *diag = (volatile uint32_t *)(0x20002000 + core * 0x100);
    unsigned p = r->value[0];
    for (unsigned n = 0; n < 8; n++) {
        for (unsigned k = 0; k < 4; k++) {
            saved[n][k] = REG(0x50000000 + (base + n) * 64 + k * 4);
        }
        saved[n][4] = REG(0x50000480 + (base + n) * 4);
        if (saved[n][3] & 0x04000000) { fail(); }
    }
    for (unsigned k = 0; k < 16; k++) {
        REG(source + k * 4) = pattern(0, k, p, core);
        REG(tsrc + k * 4) = pattern(1, k, p, core);
        REG(dest + k * 4) = 0xa7a7a7a7; REG(tdest + k * 4) = 0xa7a7a7a7;
    }
    for (unsigned k = 0; k < 4; k++) {
        uint32_t addr = source + k * 0x1000;
        REG(addr - 4) = 0x61e4a79b ^ k;
        REG(addr + 64) = 0xd39a07c5 ^ k;
    }
    REG(sc + 16) = sctrl & ~1u; REG(tc + 16) = tctrl & ~1u;
    REG(sc) = source + 12; REG(sc + 4) = dest; REG(sc + 8) = 6;
    REG(tc) = tsrc; REG(tc + 4) = tdest; REG(tc + 8) = 3;
    if (!disabled) { REG(tc + 16) = tctrl; }
    diag[0] = p; diag[1] = sl; diag[2] = tl; diag[3] = disabled;
    diag[4] = sn; diag[5] = tn; diag[6] = 0;
    REG(sc + 16) = sctrl;
    unsigned copied = 0;
    for (unsigned rep = 0; rep < 2; rep++) {
        if (disabled && rep) { REG(tc + 16) = tctrl; }
        unsigned permitted = tl <= sl && (!disabled || rep);
        unsigned expected = permitted;
#if REFERENCE_MODE == 1
        if (!disabled) { expected = 1; } /* Wrong: upward chains are admitted. */
#elif REFERENCE_MODE == 2
        if (!disabled) { expected = (sl & tl) == tl; } /* Wrong: partial order. */
#elif REFERENCE_MODE == 4
        if (disabled) { expected = 1; } /* Wrong: EN does not gate a chain. */
#elif REFERENCE_MODE < 0 || REFERENCE_MODE > 4
#error invalid REFERENCE_MODE
#endif
        if (REG(0x50000400) & own) { fail(); }
        __asm__ volatile("dmb" ::: "memory");
        REG(0x50000450) = sb; /* Only the source receives a CPU trigger. */
        while (REG(sc + 12) & 0x04000000) { __asm__ volatile("yield"); }
        /* Waiting uses the production program, never the wrong reference. */
        if (permitted) {
            while (!(REG(0x50000400) & tb)) { __asm__ volatile("yield"); }
            while (REG(tc + 12) & 0x04000000) { __asm__ volatile("yield"); }
        }
        __asm__ volatile("dmb" ::: "memory");
        unsigned next_copied = copied + expected * 3;
#if REFERENCE_MODE == 3
        if (rep && expected && !disabled) { next_copied = copied; }
#endif
        if (REG(sc) != source + (rep ? 12 : 4) ||
            REG(sc + 4) != dest + (rep + 1) * 24 || REG(sc + 8) ||
            REG(sc + 12) != sctrl || REG(0x50000804 + sn * 64) != 6 ||
            REG(tc) != tsrc + next_copied * 4 ||
            REG(tc + 4) != tdest + next_copied * 4 || REG(tc + 8) ||
            REG(tc + 12) != (disabled && !rep ? tctrl & ~1u : tctrl) ||
            REG(0x50000804 + tn * 64) != 3 ||
            REG(0x50000480 + sn * 4) != (4 | sl) ||
            REG(0x50000480 + tn * 4) != (4 | tl) ||
            (REG(0x50000400) & own) != (sb | (expected ? tb : 0))) { fail(); }
        for (unsigned k = 0; k < 16; k++) {
            unsigned index = (k + 3) % 4;
            uint32_t a = k < (rep + 1) * 6 ? pattern(0, index, p, core) : 0xa7a7a7a7;
            uint32_t b = k < next_copied ? pattern(1, k, p, core) : 0xa7a7a7a7;
            if (REG(source + k * 4) != pattern(0, k, p, core) ||
                REG(tsrc + k * 4) != pattern(1, k, p, core) ||
                REG(dest + k * 4) != a || REG(tdest + k * 4) != b) { fail(); }
        }
        for (unsigned k = 0; k < 4; k++) {
            uint32_t addr = source + k * 0x1000;
            if (REG(addr - 4) != (0x61e4a79b ^ k) ||
                REG(addr + 64) != (0xd39a07c5 ^ k)) { fail(); }
        }
        for (unsigned n = 0; n < 8; n++) {
            if (base + n == sn || base + n == tn) { continue; }
            for (unsigned k = 0; k < 4; k++) {
                if (REG(0x50000000 + (base + n) * 64 + k * 4) != saved[n][k]) {
                    fail();
                }
            }
            if (REG(0x50000480 + (base + n) * 4) != saved[n][4]) { fail(); }
        }
        copied = next_copied;
        r->value[1]++; r->value[2] += expected;
        r->value[3] += !expected; diag[6]++;
        REG(0x50000400) = sb | tb;
    }
    r->value[4] = REG(sc); r->value[5] = REG(tc + 4);
    r->value[7] = REG(tdest + 8);
    diag[7] = REG(sc); diag[8] = REG(sc + 4);
    diag[9] = REG(tc); diag[10] = REG(tc + 4); diag[11] = REG(tc + 12);
    REG(sc + 16) = (sctrl & ~0x1e001u) | sn << 13;
    REG(tc + 16) = tctrl & ~1u;
    if ((REG(sc + 12) & 0x04000001) || (REG(tc + 12) & 0x04000001) ||
        (REG(0x50000400) & own)) { fail(); }
    r->value[0]++;
}

void main(void)
{
    unsigned core = CORE, base = core * 8;
    volatile Result *r = result();
    uint32_t control, ipsr;
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) { ((volatile uint32_t *)r)[k] = 0; }
    for (unsigned k = 0; k < 12; k++) { REG(0x20002000 + core * 0x100 + k * 4) = 0; }
    r->core = core; r->case_id = 75; r->guard0 = 0x13579bdf; r->guard1 = 0x2468ace0;
    REG(0xe000ed24) = 0xf0000;
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr"
                     : "=r"(control), "=r"(ipsr));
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
    for (unsigned n = 0; n < 8; n++) { REG(0x50000480 + (base + n) * 4) = n % 4; }
    for (unsigned sl = 0; sl < 4; sl++) {
        for (unsigned tl = 0; tl < 4; tl++) { phase(sl, tl, 0); }
    }
    for (unsigned level = 0; level < 4; level++) { phase(level, level, 1); }
    r->value[6] = REG(0x50000400) & (0xffu << base);
    r->cfsr = REG(0xe000ed28); r->sfsr = REG(0xe000ede4);
    if (r->cfsr || r->sfsr || r->value[6]) { fail(); }
    r->done = 0x434f4d50;
    __asm__ volatile("dmb; sev\n.global completed_thread_stop\n"
                     "completed_thread_stop: 1: wfe\nb.w 1b" ::: "memory");
    __builtin_unreachable();
}
