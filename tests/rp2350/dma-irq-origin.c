/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Release8 12.6.6.2/Table1272/1275: actual DMA-origin interrupt W1C. */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define SYNC REG(0x20001200)
#define READY(c) REG(0x20001210 + (c) * 4)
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

void main(void)
{
    unsigned core = CORE, first = core * 8, victim = first + 4;
    uint32_t source = 0x20004000 + core * 0x400;
    uint32_t mask = 15u << victim, owned = 255u << first;
    volatile Result *r = result();
    uint32_t control, ipsr;
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) { ((volatile uint32_t *)r)[k] = 0; }
    r->core = core; r->case_id = 78; r->guard0 = 0x13579bdf; r->guard1 = 0x2468ace0;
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
        /* IRQ banks have one owner; the other CPU cannot mutate them. */
        while (!SYNC || !READY(0)) { __asm__ volatile("yield"); }
        __asm__ volatile("dmb" ::: "memory");
    }
    for (unsigned k = 0; k < 4; k++) {
        uint32_t vch = 0x50000000 + (victim + k) * 64;
        if (REG(0x50000404 + k * 16) || REG(0x50000408 + k * 16) ||
            REG(0x5000040c + k * 16)) { fail(); }
        REG(0x500004c0 + k * 4) = k;
        REG(0x50000480 + (first + k) * 4) = k;
        REG(0x50000480 + (victim + k) * 4) = k;
        REG(vch + 16) = 0x00fe0009 | (victim + k) << 13;
        REG(source + k * 4) = mask;
    }
    REG(source - 4) = 0x61e4a79b; REG(source + 16) = 0xd39a07c5;
    for (unsigned phase = 0; phase < 20; phase++) {
        unsigned level = phase < 16 ? phase % 4 : phase - 16;
        unsigned bank = phase / 4;
        unsigned n = first + level;
        uint32_t ch = 0x50000000 + n * 64, bit = 1u << n;
        uint32_t ctrl = 0x007e0019 | n << 13;
        unsigned denied = phase < 16 && level < bank;
        unsigned visible = phase < 16 ? bank : level;
#if REFERENCE_MODE == 1
        if (phase < 16) { denied = (level & bank) != bank; }
#elif REFERENCE_MODE == 2
        if (phase < 16) { visible = level; }
#elif REFERENCE_MODE == 3
        if (phase >= 16) { visible = 3; }
#elif REFERENCE_MODE < 0 || REFERENCE_MODE > 3
#error invalid REFERENCE_MODE
#endif
        uint32_t cleared = ((1u << (visible + 1)) - 1) << victim;
        uint32_t expected = denied ? mask : mask & ~cleared;
        REG(0x50000400) = owned;
        for (unsigned k = 0; k < 4; k++) {
            REG(0x5000001c + (victim + k) * 64) = 0;
        }
        if ((REG(0x50000400) & owned) != mask) { fail(); }
        if (phase < 16) { REG(0x50000404 + bank * 16) = mask; }
        REG(ch + 16) = (ctrl & ~1u) | 0x60000000;
        REG(ch) = source + level * 4;
        REG(ch + 4) = phase < 16 ? 0x5000040c + bank * 16 : 0x50000400;
        REG(ch + 8) = 1;
        __asm__ volatile("dmb" ::: "memory"); REG(ch + 12) = ctrl;
        while (REG(ch + 12) & 0x04000000) { __asm__ volatile("yield"); }
        __asm__ volatile("dmb" ::: "memory");
        if (REG(ch + 12) != (ctrl | (denied ? 0xa0000000 : 0)) ||
            (REG(0x50000400) & owned) != (expected | bit)) { fail(); }
        if (!denied && (REG(ch + 8) || REG(ch) != source + level * 4 + 4 ||
            REG(ch + 4) != (phase < 16 ? 0x5000040c + bank * 16 : 0x50000400))) {
            fail();
        }
        for (unsigned k = 0; k < 4; k++) {
            uint32_t status = phase < 16 && k == bank ?
                expected & (((1u << (k + 1)) - 1) << victim) : 0;
            if (REG(0x5000040c + k * 16) != status ||
                REG(0x50000408 + k * 16) || REG(source + k * 4) != mask ||
                REG(0x50000480 + (victim + k) * 4) != (k | 4) ||
                REG(0x5000000c + (victim + k) * 64) !=
                    (0x00fe0009 | (victim + k) << 13)) { fail(); }
        }
        if (REG(source - 4) != 0x61e4a79b || REG(source + 16) != 0xd39a07c5 ||
            REG(0x50000480 + n * 4) != (level | 4)) { fail(); }
        /* BUSY0 is the error-completion boundary, not an abort/reset fence. */
        REG(ch + 16) = (ctrl & ~1u) | 0x60000000;
        REG(0x50000400) = owned;
        if (phase < 16) { REG(0x50000404 + bank * 16) = 0; }
        r->value[0]++; r->value[denied ? 2 : 1]++;
    }
    r->value[3] = REG(0x50000400) & owned;
    r->value[4] = REG(0x50000000 + (first + 3) * 64);
    r->value[5] = REG(0x50000004 + (first + 3) * 64);
    r->value[6] = REG(0x5000000c + (first + 3) * 64);
    r->value[7] = REG(source + 12);
    for (unsigned k = 0; k < 4; k++) {
        REG(0x500004c0 + k * 4) = 3;
        REG(0x50000010 + (victim + k) * 64) =
            0x00fe0008 | (victim + k) << 13;
    }
    __asm__ volatile("dmb" ::: "memory"); READY(core) = 1;
    __asm__ volatile("dsb" ::: "memory");
    while (!READY(0) || !READY(1)) { __asm__ volatile("yield"); }
    if (!core) { REG(0x40060044) = 0xacce00fc; }
    REG(0xe000e280) = 0x3c00;
    r->cfsr = REG(0xe000ed28); r->sfsr = REG(0xe000ede4);
    if (r->value[3] || r->cfsr || r->sfsr ||
        (REG(0xe000e200) & 0x3c00)) { fail(); }
    r->done = 0x434f4d50;
    __asm__ volatile("dmb; sev\n.global completed_thread_stop\n"
                     "completed_thread_stop: 1: wfe\nb.w 1b" ::: "memory");
    __builtin_unreachable();
}
