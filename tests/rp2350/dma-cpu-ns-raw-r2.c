/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Case91: Release8 12.6.6.2, Tables1272–1275 define only bits15:0. */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define SYNC REG(0x20001200)
#define READY(c) REG(0x20001210 + (c) * 4)
#ifndef REFERENCE_MODE
#define REFERENCE_MODE 0
#endif
#ifndef READBACK_MODE
#define READBACK_MODE 0
#endif
typedef struct Result {
    uint32_t done, core, case_id, guard0, value[8];
    uint32_t faults, exception, cfsr, sfsr, bfar, guard1;
} Result;
static volatile Result *result(void)
{
    return (volatile Result *)(0x20001000 + CORE * 0x100);
}
static volatile uint32_t *observations(void)
{
    return (volatile uint32_t *)(0x20002400 + CORE * 0x200);
}
static volatile uint32_t *diagnostics(void)
{
    return (volatile uint32_t *)(0x20002800 + CORE * 0x100);
}
static uint32_t irq_read(uint32_t address)
{
    uint32_t raw = REG(address);
    unsigned stage = result()->value[4];
    /* Test-only readback perturbations, absent from the production image. */
    if (READBACK_MODE == 1) { raw |= 0x00010000; }
    if (READBACK_MODE == 2) { raw |= 0xffff0000; }
    if ((READBACK_MODE == 3 && address == 0x50000400 && !stage && !(raw & 0xffff)) ||
        (READBACK_MODE == 4 && address == 0x50000400 && !stage && (raw & 0xffff)) ||
        (READBACK_MODE == 5 && address == 0x50000400 && stage == 1) ||
        (READBACK_MODE == 6 && address == 0x50000408 && stage == 1) ||
        (READBACK_MODE == 7 && address == 0x50000400 && stage == 7 && !(raw & 0xffff))) {
        raw |= 0x8000;
    }
    diagnostics()[(address - 0x50000400) / 4] = raw;
    return raw & 0xffff;
}
extern uint32_t ns_access(uint32_t address, uint32_t value, unsigned store,
                          volatile uint32_t *observation);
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
static void access(unsigned stage, unsigned user, unsigned store, uint32_t value)
{
    volatile Result *r = result();
    volatile uint32_t *o = observations() + (stage - 1) * 6;
    unsigned shift = CORE * 8;
    uint32_t control, ipsr, ns_control, ns_msp;
    r->value[4] = stage;
    __asm__ volatile("msr control_ns, %0; dsb; isb" :: "r"(user) : "memory");
    uint32_t actual = ns_access(0x50000400, value, store, o);
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr\nmrs %2, control_ns\nmrs %3, msp_ns"
                     : "=r"(control), "=r"(ipsr), "=r"(ns_control), "=r"(ns_msp));
    uint32_t expected_raw = (stage < 3 ? 15u : stage < 5 ? 14u : 12u) << shift;
    if ((REFERENCE_MODE == 3 && stage == 3) ||
        (REFERENCE_MODE == 4 && stage == 5)) { expected_raw = 0; }
    volatile uint32_t *d = diagnostics() + 16 + (stage - 1) * 3;
    d[0] = actual; d[1] = o[3];
    /* Do not hide raw return/history disagreement by projecting first. */
    if (o[3] != actual) { fail(); }
    if (!store) { actual &= 0xffff; o[3] = actual; }
    uint32_t secure_raw = irq_read(0x50000400);
    d[2] = diagnostics()[0];
    if (control || ipsr || ns_control != user || ns_msp != 0x20070000 - CORE * 0x1000 ||
        r->faults || o[0] != user || o[1] || o[2] != ns_msp ||
        actual != (store ? 0 : value) || secure_raw != expected_raw) { fail(); }
    for (unsigned bank = 0; bank < 4; bank++) {
        if (REG(0x500004c0 + bank * 4) != 3 - bank ||
            irq_read(0x50000404 + bank * 16) || irq_read(0x50000408 + bank * 16) ||
            irq_read(0x5000040c + bank * 16)) { fail(); }
    }
    uint32_t source = 0x20004000 + CORE * 0x400, dest = source + 0x1000;
    for (unsigned level = 0; level < 4; level++) {
        unsigned n = shift + level;
        uint32_t ch = 0x50000000 + n * 64;
        uint32_t data = 0x39a751e3 ^ CORE * 0x10001 ^ level * 0x30405;
        if (REG(ch + 12) != (0x007e0059 | n << 13) || REG(ch + 8) ||
            REG(ch) != source + level * 4 + 4 || REG(ch + 4) != dest + level * 4 + 4 ||
            REG(0x50000480 + n * 4) != (level | 4) ||
            REG(source + level * 4) != data || REG(dest + level * 4) != data) { fail(); }
    }
    if (REG(source - 4) != 0x61e4a79b || REG(source + 16) != 0xd39a07c5 ||
        REG(dest - 4) != 0x5f198c3d || REG(dest + 16) != 0x2a67b095) { fail(); }
    r->value[0]++; r->value[1]++; r->value[3] |= 1u << (stage - 1);
}
void main(void)
{
    unsigned core = CORE, shift = core * 8;
    uint32_t source = 0x20004000 + core * 0x400, dest = source + 0x1000;
    volatile Result *r = result();
    uint32_t control, ipsr;
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) { ((volatile uint32_t *)r)[k] = 0; }
    r->core = core; r->case_id = 91; r->guard0 = 0x13579bdf; r->guard1 = 0x2468ace0;
    for (unsigned k = 0; k < 42; k++) { observations()[k] = 0; }
    for (unsigned k = 0; k < 37; k++) { diagnostics()[k] = 0; }
    REG(0x200023fc + core * 0x200) = 0x13579bdf;
    REG(0x200024a8 + core * 0x200) = 0x2468ace0;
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
        if (REG(0x50000500) || irq_read(0x50000400) || REG(0x50000464)) { fail(); }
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
    REG(source - 4) = 0x61e4a79b; REG(source + 16) = 0xd39a07c5;
    REG(dest - 4) = 0x5f198c3d; REG(dest + 16) = 0x2a67b095;
    for (unsigned level = 0; level < 4; level++) {
        unsigned n = shift + level;
        uint32_t ch = 0x50000000 + n * 64, ctrl = 0x007e0059 | n << 13;
        REG(0x500004c0 + level * 4) = 3 - level;
        if (irq_read(0x50000404 + level * 16) || irq_read(0x50000408 + level * 16) ||
            irq_read(0x5000040c + level * 16)) { fail(); }
        REG(0x50000480 + n * 4) = level;
        REG(source + level * 4) = 0x39a751e3 ^ core * 0x10001 ^ level * 0x30405;
        REG(dest + level * 4) = 0x9381a7c5 ^ level;
        REG(ch + 16) = ctrl & ~1u;
        REG(ch) = source + level * 4; REG(ch + 4) = dest + level * 4; REG(ch + 8) = 1;
        __asm__ volatile("dmb" ::: "memory"); REG(ch + 12) = ctrl;
        while (REG(ch + 12) & 0x04000000) { __asm__ volatile("yield"); }
        __asm__ volatile("dmb" ::: "memory");
        if (REG(ch + 12) != ctrl || irq_read(0x50000400) != ((2u << level) - 1) << shift) { fail(); }
        r->value[6]++;
    }
    access(1, 0, 0, (REFERENCE_MODE == 1 ? 15u : 3u) << shift);
    access(2, 1, 0, (REFERENCE_MODE == 2 ? 3u : 1u) << shift);
    access(3, 1, 1, 15u << shift);
    access(4, 0, 0, 2u << shift);
    access(5, 0, 1, 15u << shift);
    access(6, 1, 0, 0);
    access(7, 0, 0, 0);
    __asm__ volatile("msr control_ns, %0; isb" :: "r"(0) : "memory");
    if (r->value[0] != 7 || r->value[1] != 7 || r->value[3] != 127 ||
        r->value[6] != 4 || REG(0x50000464) || REG(0xe000ed2c) ||
        REG(0xe002ed28) || REG(0xe002ed2c) ||
        REG(0x200023fc + core * 0x200) != 0x13579bdf ||
        REG(0x200024a8 + core * 0x200) != 0x2468ace0 ||
        REG(0x200027e0 + core * 8) || REG(0x200027e4 + core * 8)) { fail(); }
    r->value[5] = irq_read(0x50000400); r->value[7] = REG(dest + 12);
    REG(0x50000400) = 15u << shift;
    for (unsigned level = 0; level < 4; level++) {
        unsigned n = shift + level;
        REG(0x50000010 + n * 64) = 0x007e0058 | n << 13;
        REG(0x500004c0 + level * 4) = 3;
        if (REG(0x500004c0 + level * 4) != 3) { fail(); }
        if (irq_read(0x50000404 + level * 16) || irq_read(0x50000408 + level * 16) ||
            irq_read(0x5000040c + level * 16)) { fail(); }
    }
    for (unsigned k = 0; k < 16; k++) {
        if (REG(0x5000000c + k * 64) & 0x04000001) { fail(); }
    }
    for (unsigned k = 0; k < 8; k++) {
        if (REG(0x50000504 + k * 8) || REG(0x50000508 + k * 8)) { fail(); }
    }
    if (irq_read(0x50000400) || REG(0x50000500)) { fail(); }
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
