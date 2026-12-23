/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Release8 12.6.6.3/Table1300: delegated NS MPU P, not channel SECCFG. */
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
static void transfer(unsigned stage, unsigned level, uint32_t source,
                     uint32_t dest, unsigned read, unsigned denied)
{
    unsigned n = CORE * 8 + level;
    uint32_t ch = 0x50000000 + n * 64, bit = 1u << n;
    uint32_t ctrl = 0x007e0059 | n << 13;
    result()->value[4] = stage;
    REG(ch + 16) = (ctrl & ~1u) | 0x60000000;
    REG(ch) = source; REG(ch + 4) = dest; REG(ch + 8) = 1;
    __asm__ volatile("dmb" ::: "memory"); REG(ch + 12) = ctrl;
    while (REG(ch + 12) & 0x04000000) { __asm__ volatile("yield"); }
    __asm__ volatile("dmb" ::: "memory");
    uint32_t error = denied ? read ? 0xc0000000 : 0xa0000000 : 0;
    if (REG(ch + 12) != (ctrl | error) || REG(0x50000400) != bit ||
        REG(0x50000480 + n * 4) != (level | 4)) { fail(); }
    if (!denied && (REG(ch + 8) || REG(ch) != source + 4 ||
                    REG(ch + 4) != dest + 4)) { fail(); }
    REG(ch + 16) = (ctrl & ~1u) | 0x60000000;
    REG(0x50000400) = bit;
    if (REG(0x50000400)) { fail(); }
    result()->value[denied ? read ? 2 : 3 : 1]++;
    result()->value[0]++;
}
void main(void)
{
    unsigned core = CORE, first = core * 8;
    uint32_t source = 0x20004000 + core * 0x400;
    uint32_t dest = 0x20005000 + core * 0x400;
    uint32_t payload = 0x20006000 + core * 0x400;
    uint32_t bar = 0x50000504 + core * 8, lar = bar + 4;
    volatile Result *r = result();
    uint32_t control, ipsr;
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) { ((volatile uint32_t *)r)[k] = 0; }
    r->core = core; r->case_id = 84; r->guard0 = 0x13579bdf; r->guard1 = 0x2468ace0;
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
    for (unsigned k = 0; k < 3; k++) { REG(0x50000480 + (first + k) * 4) = k; }
    REG(source - 4) = 0x61e4a79b; REG(source + 8) = 0xd39a07c5;
    REG(dest - 4) = 0x5f198c3d; REG(dest + 8) = 0x2a67b095;
    REG(payload - 4) = 0x739ca5e1; REG(payload + 32) = 0x468bd207;
    for (unsigned k = 0; k < 8; k++) { REG(payload + k * 4) = 0x83d149a7 + core * 0x10001 + k * 0x10203; }
    uint32_t initial = REG(payload);
    REG(source) = payload | 3; REG(source + 4) = payload | 1;
    REG(dest) = 0x9381a7c5; REG(dest + 4) = 0x6d10e953;
    REG(bar) = payload; REG(lar) = payload | 1;
    transfer(1, 0, payload, dest, 1, 0);
    if (REG(dest) != initial) { fail(); }
    transfer(2, 1, lar, dest + 4, 1, 0);
    if (REG(dest + 4) != (payload | 1)) { fail(); }
    transfer(3, 1, source, lar, 0, 0);
    if (REG(lar) != (payload | (REFERENCE_MODE == 1 ? 1 : 3))) { fail(); }
    REG(dest) = 0x9381a7c5;
    transfer(4, 0, payload, dest, 1, REFERENCE_MODE == 2 ? 0 : 1);
    if (REG(dest) != 0x9381a7c5) { fail(); }
    transfer(5, 1, source + 4, lar, 0, 0);
    if (REG(lar) != (payload | 1)) { fail(); }
    REG(payload) = initial ^ 0x96ac7531;
    transfer(6, 0, payload, dest, 1, 0);
    if (REG(dest) != (initial ^ 0x96ac7531)) { fail(); }
    transfer(7, 2, source, lar, 0, REFERENCE_MODE == 3 ? 0 : 1);
    if (REG(lar) != (payload | 1)) { fail(); }
    transfer(8, 0, source, lar, 0, 1);
    if (REG(lar) != (payload | 1)) { fail(); }
    transfer(9, 2, lar, dest + 4, 1, REFERENCE_MODE == 4 ? 0 : 1);
    transfer(10, 0, lar, dest + 4, 1, 1);
    if (REG(dest + 4) != (payload | 1)) { fail(); }
    REG(payload) = initial ^ 0x5a31e697;
    transfer(11, 0, payload, dest, 1, 0);
    if (REG(dest) != (initial ^ 0x5a31e697) || REG(dest + 4) != (payload | 1) ||
        REG(source) != (payload | 3) || REG(source + 4) != (payload | 1) ||
        REG(bar) != payload || REG(lar) != (payload | 1) || REG(0x50000500) ||
        REG(source - 4) != 0x61e4a79b || REG(source + 8) != 0xd39a07c5 ||
        REG(dest - 4) != 0x5f198c3d || REG(dest + 8) != 0x2a67b095 ||
        REG(payload - 4) != 0x739ca5e1 || REG(payload + 32) != 0x468bd207) { fail(); }
    for (unsigned k = 1; k < 8; k++) {
        if (REG(payload + k * 4) != initial + k * 0x10203) { fail(); }
    }
    r->value[5] = REG(dest); r->value[6] = REG(dest + 4); r->value[7] = REG(lar);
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
