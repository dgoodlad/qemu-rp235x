/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define CPACR REG(0xe000ed88)
#define CORE REG(0xd0000000)

typedef struct Result {
    uint32_t done, core, case_id, guard0, value[8];
    uint32_t faults, exception, cfsr, sfsr, bfar, guard1;
} Result;

extern void probe_dcp(void), probe_dcp_add(void), probe_dcp_write(void);
extern void probe_dcp_unpack(void), probe_dcp5(void);
extern void probe_dcp_sp(void), probe_dcp_read_sp0(void), probe_dcp_read_sp1(void);
extern void probe_dcp_write_sp0(void), probe_dcp_write_sp1(void);
extern void probe_dcp_y_sp(void), probe_dcp5_sp(void);
extern uint64_t probe_ns_dcp(void);

static volatile Result *result(void)
{
    return (volatile Result *)(0x20001000 + CORE * 256);
}

void record_fault(uint32_t *frame, uint32_t exception)
{
    static void (*const probes[])(void) = {
        probe_dcp, probe_dcp, probe_dcp, probe_dcp_add, probe_dcp_write,
        probe_dcp_unpack, probe_dcp5, probe_dcp_sp, probe_dcp_read_sp0,
        probe_dcp_read_sp1, probe_dcp_write_sp0, probe_dcp_write_sp1,
        probe_dcp_y_sp, probe_dcp5_sp,
    };
    volatile Result *r = result();
    uint32_t pc = r->faults < sizeof(probes) / sizeof(probes[0]) ?
                  (uint32_t)probes[r->faults] : 0;
    uint32_t status = r->faults < 7 ? 0x80000 : 0x10000;

    r->faults++;
    r->exception = exception;
    r->cfsr = REG(0xe000ed28);
    r->sfsr = REG(0xe000ede4);
    r->bfar = REG(0xe000ed38);
    if (r->faults > 14 || exception != 6 || frame[6] != (pc & ~1u) ||
        r->cfsr != status || r->sfsr || r->bfar) {
        r->guard0 = 0;
        r->done = 0x434f4d50;
        for (;;) {
            __asm__ volatile("wfe");
        }
    }
    __asm__ volatile("msr control, %0; isb" :: "r"(0) : "memory");
    REG(0xe000ed28) = r->cfsr;
    frame[6] += 4;
}

void main(void)
{
    volatile Result *r = result();
    uint32_t core = CORE, n, again, lo, hi;
    uint32_t a = 0x13c79a5e + core, b = 0xe6b24108 ^ core;
    uint32_t c = 0x8d32f705 + core, d = 0x49a06cbe ^ core;
    volatile uint32_t *ready = (volatile uint32_t *)0x20001240;

    for (unsigned i = 0; i < 18; i++) {
        ((volatile uint32_t *)r)[i] = 0;
    }
    r->core = core;
    r->case_id = 54;
    r->guard0 = 0x13579bdf;
    r->guard1 = 0x2468ace0;
    REG(0xe000ed24) = 0x40000;
    CPACR = 0;
    __asm__ volatile("dsb; isb" ::: "memory");
    probe_dcp(); /* Disabled CP4 must not execute. */
    CPACR = 0xf00;
    __asm__ volatile("dsb; isb" ::: "memory");
    __asm__ volatile("mcrr p4, #0, %0, %1, c0" :: "r"(a), "r"(b));
    __asm__ volatile("mcrr p5, #0, %0, %1, c0" :: "r"(c), "r"(d));
    ready[core] = 1;
    __asm__ volatile("dmb; sev" ::: "memory");
    while (!ready[core ^ 1]) {
        __asm__ volatile("wfe");
    }
    __asm__ volatile("mrrc2 p4, #0, %0, %1, c8" : "=r"(lo), "=r"(hi));
    r->value[0] = lo;
    r->value[1] = hi;
    if (lo != a || hi != b) {
        r->guard0 = 0;
    }
    __asm__ volatile("mrc2 p4, #0, %0, c0, c0, #1" : "=r"(n));
    __asm__ volatile("mrc2 p4, #0, %0, c0, c0, #1" : "=r"(again));
    if (!(n & again & 0x80000000)) {
        r->guard0 = 0;
    }
    CPACR = 0xd00; /* CP4 privileged only; CP5 stays enabled. */
    __asm__ volatile("dsb; isb; msr control, %0; isb" :: "r"(1) : "memory");
    probe_dcp(); /* Handler restores Thread privilege. */
    CPACR = 0xe00; /* Reserved CP4 permission encoding must also deny. */
    __asm__ volatile("dsb; isb" ::: "memory");
    probe_dcp();
    CPACR = 0xf00;
    __asm__ volatile("dsb; isb" ::: "memory");
    probe_dcp_add();
    probe_dcp_write();
    probe_dcp_unpack();
    CPACR = 0x300; /* A denied CP5 consume must leave the NS bank engaged. */
    __asm__ volatile("dsb; isb" ::: "memory");
    probe_dcp5();
    CPACR = 0xf00;
    __asm__ volatile("dsb; isb" ::: "memory");
    uint32_t sp_before, sp_after;
    __asm__ volatile("mov %0, sp" : "=r"(sp_before));
    probe_dcp_sp();
    probe_dcp_read_sp0();
    probe_dcp_read_sp1();
    probe_dcp_write_sp0();
    probe_dcp_write_sp1();
    probe_dcp_y_sp();
    probe_dcp5_sp();
    __asm__ volatile("mov %0, sp" : "=r"(sp_after));
    if (sp_before != sp_after) {
        r->guard0 = 0;
    }
    /* Rejected transfers must not replace X/Y or consume either bank. */
    __asm__ volatile("mrrc2 p4, #0, %0, %1, c8" : "=r"(lo), "=r"(hi));
    if (lo != a || hi != b) {
        r->guard0 = 0;
    }
    __asm__ volatile("mrrc2 p4, #0, %0, %1, c9" : "=r"(lo), "=r"(hi));
    if (lo || hi) {
        r->guard0 = 0;
    }
    __asm__ volatile("mrc2 p4, #0, %0, c0, c0, #1" : "=r"(n));
    __asm__ volatile("mrc2 p5, #0, %0, c0, c0, #1" : "=r"(again));
    if (!(n & again & 0x80000000)) {
        r->guard0 = 0;
    }
    __asm__ volatile("mrc p4, #0, %0, c0, c0, #1" : "=r"(n));
    __asm__ volatile("mrc2 p4, #0, %0, c0, c0, #1" : "=r"(n));
    __asm__ volatile("mrc2 p5, #0, %0, c0, c0, #1" : "=r"(again));
    if ((n & 0x80000000) || !(again & 0x80000000)) {
        r->guard0 = 0;
    }
    /* The NS CP4 call must see the bank previously selected by Secure CP5. */
    REG(0xe002ed88) = 0x300;
    REG(0xe000ed8c) = 1u << 4;
    __asm__ volatile("dsb; isb" ::: "memory");
    uint64_t ns = probe_ns_dcp();
    r->value[2] = ns;
    r->value[3] = ns >> 32;
    __asm__ volatile("mrrc2 p5, #0, %0, %1, c8" : "=r"(lo), "=r"(hi));
    r->value[4] = lo;
    r->value[5] = hi;
    if (ns != (c | (uint64_t)d << 32) || lo != 0x7326a9e1 || hi != 0x5e913c47) {
        r->guard0 = 0;
    }
    /* RXMD preserves engaged like PXMD; RYMD consumes, PYMD preserves. */
    __asm__ volatile("mcrr p4, #0, %0, %1, c0" :: "r"(a), "r"(b));
    __asm__ volatile("mcrr p4, #0, %0, %1, c1" :: "r"(c), "r"(d));
    __asm__ volatile("mrrc p4, #0, %0, %1, c8" : "=r"(lo), "=r"(hi));
    if (lo != a || hi != b) {
        r->guard0 = 0;
    }
    __asm__ volatile("mrrc2 p4, #0, %0, %1, c9" : "=r"(lo), "=r"(hi));
    __asm__ volatile("mrc2 p4, #0, pc, c0, c0, #1; mrs %0, apsr"
                     : "=r"(n) :: "cc");
    r->value[6] = n & 0x80000000;
    if (lo != c || hi != d || !(n & 0x80000000)) {
        r->guard0 = 0;
    }
    __asm__ volatile("mrrc p4, #0, %0, %1, c9" : "=r"(lo), "=r"(hi));
    __asm__ volatile("mrc2 p4, #0, %0, c0, c0, #1" : "=r"(n));
    r->value[7] = n & 0x80000000;
    if (lo != c || hi != d || r->value[7] || r->faults != 14) {
        r->guard0 = 0;
    }
    __asm__ volatile("dmb" ::: "memory");
    r->done = 0x434f4d50;
    __asm__ volatile("dmb; sev" ::: "memory");
    for (;;) {
        __asm__ volatile("wfe");
    }
}
