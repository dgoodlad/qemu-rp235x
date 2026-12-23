/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Release8 12.6.6.1: actual NSP/NSU private/public access, no NSP SECCFG write. */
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
typedef struct Probe { uint32_t armed, address, value, store, user, observation; } Probe;
static volatile Result *result(void)
{
    return (volatile Result *)(0x20001000 + CORE * 0x100);
}
static volatile Probe *probe(void)
{
    return (volatile Probe *)(0x20001300 + CORE * 0x40);
}
static volatile uint32_t *observations(void)
{
    return (volatile uint32_t *)(0x20002400 + CORE * 0x200);
}
extern uint32_t ns_access(uint32_t address, uint32_t value, unsigned store,
                          volatile uint32_t *observation);
extern char ns_load_instruction, ns_store_instruction;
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
    volatile Probe *p = probe();
    uint32_t control, ns_control, top = 0x20070000 - CORE * 0x1000;
    __asm__ volatile("mrs %0, control\nmrs %1, control_ns" : "=r"(control), "=r"(ns_control));
    r->faults++; r->exception = exception;
    r->cfsr = REG(0xe000ed28); r->sfsr = REG(0xe000ede4);
    r->bfar = r->cfsr & 0x8000 ? REG(0xe000ed38) : 0;
    unsigned stage = r->value[4];
    if (p->armed != 1 || exception != 5 || exc_return != 0xffffffb9 ||
        control || ns_control != p->user || (uint32_t)frame != top - 32 ||
        (stage != 4 && stage != 8 && stage != 9 && stage != 10) ||
        p->observation != (uint32_t)(observations() + (stage - 1) * 6) ||
        r->cfsr != 0x8200 || r->sfsr || REG(0xe000ed2c) ||
        REG(0xe002ed28) || REG(0xe002ed2c) || r->bfar != p->address) { fail(); }
    volatile uint32_t *o = (volatile uint32_t *)p->observation;
    uint32_t pc = p->store ? (uint32_t)&ns_store_instruction : (uint32_t)&ns_load_instruction;
    if (o[0] != p->user || o[1] || o[2] != top ||
        frame[6] != pc || frame[5] != 0xfeffffff || frame[3] != p->observation ||
        (frame[7] & 0x010001ff) != 0x01000000 ||
        (p->store ? frame[0] != p->address || frame[1] != p->value ||
                    *(uint16_t *)pc != 0x6001 :
                    frame[2] != p->address || frame[0] != 0x6d10e953 ||
                    *(uint16_t *)pc != 0x6810)) { fail(); }
    o[4] = r->cfsr; o[5] = r->bfar;
    frame[6] = pc + 2;
    REG(0xe000ed28) = 0x8200;
    __asm__ volatile("dsb; isb" ::: "memory");
    if (REG(0xe000ed28)) { fail(); }
    p->armed = 0;
}
static void access(unsigned stage, unsigned user, unsigned store,
                   uint32_t address, uint32_t value, unsigned denied)
{
    volatile Result *r = result();
    volatile Probe *p = probe();
    volatile uint32_t *o = observations() + (stage - 1) * 6;
    uint32_t before = r->faults, control, ipsr, ns_control, ns_msp;
    r->value[4] = stage;
    p->address = address; p->value = value; p->store = store;
    p->user = user; p->observation = (uint32_t)o; p->armed = denied;
    __asm__ volatile("msr control_ns, %0; dsb; isb" :: "r"(user) : "memory");
    uint32_t actual = ns_access(address, value, store, o);
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr\nmrs %2, control_ns\nmrs %3, msp_ns"
                     : "=r"(control), "=r"(ipsr), "=r"(ns_control), "=r"(ns_msp));
    if (control || ipsr || ns_control != user || ns_msp != 0x20070000 - CORE * 0x1000 ||
        p->armed || r->faults != before + denied || o[0] != user || o[1] ||
        o[2] != ns_msp || actual != (store ? 0 : denied ? 0x6d10e953 : value) ||
        o[3] != actual) { fail(); }
    r->value[0]++; r->value[denied ? 2 : 1]++; r->value[3] |= 1u << (stage - 1);
}
void main(void)
{
    unsigned core = CORE, first = core * 8;
    uint32_t nsu = 0x50000000 + (first + 4) * 64, nsp = nsu + 64, su = nsp + 64;
    uint32_t sec = 0x50000480 + (first + 4) * 4, spare = sec - 4;
    uint32_t base = 0x20004000 + core * 0x1000;
    volatile Result *r = result();
    uint32_t control, ipsr;
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) { ((volatile uint32_t *)r)[k] = 0; }
    r->core = core; r->case_id = 86; r->guard0 = 0x13579bdf; r->guard1 = 0x2468ace0;
    for (unsigned k = 0; k < 60; k++) { observations()[k] = 0; }
    REG(0x200023fc + core * 0x200) = 0x13579bdf;
    REG(0x200024f0 + core * 0x200) = 0x2468ace0;
    REG(0x200027e0 + core * 8) = 0; REG(0x200027e4 + core * 8) = 0;
    probe()->armed = 0;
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
        REG(0x40060044) = 0xacce00ff;
        __asm__ volatile("dmb" ::: "memory"); SYNC = 1;
        __asm__ volatile("dsb" ::: "memory");
    } else {
        while (!SYNC || !READY(0)) { __asm__ volatile("yield"); }
        __asm__ volatile("dmb" ::: "memory");
    }
    if (REG(0x50000500) || REG(0x50000400) || REG(nsu) || REG(nsp) || REG(su)) { fail(); }
    REG(spare) = 0;
    for (unsigned k = 0; k < 4; k++) {
        uint32_t ch = nsu + k * 64;
        if (REG(sec + k * 4) != 3) { fail(); }
        REG(sec + k * 4) = k; REG(ch) = base + k * 0x100;
        REG(ch + 16) = 0x007e0000 | (first + 4 + k) << 13;
    }
    access(1, 0, 0, sec + 12, 7, REFERENCE_MODE == 2);
    access(2, 0, 0, nsp, base + 0x100, REFERENCE_MODE == 1);
    access(3, 0, 1, nsp, base + 0x500, 0);
    access(4, 0, 0, su, 0, 1);
    access(5, 1, 0, sec + 12, 7, 0);
    access(6, 1, 0, nsu, base, 0);
    access(7, 1, 1, nsu, base + 0x400, 0);
    access(8, 1, 0, nsp, 0, REFERENCE_MODE == 4 ? 0 : 1);
    access(9, 1, 1, nsp, base + 0x600, 1);
    access(10, 1, 1, spare, 1, REFERENCE_MODE == 3 ? 0 : 1);
    __asm__ volatile("msr control_ns, %0; isb" :: "r"(0) : "memory");
    if (r->faults != 4 || r->value[3] != 1023 ||
        REG(nsu) != base + 0x400 || REG(nsp) != base + 0x500 || REG(su) != base + 0x200 ||
        REG(su + 64) != base + 0x300 || REG(spare) ||
        REG(sec) != 4 || REG(sec + 4) != 5 || REG(sec + 8) != 6 || REG(sec + 12) != 7 ||
        REG(0x50000400) || REG(0xe000ed2c) || REG(0xe002ed28) ||
        REG(0x200023fc + core * 0x200) != 0x13579bdf ||
        REG(0x200024f0 + core * 0x200) != 0x2468ace0 ||
        REG(0x200027e0 + core * 8) || REG(0x200027e4 + core * 8)) { fail(); }
    for (unsigned k = 0; k < 16; k++) {
        if (REG(0x5000000c + k * 64) & 0x04000001) { fail(); }
    }
    r->value[5] = REG(nsu); r->value[6] = REG(nsp); r->value[7] = REG(spare);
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
