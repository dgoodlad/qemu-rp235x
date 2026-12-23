/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define PHASE REG(0x20001250)
#define BOOTS ((volatile uint32_t *)0x20001240)
#define READY ((volatile uint32_t *)0x20001260)

typedef struct Result {
    uint32_t done, core, case_id, guard0;
    uint32_t value[8];
    uint32_t faults, exception, cfsr, sfsr, bfar, guard1;
} Result;

static volatile Result *result(void)
{
    return (volatile Result *)(0x20001000 + CORE * 0x100);
}

extern uint32_t probe_rcp(void);

static void publish(void)
{
    __asm__ volatile("dmb; sev" ::: "memory");
}

static void reset(void)
{
    __asm__ volatile("dsb" ::: "memory");
    REG(0xe000ed0c) = 0x05fa0004;
    __asm__ volatile("dsb" ::: "memory");
    for (;;) {
        __asm__ volatile("wfe");
    }
}

void record_fault(uint32_t *frame, uint32_t exception)
{
    volatile Result *r = result();

    (void)frame;
    r->faults++;
    r->exception = exception;
    r->cfsr = REG(0xe000ed28);
    r->sfsr = REG(0xe000ede4);
    r->bfar = REG(0xe000ed38);
    if (r->faults != 1 || exception != 2 || r->cfsr || r->sfsr || r->bfar) {
        r->guard0 = 0;
    }
#if CASE == 55
    if (CORE) {
        READY[1] = 0x55;
        publish();
    } else {
        while (READY[1] != 0x55) {
            __asm__ volatile("wfe");
        }
        /* Recover the stalled peer first; watchdog reset must leave this
         * core's exception context and all shared state intact.
         */
        REG(0x40018008) = 1u << 24;
        REG(0x400d800c) = 0x7326a9e1;
        REG(0x40108034) = 12;
        REG(0x40108030) = 1;
        REG(0x400d8004) = 100;
        REG(0x400da000) = 1u << 30;
        while (READY[1] != 3) {
            __asm__ volatile("wfe");
        }
        if (BOOTS[0] != 1 || BOOTS[1] != 2 || REG(0x400d8008) != 1) {
            r->guard0 = 0;
        }
        REG(0x40018008) = 1u << 23;
        REG(0x400d8004) = 100;
    }
    /* The timeout is external to this CPU: no AIRCR instruction is needed
     * after the RCP port stalls, and the abandoned frame never returns.
     */
    probe_rcp();
    r->guard0 = 0;
    for (;;) {
        __asm__ volatile("wfe");
    }
#else
    /* Do not issue another RCP instruction: that would stall even in NMI.
     * Core1 retains its fault while core0 resets, then requests its own reset.
     */
    if (CORE) {
        while (PHASE != 2) {
            __asm__ volatile("wfe");
        }
    }
    reset();
#endif
}

void main(void)
{
    volatile Result *r = result();
    unsigned core = CORE;
    uint32_t boot = ++BOOTS[core];
    uint32_t canary;

    if (boot > 2) {
        for (;;) {
            __asm__ volatile("wfe");
        }
    }
    REG(0xe000ed88) = 3 << 14;
    __asm__ volatile("dsb; isb" ::: "memory");
    if (boot == 1) {
        for (unsigned i = 0; i < sizeof(*r) / 4; i++) {
            ((volatile uint32_t *)r)[i] = 0;
        }
        r->core = core;
        r->case_id = CASE;
        r->guard0 = 0x13579bdf;
        r->guard1 = 0x2468ace0;
        r->value[0] = probe_rcp();
        READY[core] = 1;
        publish();
        if (!core) {
            while (READY[1] != 1) {
                __asm__ volatile("wfe");
            }
            __asm__ volatile("mcrr p7, #8, %0, %1, c0" ::
                "r"(0x9abcdef0), "r"(0x12345678));
            __asm__ volatile("mcrr2 p7, #8, %0, %1, c1" ::
                "r"(0x0fedcba9), "r"(0x87654321));
            PHASE = 1;
            publish();
        } else {
            while (PHASE != 1) {
                __asm__ volatile("wfe");
            }
        }
        r->value[1] = probe_rcp();
        __asm__ volatile("mrc2 p7, #0, %0, c10, c6, #1" : "=r"(canary));
        r->value[2] = canary;
        READY[core] = 2;
        publish();
        if (!core) {
            while (READY[1] != 2) {
                __asm__ volatile("wfe");
            }
            /* Duplicate initialization faults both cores, not a CPU exception. */
            __asm__ volatile("mcrr p7, #8, %0, %1, c0" ::
                "r"(0x9abcdef0), "r"(0x12345678));
        }
        for (;;) {
            __asm__ volatile("wfe");
        }
    }
    /* Persistent NMI observations must survive the local reset. */
    r->value[3] = probe_rcp();
#if CASE == 55
    if (BOOTS[core ^ 1] != (core ? 1 : 2) ||
        REG(0x400d8008) != 1 || REG(0x400d800c) != 0x7326a9e1 ||
        REG(0x40018008) != (1u << (core + 23))) {
        r->guard0 = 0;
    }
#endif
    READY[core] = 3;
    publish();
    if (!core) {
        if (BOOTS[1] != (CASE == 55 ? 2 : 1) || r->faults != 1) {
            r->guard0 = 0;
        }
        PHASE = 2;
        publish();
        while (READY[1] != 3) {
            __asm__ volatile("wfe");
        }
        /* Swap the public salts: stale valid state must not satisfy the oracle. */
        __asm__ volatile("mcrr p7, #8, %0, %1, c0" ::
            "r"(0x0fedcba9), "r"(0x87654321));
        __asm__ volatile("mcrr2 p7, #8, %0, %1, c1" ::
            "r"(0x9abcdef0), "r"(0x12345678));
        PHASE = 3;
        publish();
    } else {
        while (PHASE != 3) {
            __asm__ volatile("wfe");
        }
    }
    r->value[4] = probe_rcp();
    __asm__ volatile("mrc2 p7, #0, %0, c10, c6, #1" : "=r"(canary));
    r->value[5] = canary;
    r->value[6] = BOOTS[core];
    r->value[7] = BOOTS[core ^ 1];
    publish();
    r->done = 0x434f4d50;
    publish();
    for (;;) {
        __asm__ volatile("wfe");
    }
}
