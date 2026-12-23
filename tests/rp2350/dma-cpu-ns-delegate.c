/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Release8 12.6.6.3/Table1300: actual NS CPU MPU P delegation. */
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
static volatile Result *result(void) { return (volatile Result *)(0x20001000 + CORE * 0x100); }
static volatile Probe *probe(void) { return (volatile Probe *)(0x20001300 + CORE * 0x40); }
static volatile uint32_t *observations(void) { return (volatile uint32_t *)(0x20002400 + CORE * 0x200); }
extern uint32_t ns_access(uint32_t, uint32_t, unsigned, volatile uint32_t *);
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
        control || ns_control != 1 || p->user != 1 ||
        (uint32_t)frame != top - 32 || stage < 3 || stage > 4 ||
        p->observation != (uint32_t)(observations() + (stage - 1) * 6) ||
        r->cfsr != 0x8200 || r->sfsr || REG(0xe000ed2c) ||
        REG(0xe002ed28) || REG(0xe002ed2c) || r->bfar != p->address) { fail(); }
    volatile uint32_t *o = (volatile uint32_t *)p->observation;
    uint32_t pc = p->store ? (uint32_t)&ns_store_instruction : (uint32_t)&ns_load_instruction;
    if (o[0] != 1 || o[1] || o[2] != top ||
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
static void access(unsigned stage, unsigned user, unsigned store, uint32_t value, unsigned denied)
{
    volatile Result *r = result();
    volatile Probe *p = probe();
    volatile uint32_t *o = observations() + (stage - 1) * 6;
    uint32_t address = 0x50000508 + CORE * 8;
    uint32_t before = r->faults, control, ipsr, ns_control, ns_msp;
    r->value[4] = stage;
    p->address = address; p->value = value; p->store = store;
    p->user = user; p->observation = (uint32_t)o; p->armed = denied;
    __asm__ volatile("msr control_ns, %0; dsb; isb" :: "r"(user) : "memory");
    uint32_t actual = ns_access(address, value, store, o);
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr\nmrs %2, control_ns\nmrs %3, msp_ns"
                     : "=r"(control), "=r"(ipsr), "=r"(ns_control), "=r"(ns_msp));
    if (control || ipsr || ns_control != user || ns_msp != 0x20070000 - CORE * 0x1000 ||
        p->armed || r->faults != before + denied || o[0] != user || o[1] || o[2] != ns_msp ||
        actual != (store ? 0 : denied ? 0x6d10e953 : value) || o[3] != actual ||
        REG(0x50000400) || REG(0x50000500)) { fail(); }
    unsigned flags = stage < 5 ? 3 : 1;
    if (REFERENCE_MODE == 1 && stage == 1) { flags = 1; }
    if (REFERENCE_MODE == 3 && stage == 5) { flags = 3; }
    for (unsigned k = 0; k < 8; k++) {
        uint32_t payload = 0x20006000 + CORE * 0x400;
        if (REG(0x50000504 + k * 8) != (k == CORE ? payload : 0) ||
            REG(0x50000508 + k * 8) != (k == CORE ? payload | flags : 0)) { fail(); }
    }
    r->value[0]++; r->value[3] |= 1u << (stage - 1);
}
static void transfer(unsigned stage, unsigned level, uint32_t expected, unsigned denied)
{
    unsigned n = CORE * 8 + level;
    uint32_t ch = 0x50000000 + n * 64, bit = 1u << n;
    uint32_t ctrl = 0x007e0059 | n << 13;
    uint32_t source = 0x20006000 + CORE * 0x400;
    uint32_t dest = 0x20005000 + CORE * 0x400;
    result()->value[4] = stage;
    REG(ch + 16) = (ctrl & ~1u) | 0x60000000;
    REG(ch) = source; REG(ch + 4) = dest; REG(ch + 8) = 1;
    REG(dest) = 0x9381a7c5;
    __asm__ volatile("dmb" ::: "memory"); REG(ch + 12) = ctrl;
    while (REG(ch + 12) & 0x04000000) { __asm__ volatile("yield"); }
    __asm__ volatile("dmb" ::: "memory");
    if (REG(ch + 12) != (ctrl | (denied ? 0xc0000000 : 0)) ||
        REG(0x50000400) != bit || REG(0x50000480 + n * 4) != (level | 4) ||
        REG(dest) != (denied ? 0x9381a7c5 : expected)) { fail(); }
    if (!denied && (REG(ch + 8) || REG(ch) != source + 4 || REG(ch + 4) != dest + 4)) { fail(); }
    for (unsigned k = 0; k < 8; k++) {
        if (REG(source + k * 4) != (k ? 0x74a159c3 + CORE * 0x10001 + k * 0x10203 : expected)) { fail(); }
    }
    if (REG(source - 4) != 0x739ca5e1 || REG(source + 32) != 0x468bd207 ||
        REG(dest - 4) != 0x5f198c3d || REG(dest + 4) != 0x2a67b095) { fail(); }
    REG(ch + 16) = (ctrl & ~1u) | 0x60000000;
    REG(0x50000400) = bit;
    if (REG(0x50000400)) { fail(); }
    result()->value[denied ? 2 : 1]++; result()->value[7]++;
}
void main(void)
{
    unsigned core = CORE;
    uint32_t payload = 0x20006000 + core * 0x400, dest = 0x20005000 + core * 0x400;
    uint32_t lar = 0x50000508 + core * 8;
    volatile Result *r = result();
    uint32_t control, ipsr;
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) { ((volatile uint32_t *)r)[k] = 0; }
    r->core = core; r->case_id = 93; r->guard0 = 0x13579bdf; r->guard1 = 0x2468ace0;
    for (unsigned k = 0; k < 36; k++) { observations()[k] = 0; }
    REG(0x200023fc + core * 0x200) = 0x13579bdf;
    REG(0x20002490 + core * 0x200) = 0x2468ace0;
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
    REG(0x50000480 + core * 32) = 0; REG(0x50000484 + core * 32) = 1;
    REG(payload - 4) = 0x739ca5e1; REG(payload + 32) = 0x468bd207;
    REG(dest - 4) = 0x5f198c3d; REG(dest + 4) = 0x2a67b095;
    for (unsigned k = 0; k < 8; k++) { REG(payload + k * 4) = 0x74a159c3 + core * 0x10001 + k * 0x10203; }
    REG(lar - 4) = payload; REG(lar) = payload | 1;
    transfer(10, 0, 0x74a159c3 + core * 0x10001, 0);
    access(1, 0, 1, payload | 3, 0);
    access(2, 0, 0, payload | 3, 0);
    REG(payload) = 0x29e76b41 ^ (core * 0x10001);
    transfer(11, 1, REG(payload), 0);
    access(3, 1, 1, payload | 1, REFERENCE_MODE == 2 ? 0 : 1);
    access(4, 1, 0, 0, 1);
    transfer(12, 0, REG(payload), REFERENCE_MODE == 4 ? 0 : 1);
    access(5, 0, 1, payload | 1, 0);
    access(6, 0, 0, payload | 1, 0);
    REG(payload) = 0xb35c97e1 ^ (core * 0x10001);
    transfer(13, 0, REG(payload), 0);
    __asm__ volatile("msr control_ns, %0; isb" :: "r"(0) : "memory");
    if (r->value[0] != 6 || r->value[1] != 3 || r->value[2] != 1 ||
        r->value[3] != 63 || r->value[7] != 4 || r->faults != 2 || REG(0x50000400) ||
        REG(0x50000464) || REG(0x200023fc + core * 0x200) != 0x13579bdf ||
        REG(0x20002490 + core * 0x200) != 0x2468ace0 ||
        REG(0x200027e0 + core * 8) || REG(0x200027e4 + core * 8)) { fail(); }
    r->value[5] = REG(dest); r->value[6] = REG(lar);
    REG(lar) = 0; REG(lar - 4) = 0;
    for (unsigned k = 0; k < 16; k++) {
        if (REG(0x5000000c + k * 64) & 0x04000001) { fail(); }
    }
    for (unsigned k = 0; k < 8; k++) {
        if (REG(0x50000504 + k * 8) || REG(0x50000508 + k * 8)) { fail(); }
    }
    if (REG(0x50000500)) { fail(); }
    __asm__ volatile("dmb" ::: "memory"); READY(core) = 1;
    __asm__ volatile("dsb" ::: "memory");
    while (!READY(0) || !READY(1)) { __asm__ volatile("yield"); }
    if (!core) { REG(0x40060044) = 0xacce00fc; }
    r->cfsr = REG(0xe000ed28); r->sfsr = REG(0xe000ede4);
    if (r->cfsr || r->sfsr || REG(0xe000ed2c) || REG(0xe002ed28) || REG(0xe002ed2c)) { fail(); }
    r->done = 0x434f4d50;
    __asm__ volatile("dmb; sev\n.global completed_thread_stop\n"
                     "completed_thread_stop: 1: wfe\nb.w 1b" ::: "memory");
    __builtin_unreachable();
}
