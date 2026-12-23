/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Release8 Tables1298-1300: actual NSP CPU MPU address confidentiality. */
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
static volatile Result *result(void) { return (volatile Result *)(0x20001000 + CORE * 0x100); }
static volatile uint32_t *observations(void) { return (volatile uint32_t *)(0x20002400 + CORE * 0x200); }
extern uint32_t ns_access(uint32_t, uint32_t, unsigned, volatile uint32_t *);
__attribute__((noreturn, noinline)) static void fail(void)
{
    result()->guard0 = 0;
    __asm__ volatile(".global unexpected_fault_stop\n"
                     "unexpected_fault_stop: 1: wfe\nb.w 1b" ::: "memory");
    __builtin_unreachable();
}
void record_fault(uint32_t *frame, uint32_t exception, uint32_t exc_return)
{
    volatile Result *r = result();
    r->faults++; r->exception = exception;
    r->cfsr = REG(0xe000ed28); r->sfsr = REG(0xe000ede4);
    r->bfar = r->cfsr & 0x8000 ? REG(0xe000ed38) : 0;
    fail();
}
static void access(unsigned stage, uint32_t address, uint32_t expected)
{
    volatile Result *r = result();
    volatile uint32_t *o = observations() + (stage - 1) * 6;
    uint32_t control, ipsr, ns_control, ns_msp;
    r->value[4] = stage;
    __asm__ volatile("msr control_ns, %0; dsb; isb" :: "r"(0) : "memory");
    uint32_t actual = ns_access(address, 0, 0, o);
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr\nmrs %2, control_ns\nmrs %3, msp_ns"
                     : "=r"(control), "=r"(ipsr), "=r"(ns_control), "=r"(ns_msp));
    if (control || ipsr || ns_control || ns_msp != 0x20070000 - CORE * 0x1000 ||
        r->faults || o[0] || o[1] || o[2] != ns_msp || actual != expected ||
        o[3] != actual || o[4] || o[5] || REG(0xe000ed28) || REG(0xe000ed2c) ||
        REG(0xe000ede4) || REG(0xe002ed28) || REG(0xe002ed2c) ||
        REG(0x50000400) || REG(0x50000464) ||
        REG(0x50000500) != (stage >= 3 && stage <= 6 ? 8 : 0)) { fail(); }
    for (unsigned k = 0; k < 8; k++) {
        uint32_t base = (stage <= 4 ? 0x20006000 : 0x20006800) + CORE * 0x400;
        uint32_t limit = base + (stage <= 4 ? 0xa1 : 0xa3);
        if (REG(0x50000504 + k * 8) != (k == CORE ? base : 0) ||
            REG(0x50000508 + k * 8) != (k == CORE ? limit : 0)) { fail(); }
    }
    for (unsigned k = 0; k < 16; k++) {
        if (REG(0x5000000c + k * 64) & 0x04000001) { fail(); }
    }
    r->value[0]++; r->value[1]++; r->value[3] |= 1u << (stage - 1);
}
void main(void)
{
    unsigned core = CORE;
    uint32_t base = 0x20006000 + core * 0x400, changed = base + 0x800;
    uint32_t bar = 0x50000504 + core * 8, lar = bar + 4;
    volatile Result *r = result();
    uint32_t control, ipsr;
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) { ((volatile uint32_t *)r)[k] = 0; }
    r->core = core; r->case_id = 94; r->guard0 = 0x13579bdf; r->guard1 = 0x2468ace0;
    for (unsigned k = 0; k < 48; k++) { observations()[k] = 0; }
    REG(0x200023fc + core * 0x200) = 0x13579bdf;
    REG(0x200024c0 + core * 0x200) = 0x2468ace0;
    REG(0x200027e0 + core * 8) = 0; REG(0x200027e4 + core * 8) = 0;
    REG(0xe000ed24) = 0xf0000;
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr" : "=r"(control), "=r"(ipsr));
    if (control || ipsr || REG(0xe000ed28) || REG(0xe000ed2c) || REG(0xe000ede4) ||
        REG(0xe002ed28) || REG(0xe002ed2c) || (REG(0xe000ed0c) & 0x2000) ||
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
    REG(bar) = base; REG(lar) = base | 0xa1;
    access(1, bar, base);
    access(2, lar, base | 0xa1);
    REG(0x50000500) = 8;
    access(3, bar, REFERENCE_MODE == 1 ? base : 0);
    access(4, lar, REFERENCE_MODE == 2 ? 0 : 1);
    REG(bar) = changed; REG(lar) = changed | 0xa3;
    access(5, bar, 0);
    access(6, lar, REFERENCE_MODE == 3 ? 1 : 3);
    REG(0x50000500) = 0;
    access(7, bar, REFERENCE_MODE == 4 ? 0 : changed);
    access(8, lar, changed | 0xa3);
    if (r->value[0] != 8 || r->value[1] != 8 || r->value[3] != 255 ||
        REG(0x200023fc + core * 0x200) != 0x13579bdf ||
        REG(0x200024c0 + core * 0x200) != 0x2468ace0 ||
        REG(0x200027e0 + core * 8) || REG(0x200027e4 + core * 8)) { fail(); }
    r->value[5] = REG(bar); r->value[6] = REG(lar);
    REG(lar) = 0; REG(bar) = 0;
    for (unsigned k = 0; k < 8; k++) {
        if (REG(0x50000504 + k * 8) || REG(0x50000508 + k * 8)) { fail(); }
    }
    if (REG(0x50000500)) { fail(); }
    __asm__ volatile("dmb" ::: "memory"); READY(core) = 1;
    __asm__ volatile("dsb" ::: "memory");
    while (!READY(0) || !READY(1)) { __asm__ volatile("yield"); }
    if (!core) { REG(0x40060044) = 0xacce00fc; }
    r->done = 0x434f4d50;
    __asm__ volatile("dmb; sev\n.global completed_thread_stop\n"
                     "completed_thread_stop: 1: wfe\nb.w 1b" ::: "memory");
    __builtin_unreachable();
}
