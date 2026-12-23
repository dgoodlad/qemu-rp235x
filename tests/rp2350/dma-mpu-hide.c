/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Release8 Tables1298-1300: NS address hiding, not channel SECCFG writes. */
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
static void read_register(unsigned stage, unsigned level, uint32_t address,
                          uint32_t expected, unsigned denied)
{
    unsigned n = CORE * 8 + level;
    uint32_t ch = 0x50000000 + n * 64, bit = 1u << n;
    uint32_t ctrl = 0x007e0049 | n << 13;
    uint32_t dest = 0x20005000 + CORE * 0x400 + (stage - 1) * 4;
    result()->value[4] = stage;
    REG(ch + 16) = (ctrl & ~1u) | 0x60000000;
    REG(ch) = address; REG(ch + 4) = dest; REG(ch + 8) = 1;
    __asm__ volatile("dmb" ::: "memory"); REG(ch + 12) = ctrl;
    while (REG(ch + 12) & 0x04000000) { __asm__ volatile("yield"); }
    __asm__ volatile("dmb" ::: "memory");
    if (REG(ch + 12) != (ctrl | (denied ? 0xc0000000 : 0)) ||
        REG(0x50000400) != bit || REG(0x50000480 + n * 4) != (level | 4)) { fail(); }
    if (!denied && (REG(ch + 8) || REG(ch) != address || REG(ch + 4) != dest + 4)) { fail(); }
    REG(ch + 16) = (ctrl & ~1u) | 0x60000000;
    REG(0x50000400) = bit;
    if (REG(0x50000400)) { fail(); }
    result()->value[denied ? 2 : 1]++; result()->value[0]++;
    if (REG(dest) != expected) { fail(); }
}
void main(void)
{
    unsigned core = CORE, first = core * 8;
    uint32_t base = 0x20006000 + core * 0x400, limit = base + 0xa0;
    uint32_t bar = 0x50000504 + core * 8, lar = bar + 4;
    uint32_t dest = 0x20005000 + core * 0x400;
    volatile Result *r = result();
    uint32_t control, ipsr;
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) { ((volatile uint32_t *)r)[k] = 0; }
    r->core = core; r->case_id = 85; r->guard0 = 0x13579bdf; r->guard1 = 0x2468ace0;
    REG(0xe000ed24) = 0xf0000;
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr" : "=r"(control), "=r"(ipsr));
    if (control || ipsr || REG(0xe000ed28) || REG(0xe000ed2c) || REG(0xe000ede4) ||
        REG(0xe000e100) || REG(0xe000e104) || REG(0xe002e100) || REG(0xe002e104) ||
        (REG(0xe000e010) & 3) || (REG(0xe002e010) & 3)) { fail(); }
    if (!core) {
        if (!(REG(0x40020000) & 4) || REG(0x40060044) != 0xfc) { fail(); }
        REG(0x40023000) = 4;
        while (!(REG(0x40020008) & 4)) { __asm__ volatile("yield"); }
        if (REG(0x50000500) || REG(0x50000400) || REG(0x50000464)) { fail(); }
        for (unsigned k = 0; k < 8; k++) {
            if (REG(0x50000504 + k * 8) || REG(0x50000508 + k * 8)) { fail(); }
        }
        REG(0x40060044) = 0xacce00ff;
        __asm__ volatile("dmb" ::: "memory"); SYNC = 1;
        __asm__ volatile("dsb" ::: "memory");
    } else {
        while (!SYNC || !READY(0)) { __asm__ volatile("yield"); }
        __asm__ volatile("dmb" ::: "memory");
    }
    for (unsigned k = 0; k < 4; k++) { REG(0x50000480 + (first + k) * 4) = k; }
    for (unsigned k = 0; k < 12; k++) { REG(dest + k * 4) = 0x9381a7c5; }
    REG(dest - 4) = 0x5f198c3d; REG(dest + 48) = 0x2a67b095;
    REG(bar) = base; REG(lar) = limit | 1;
    read_register(1, 1, bar, base, 0);
    read_register(2, 1, lar, limit | 1, 0);
    REG(0x50000500) = 8;
    read_register(3, 1, bar, REFERENCE_MODE == 1 ? base : 0, 0);
    read_register(4, 1, lar, REFERENCE_MODE == 2 ? 0 : 1, 0);
    read_register(5, 3, bar, REFERENCE_MODE == 3 ? 0 : base, 0);
    read_register(6, 3, lar, limit | 1, 0);
    read_register(7, 2, bar, 0x9381a7c5, 1);
    read_register(8, 0, lar, 0x9381a7c5, 1);
    if (REG(bar) != base || REG(lar) != (limit | 1) || REG(0x50000500) != 8) { fail(); }
    REG(bar) = base + 0x40; REG(lar) = (limit + 0x40) | 3;
    read_register(9, 1, bar, 0, 0);
    read_register(10, 1, lar, 3, 0);
    REG(0x50000500) = 0;
    read_register(11, 1, bar, REFERENCE_MODE == 4 ? 0 : base + 0x40, 0);
    read_register(12, 1, lar, (limit + 0x40) | 3, 0);
    const uint32_t expected[12] = {base, limit | 1, 0, 1, base, limit | 1,
        0x9381a7c5, 0x9381a7c5, 0, 3, base + 0x40, (limit + 0x40) | 3};
    for (unsigned k = 0; k < 12; k++) {
        if (REG(dest + k * 4) != expected[k]) { fail(); }
    }
    if (REG(dest - 4) != 0x5f198c3d || REG(dest + 48) != 0x2a67b095 ||
        REG(bar) != base + 0x40 || REG(lar) != ((limit + 0x40) | 3) || REG(0x50000500)) { fail(); }
    r->value[5] = REG(bar); r->value[6] = REG(lar);
    REG(lar) = 0; REG(bar) = 0;
    for (unsigned k = 0; k < 16; k++) {
        if (REG(0x5000000c + k * 64) & 0x04000001) { fail(); }
    }
    for (unsigned k = 0; k < 8; k++) {
        if (REG(0x50000504 + k * 8) || REG(0x50000508 + k * 8)) { fail(); }
    }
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
