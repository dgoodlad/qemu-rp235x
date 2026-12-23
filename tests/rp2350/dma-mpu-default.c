/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Release8 12.6.6.3: unmatched addresses use global S/P, not a region LAR. */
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
static void transfer(unsigned level, uint32_t source, uint32_t dest,
                     unsigned write, unsigned denied)
{
    unsigned n = CORE * 8 + level;
    uint32_t ch = 0x50000000 + n * 64, bit = 1u << n;
    uint32_t ctrl = 0x007e0059 | n << 13;
    REG(ch + 16) = (ctrl & ~1u) | 0x60000000;
    REG(ch) = source; REG(ch + 4) = dest; REG(ch + 8) = 1;
    __asm__ volatile("dmb" ::: "memory"); REG(ch + 12) = ctrl;
    while (REG(ch + 12) & 0x04000000) { __asm__ volatile("yield"); }
    __asm__ volatile("dmb" ::: "memory");
    uint32_t error = denied ? write ? 0xa0000000 : 0xc0000000 : 0;
    if (REG(ch + 12) != (ctrl | error) || REG(0x50000400) != bit ||
        REG(0x50000480 + n * 4) != (level | 4)) { fail(); }
    if (!denied && (REG(ch + 8) || REG(ch) != source + 4 ||
                    REG(ch + 4) != dest + 4)) { fail(); }
    REG(ch + 16) = (ctrl & ~1u) | 0x60000000;
    REG(0x50000400) = bit;
    if (REG(0x50000400)) { fail(); }
    result()->value[denied ? write ? 3 : 2 : 1]++;
    result()->value[0]++;
}
void main(void)
{
    unsigned core = CORE;
    uint32_t source = 0x20004000 + core * 0x400, dest = source + 0x1000;
    uint32_t payload = source + 0x2000, history = source + 0x3000;
    uint32_t bar = 0x50000504 + core * 8;
    volatile Result *r = result();
    uint32_t control, ipsr;
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) { ((volatile uint32_t *)r)[k] = 0; }
    r->core = core; r->case_id = 89; r->guard0 = 0x13579bdf; r->guard1 = 0x2468ace0;
    REG(0xe000ed24) = 0xf0000;
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr" : "=r"(control), "=r"(ipsr));
    if (control || ipsr || REG(0xe000ed28) || REG(0xe000ed2c) || REG(0xe000ede4) ||
        REG(0xe002ed28) || REG(0xe002ed2c) ||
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
    for (unsigned level = 1; level < 4; level++) {
        REG(0x50000480 + (core * 8 + level) * 4) = level;
    }
    REG(source - 4) = 0x61e4a79b; REG(source + 4) = 0xd39a07c5;
    REG(dest - 4) = 0x5f198c3d; REG(dest + 4) = 0x2a67b095;
    REG(payload - 4) = 0x739ca5e1; REG(payload + 32) = 0x468bd207;
    REG(history - 4) = 0x13579bdf; REG(history + 48) = 0x2468ace0;
    for (unsigned k = 0; k < 12; k++) { REG(history + k * 4) = 0; }
    for (unsigned k = 0; k < 8; k++) { REG(payload + k * 4) = 0x83d149a7 ^ core * 0x10001 ^ k * 0x10203; }
    /* Only the helper source/destination match this NSU exemption. Both
     * payload words are beyond its inclusive last 32-byte address block. */
    REG(bar) = source; REG(bar + 4) = dest | 1;
    for (unsigned minimum = 1; minimum <= 2; minimum++) {
        REG(0x50000500) = minimum << 1;
        for (unsigned level = 1; level <= 3; level++) {
            for (unsigned write = 0; write < 2; write++) {
                unsigned stage = (minimum - 1) * 6 + (level - 1) * 2 + write + 1;
                uint32_t input = 0x39a751e3 ^ core * 0x10001 ^ stage * 0x30405;
                uint32_t read_value = 0x83d149a7 ^ core * 0x10001 ^ stage * 0x10203;
                uint32_t old = 0x6d10e953 ^ stage, sentinel = 0x9381a7c5 ^ stage;
                r->value[4] = stage; r->value[5] = minimum;
                r->value[6] = level; r->value[7] = write;
                REG(source) = input; REG(dest) = sentinel;
                REG(payload) = read_value; REG(payload + 4) = old;
                unsigned denied = level < minimum;
                if ((REFERENCE_MODE == 1 && stage == 3) ||
                    (REFERENCE_MODE == 4 && stage == 11)) { denied = 1; }
                if ((REFERENCE_MODE == 2 && stage == 7) ||
                    (REFERENCE_MODE == 3 && stage == 8)) { denied = 0; }
                transfer(level, write ? source : payload, write ? payload + 4 : dest, write, denied);
                uint32_t actual = REG(write ? payload + 4 : dest);
                uint32_t expected = write ? denied ? old : input : denied ? sentinel : read_value;
                REG(history + (stage - 1) * 4) = actual;
                if (actual != expected || REG(source) != input || REG(payload) != read_value ||
                    REG(payload + 4) != (write && !denied ? input : old) ||
                    REG(dest) != (!write && !denied ? read_value : sentinel) ||
                    REG(bar) != source || REG(bar + 4) != (dest | 1) ||
                    REG(0x50000500) != minimum << 1 ||
                    REG(source - 4) != 0x61e4a79b || REG(source + 4) != 0xd39a07c5 ||
                    REG(dest - 4) != 0x5f198c3d || REG(dest + 4) != 0x2a67b095 ||
                    REG(payload - 4) != 0x739ca5e1 || REG(payload + 32) != 0x468bd207 ||
                    REG(history - 4) != 0x13579bdf || REG(history + 48) != 0x2468ace0) { fail(); }
                for (unsigned k = 2; k < 8; k++) {
                    if (REG(payload + k * 4) != (0x83d149a7 ^ core * 0x10001 ^ k * 0x10203)) { fail(); }
                }
            }
        }
    }
    if (r->value[0] != 12 || r->value[1] != 10 || r->value[2] != 1 || r->value[3] != 1) { fail(); }
    REG(bar) = 0; REG(bar + 4) = 0; REG(0x50000500) = 0;
    for (unsigned k = 0; k < 8; k++) {
        if (REG(0x50000504 + k * 8) || REG(0x50000508 + k * 8)) { fail(); }
    }
    for (unsigned k = 0; k < 16; k++) {
        if (REG(0x5000000c + k * 64) & 0x04000001) { fail(); }
    }
    if (REG(0x50000400) || REG(0x50000464) || REG(0x50000500) || REG(0xe000ed2c)) { fail(); }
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
