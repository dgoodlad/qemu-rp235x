/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Release8 12.6.6.1: private channel registers versus public SECCFG reads. */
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
                     "unexpected_fault_stop: 1: wfe\nb.w 1b" ::: "memory");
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
    REG(ch + 16) = (ctrl & ~1u) | 0x60000000;
    REG(0x50000400) = bit;
    if (REG(0x50000400) & (255u << (CORE * 8))) { fail(); }
    result()->value[denied ? read ? 2 : 3 : 1]++;
}

void main(void)
{
    unsigned core = CORE, first = core * 8, victim = first + 4;
    uint32_t source = 0x20004000 + core * 0x400;
    uint32_t dest = 0x20005000 + core * 0x400;
    volatile Result *r = result();
    uint32_t control, ipsr;
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) { ((volatile uint32_t *)r)[k] = 0; }
    r->core = core; r->case_id = 80; r->guard0 = 0x13579bdf; r->guard1 = 0x2468ace0;
    REG(0xe000ed24) = 0xf0000;
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr" : "=r"(control), "=r"(ipsr));
    if (control || ipsr || REG(0xe000e100) || REG(0xe000e104) ||
        REG(0xe002e100) || REG(0xe002e104) ||
        (REG(0xe000e010) & 3) || (REG(0xe002e010) & 3) ||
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
    for (unsigned k = 0; k < 4; k++) {
        REG(0x50000480 + (first + k) * 4) = k;
        REG(0x50000480 + (victim + k) * 4) = k;
        REG(0x50000010 + (victim + k) * 64) = 0x007e0008 | (victim + k) << 13;
    }
    REG(source + 4) = 0;
    REG(source - 4) = 0x61e4a79b; REG(source + 8) = 0xd39a07c5;
    REG(dest - 4) = 0x5f198c3d; REG(dest + 8) = 0x2a67b095;
    for (unsigned phase = 0; phase < 16; phase++) {
        unsigned level = phase % 4, target = phase / 4, denied = level < target;
        uint32_t ch = 0x50000000 + (victim + target) * 64;
        uint32_t value = source + 0x40 + phase * 4;
        REG(source) = value;
        REG(dest) = 0x9381a7c5; REG(dest + 4) = 0x6d10e953;
        unsigned expected_denied = denied;
#if REFERENCE_MODE == 1
        /* Wrong: lower writers can change private channel registers. */
        expected_denied = 0;
#elif REFERENCE_MODE == 2
        /* Wrong: SU cannot access an NSP channel (componentwise ordering). */
        expected_denied = (level & target) != target;
#elif REFERENCE_MODE < 0 || REFERENCE_MODE > 3
#error invalid REFERENCE_MODE
#endif
        r->value[4] = 1;
        sequence(level, source, ch, 0, expected_denied);
        if (REG(ch) != (denied ? 0 : value)) { fail(); }
        r->value[4] = 2;
        sequence(level, ch, dest, 1, expected_denied);
        if (REG(dest) != (denied ? 0x9381a7c5 : value) ||
            REG(dest + 4) != 0x6d10e953) { fail(); }
        r->value[4] = 3;
        sequence(level, source + 4, ch, 0, expected_denied);
        if (REG(ch)) { fail(); }
        r->value[4] = 4;
        /* SECCFG is readable by all requesters, even below its channel. */
        sequence(level, 0x50000480 + (victim + target) * 4, dest + 4, 1,
                 REFERENCE_MODE == 3 ? denied : 0);
        if (REG(dest + 4) != (target | 4) ||
            REG(dest) != (denied ? 0x9381a7c5 : value) ||
            REG(source) != value || REG(source + 4) ||
            REG(source - 4) != 0x61e4a79b || REG(source + 8) != 0xd39a07c5 ||
            REG(dest - 4) != 0x5f198c3d || REG(dest + 8) != 0x2a67b095) { fail(); }
        for (unsigned k = 0; k < 4; k++) {
            uint32_t idle = 0x50000000 + (victim + k) * 64;
            if (REG(idle) || REG(idle + 4) || REG(idle + 8) ||
                REG(idle + 12) != (0x007e0008 | (victim + k) << 13) ||
                REG(0x50000480 + (victim + k) * 4) != (k | 4)) { fail(); }
        }
        r->value[0]++;
    }
    r->value[5] = REG(dest); r->value[6] = REG(dest + 4);
    r->value[7] = REG(0x5000000c + (first + 3) * 64);
    __asm__ volatile("dmb" ::: "memory"); READY(core) = 1;
    __asm__ volatile("dsb" ::: "memory");
    while (!READY(0) || !READY(1)) { __asm__ volatile("yield"); }
    if (!core) { REG(0x40060044) = 0xacce00fc; }
    r->cfsr = REG(0xe000ed28); r->sfsr = REG(0xe000ede4);
    if (r->cfsr || r->sfsr) { fail(); }
    r->done = 0x434f4d50;
    __asm__ volatile("dmb; sev\n.global completed_thread_stop\n"
                     "completed_thread_stop: 1: wfe\nb.w 1b" ::: "memory");
    __builtin_unreachable();
}
