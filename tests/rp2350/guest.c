/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define ACCESS REG(0x400600a0)
#define CPACR REG(0xe000ed88)
#define CFSR REG(0xe000ed28)
#define SFSR REG(0xe000ede4)
#define SYNC REG(0x20001200)
#define SHCSR REG(0xe000ed24)
#define ROM_PROBE (CASE == 7 ? 0x5000u : 0x7d00u)

/* Fixed public mailbox; no debugger breakpoints/semihosting required. */
typedef struct Result {
    uint32_t done, core, case_id, guard0;
    uint32_t value[8];
    uint32_t faults, exception, cfsr, sfsr, bfar, guard1;
} Result;

static volatile Result *result(void)
{
    return (volatile Result *)(0x20001000 + CORE * 0x100);
}

extern uint32_t probe_load(uint32_t);
extern void probe_store(uint32_t, uint32_t);
extern uint32_t probe_rcp(void);
extern uint32_t probe_rcp_flags(void);
extern void probe_panic(void);
extern uint32_t probe_cp6(void);
extern void probe_fetch(uint32_t);
extern void fetch_resume(void);
extern uint32_t ns_probe_load(uint32_t);
extern void ns_probe_store(uint32_t, uint32_t);
extern void probe_rcp_status_sp(void), probe_rcp_canary_sp(void);
extern void probe_rcp_salt_sp0(void), probe_rcp_salt_sp1(void);

#if CASE == 42
void record_dma_irq(void)
{
    volatile uint32_t *irq = (volatile uint32_t *)(0x20001240 + CORE * 16);
    uint32_t exception;

    __asm__ volatile("mrs %0, ipsr" : "=r"(exception));
    uint32_t address = 0x5000040c + (exception - 26) * 16;
    uint32_t status = REG(address);

    if (exception != 26 + CORE + irq[0] * 2 || status != (1u << CORE)) {
        result()->guard0 = 0;
    }
    irq[1] |= status;
    irq[2] = exception;
    REG(address) = status;
    __asm__ volatile("dsb" ::: "memory");
    irq[0]++;
    __asm__ volatile("dmb; sev" ::: "memory");
}
#elif CASE == 43
void record_timer_irq(void)
{
    volatile uint32_t *irq = (volatile uint32_t *)(0x20001240 + CORE * 16);
    uint32_t exception;
    uint32_t own = 5u << CORE;

    __asm__ volatile("mrs %0, ipsr" : "=r"(exception));
    uint32_t expected = irq[0] < 2 ? 1u << (CORE + irq[0] * 2) : 0;
    uint32_t status = REG(0x400b0048) & own;

    if (exception != 16 + CORE + irq[0] * 2 || status != expected) {
        result()->guard0 = 0;
    }
    irq[1] |= status;
    irq[2] = exception;
    REG(0x400b003c) = status;
    __asm__ volatile("dsb" ::: "memory");
    irq[0]++;
    __asm__ volatile("dmb; sev" ::: "memory");
}
#endif

void record_fault(uint32_t *frame, uint32_t exception)
{
    volatile Result *r = result();

    if (CASE == 52 && exception == 11) {
        /* Test supervisor call only restores Thread privilege for inspection. */
        __asm__ volatile("msr control, %0; isb" :: "r"(0) : "memory");
        return;
    }
    r->faults++;
    r->exception = exception;
    r->cfsr = CFSR;
    r->sfsr = SFSR;
    /* Release8 Table220: BFAR.ADDRESS is UNKNOWN unless BFSR.BFARVALID.
     * The public field is a valid address or canonical0, not raw UNKNOWN. */
    r->bfar = (r->cfsr & 0x8000) ? REG(0xe000ed38) : 0;
    if (CASE == 62) {
        static void (*const probes[])(void) = {
            probe_rcp_status_sp, probe_rcp_canary_sp,
            probe_rcp_salt_sp0, probe_rcp_salt_sp1,
        };
        uint32_t pc = r->faults <= 4 ? (uint32_t)probes[r->faults - 1] : 0;

        if (r->faults > 4 || exception != 6 || frame[6] != (pc & ~1u) ||
            r->cfsr != 0x10000 || r->sfsr || r->bfar) {
            r->guard0 = 0;
        }
        frame[6] += 4;
        frame[0] = 0;
        CFSR = CFSR;
        SFSR = SFSR;
        return;
    }
    if (CASE == 52 || CASE == 53) {
        volatile uint32_t *probe = (volatile uint32_t *)(0x20001280 + CORE * 16);
        uint32_t expected_pc = CASE == 53 ?
            (probe[1] ? (uint32_t)ns_probe_store : (uint32_t)ns_probe_load) :
            (probe[1] ? (uint32_t)probe_store : (uint32_t)probe_load);

        if (probe[2] != 1 || exception != 5 || frame[6] != (expected_pc & ~1u) ||
            r->cfsr != 0x8200 || r->sfsr || r->bfar != probe[0]) {
            r->guard0 = 0;
        }
        frame[6] += 2;
        frame[0] = 0;
        CFSR = CFSR;
        SFSR = SFSR;
        return;
    }
    if ((CASE == 9 || CASE == 10) && exception == 2) {
        __asm__ volatile("dmb" ::: "memory");
        r->done = 0x434f4d50;
        __asm__ volatile("dmb; sev" ::: "memory");
        probe_rcp(); /* A faulted RCP port must stall, even inside NMI. */
        r->value[7] = 0xdead;
        for (;;) {
            __asm__ volatile("wfe");
        }
    }
    /* Sticky failure: a later correct fault cannot erase an earlier mismatch. */
    uint32_t pc = frame[6];
    uint32_t expected_pc = (uint32_t)probe_load & ~1u;
    unsigned expected_exception = 5, expected_count = 1;
    uint32_t expected_cfsr = 0x8200, expected_sfsr = 0;
    uint32_t expected_bfar = 0x40070fe0;

    if (CASE == 45) {
        uint32_t target = 0x20080080 + CORE * 0x1000;

        expected_count = 3;
        expected_exception = 4;
        expected_cfsr = r->faults == 2 ? 1 : 0x82;
        expected_bfar = 0;
        expected_pc = r->faults == 2 ? target :
                      (r->faults == 1 ? (uint32_t)probe_store :
                                       (uint32_t)probe_load) & ~1u;
        if (r->faults != 2) {
            r->value[5] = REG(0xe000ed34);
            if (r->value[5] != target + 4) {
                r->guard0 = 0;
            }
        }
    } else if (CASE == 44) {
        expected_count = 8;
        expected_pc = (r->faults & 1 ? (uint32_t)probe_load :
                                      (uint32_t)probe_store) & ~1u;
        expected_bfar = r->faults <= 2 ? 0x8000 :
                        r->faults <= 4 ? 0xd000 :
                        r->faults <= 6 ? 0x20082000 : 0x21000000;
    } else if (CASE == 41) {
        expected_count = 2;
        expected_pc = (r->faults == 1 ? (uint32_t)probe_store :
                                       (uint32_t)probe_load) & ~1u;
        expected_bfar = 0x50000448 + CORE * 4;
    } else if (CASE == 36) {
        expected_count = 3;
        expected_pc = (r->faults == 2 ? (uint32_t)probe_store :
                                       (uint32_t)probe_load) & ~1u;
        expected_bfar = 0x20080004 + CORE * 0x1000;
    } else if (CASE == 37) {
        expected_pc = 0x20080000 + CORE * 0x1000;
        expected_cfsr = 0x100;
        expected_bfar = 0;
    } else if (CASE == 2) {
        expected_pc = (uint32_t)(r->faults == 1 ? probe_rcp : probe_cp6) & ~1u;
        expected_exception = 6;
        expected_count = 2;
        expected_cfsr = 0x80000;
        expected_bfar = 0;
    } else if (CASE == 3 || CASE == 7) {
        expected_pc = ROM_PROBE;
        expected_exception = 7;
        expected_count = 2;
        expected_cfsr = 0;
        expected_sfsr = 0x10;
        expected_bfar = 0;
    } else if (CASE == 14 || CASE == 27) {
        expected_pc = CASE == 14 ? 0x400e0000 : 0x50100100 + CORE * 0x100;
        expected_cfsr = 0x100; /* CFSR.BFSR.IBUSERR, not MPU IACCVIOL. */
        expected_bfar = 0;
    } else if (CASE == 15) {
        expected_count = 2;
        expected_pc = (r->faults == 1 ? (uint32_t)probe_load :
                                       (uint32_t)probe_store) & ~1u;
        expected_bfar = r->faults == 1 ? 0x400d8008 : 0x400d8004;
    } else if (CASE == 30) {
        uint32_t base = 0x14000000 + CORE * 0x400000;
        uint32_t reg = 0x400d0034 + CORE * 4;

        expected_count = 9;
        expected_pc = (r->faults == 3 || r->faults == 5 ? (uint32_t)probe_store :
                                       (uint32_t)probe_load) & ~1u;
        expected_bfar = r->faults == 2 ? 0x400d0018 :
                        r->faults == 5 ? 0x400d0004 :
                        r->faults == 6 || r->faults == 9 ? reg :
                        r->faults == 7 || r->faults == 8 ? base - 0x4000000 : base;
    } else if (CASE == 16) {
        expected_count = 3;
        expected_pc = (r->faults < 3 ? (uint32_t)probe_store :
                                     (uint32_t)probe_load) & ~1u;
        expected_bfar = r->faults == 1 ? 0x400100ac : 0x400100b0;
    } else if (CASE == 17) {
        expected_count = 2;
        expected_pc = (r->faults == 1 ? (uint32_t)probe_store :
                                      (uint32_t)probe_load) & ~1u;
        expected_bfar = r->faults == 1 ? 0x4002300c : 0x4002000c;
    } else if (CASE == 18) {
        expected_count = CORE == 0 ? 2 : 1;
        expected_pc = (CORE == 0 && r->faults == 1 ?
                       (uint32_t)probe_store : (uint32_t)probe_load) & ~1u;
        expected_bfar = CORE == 1 ? 0x400f8000 :
                        r->faults == 1 ? 0x400f012c : 0x400f0104;
    } else if (CASE == 22) {
        uint32_t base = CORE ? 0x40040000 : 0x40038000;

        expected_count = 4;
        expected_pc = (r->faults == 1 ? (uint32_t)probe_store :
                                       (uint32_t)probe_load) & ~1u;
        expected_bfar = base + (r->faults == 1 ? 0x2004 :
                               r->faults == 2 ? (CORE ? 0x1c : 0xc4) : 4);
    } else if (CASE == 23) {
        uint32_t base = 0x40108000 + CORE * 12;

        expected_count = 4;
        expected_pc = (r->faults < 3 ? (uint32_t)probe_store :
                                       (uint32_t)probe_load) & ~1u;
        expected_bfar = base + (r->faults == 2 ? 4 : r->faults == 3 ? 8 : 0);
    } else if (CASE == 24) {
        expected_count = 4;
        expected_pc = (r->faults == 2 ? (uint32_t)probe_store :
                                       (uint32_t)probe_load) & ~1u;
        expected_bfar = r->faults == 1 ? 0x400b002c :
                        r->faults == 2 ? 0x400b0038 :
                        r->faults == 3 ? 0x400b1028 : 0x400b0028;
    } else if (CASE == 26) {
        expected_count = 6;
        expected_pc = (r->faults == 2 ? (uint32_t)probe_store :
                                       (uint32_t)probe_load) & ~1u;
        expected_bfar = r->faults == 3 ? 0x50110000 :
                        r->faults == 4 ? 0x50101000 : 0x50100100 + CORE * 0x100;
    } else if (CASE == 25) {
        uint32_t base = CORE ? 0x40030000 : 0x40028000;

        expected_count = 4;
        expected_pc = (r->faults == 1 ? (uint32_t)probe_store :
                                       (uint32_t)probe_load) & ~1u;
        expected_bfar = base + (r->faults == 2 ? (CORE ? 0 : 0x180) :
                                (CORE ? 0x14 : 4));
    } else if (CASE == 19) {
        expected_count = CORE == 0 ? 8 : 3;
        expected_pc = (CORE == 0 && r->faults >= 3 ?
                       (uint32_t)probe_store : (uint32_t)probe_load) & ~1u;
        expected_bfar = CORE == 1 ?
                        (r->faults == 1 ? 0x40000000 :
                         r->faults == 2 ? 0x40000014 : 0x40018004) :
                        r->faults == 1 ? 0x40138000 :
                        r->faults == 2 ? 0x40134000 :
                        r->faults == 3 ? 0x40130000 :
                        r->faults == 4 ? 0x40120100 :
                        r->faults == 5 ? 0x4001a004 :
                        r->faults == 6 ? 0x40100038 :
                        r->faults == 7 ? 0x40102088 : 0x4010208c;
    }
    if ((CASE >= 8 && CASE <= 13) || CASE == 5 || CASE == 20 ||
        r->faults > expected_count || pc != expected_pc ||
        exception != expected_exception || r->cfsr != expected_cfsr ||
        r->sfsr != expected_sfsr || r->bfar != expected_bfar) {
        r->guard0 = 0;
        if (CASE == 3 || CASE == 7 || CASE == 14 || CASE == 27 ||
            CASE == 37 || CASE == 41 || CASE == 42 || CASE == 45) {
            /* Only matched probes may return: fetch recovery needs a saved LR,
             * and a fixed halfword skip cannot recover arbitrary instructions.
             * Branch locally: ld 2.44 cannot infer Thumb state from the global
             * stop PC. Keep both labels on one line (GCC estimates asm size by
             * line count) and the wide branch to preserve guest layout.
             */
            __asm__ volatile(".global unexpected_fault_stop\n"
                             "unexpected_fault_stop: 1: wfe\n"
                             "b.w 1b" ::: "memory");
            __builtin_unreachable();
        }
    }
    if (exception == 7 || CASE == 14 || CASE == 27 || CASE == 37 ||
        (CASE == 45 && pc == 0x20080080 + CORE * 0x1000)) {
        frame[6] = (uint32_t)fetch_resume;
    } else {
        /* Only these explicit 16-bit LDR/STR / 32-bit MRC probes recover. */
        frame[6] += exception == 6 ? 4 : 2;
    }
    frame[0] = 0;
    CFSR = CFSR;
    SFSR = SFSR;
}

void main(void)
{
    volatile Result *r = result();
    unsigned i;

    for (i = 0; i < sizeof(*r) / 4; i++) {
        ((volatile uint32_t *)r)[i] = 0;
    }
    r->core = CORE;
    r->case_id = CASE;
    r->guard0 = 0x13579bdf;
    r->guard1 = 0x2468ace0;
    SHCSR = (1 << 16) | (1 << 17) | (1 << 18) | (1 << 19);
    if (CASE == 65 || CASE == 66) {
        uint32_t core = CORE;
        unsigned n = core ? 15 : 0;
        uint32_t channel = 0x50000000 + n * 64;
        uint32_t source = CASE == 66 ? 0x20004000 + core * 64 :
                                      0x20080040 + core * 0x1000;
        uint32_t dest = CASE == 66 ? 0x20080040 + core * 0x1000 :
                                    0x20010000 + core * 0x10000;
        uint32_t policy = 0x4006003c + core * 4;
        uint32_t ctrl = 0x007e0459 | (n << 13);
        unsigned words = CASE == 66 ? 512 : 4096;
        unsigned copied = 0;

        if (!core) {
            REG(0x40023000) = 4;
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (!SYNC) {
                __asm__ volatile("wfe");
            }
        }
        REG(policy) = 0xacce00ff;
        for (unsigned k = 0; k < 4; k++) {
            REG(source + k * 4) = 0x31a90000 + core * 0x101 + k * 0x10203;
        }
        REG(dest - 4) = 0x5a96c30d;
        REG(dest + words * 4) = 0x5a96c30d;
        for (unsigned k = 0; k < words; k++) {
            REG(dest + k * 4) = 0xc37e519a;
        }
        REG(channel) = source;
        REG(channel + 4) = dest;
        REG(channel + 8) = words;
        __asm__ volatile("dmb" ::: "memory");
        REG(channel + 12) = ctrl;
        while (REG(channel + 8) == words && (REG(channel + 12) & (1u << 26))) {
            __asm__ volatile("nop");
        }
        uint32_t remaining = REG(channel + 8);
        r->value[0] = remaining > 0 && remaining < words &&
                      !!(REG(channel + 12) & (1u << 26));
        /* Change only this bank's DMA-master permission during progress.
         * CPU access remains permitted; no pause or fixed beat is imposed.
         */
        REG(policy) = 0xacce00bf;
        __asm__ volatile("dsb" ::: "memory");
        r->value[4] = REG(policy);
        r->value[1] = REG(CASE == 66 ? dest - 4 : source);
        while (REG(channel + 12) & (1u << 26)) {
            __asm__ volatile("nop");
        }
        __asm__ volatile("dsb" ::: "memory");
        r->value[2] = REG(channel + 12);
        /* A bus error suppresses later reads/writes, but already accepted
         * accesses may drain. Do not compare approximate error pointers,
         * remaining count, an exact copied prefix or the first denied beat.
         */
        for (unsigned k = 0; k < words; k++) {
            uint32_t observed = REG(dest + k * 4);
            uint32_t expected = 0x31a90000 + core * 0x101 + (k & 3) * 0x10203;

            if (observed != 0xc37e519a) {
                copied++;
                if (observed != expected) {
                    r->guard0 = 0;
                }
            }
        }
        r->value[3] = copied > 0 && copied < words;
        /* BUSY0 before changing memory or clearing the latched error. */
        REG(policy) = 0xacce00ff;
        for (unsigned k = 0; k < words; k++) {
            REG(dest + k * 4) = 0xc37e519a;
        }
        REG(channel) = source;
        REG(channel + 4) = dest;
        REG(channel + 8) = words;
        __asm__ volatile("dmb" ::: "memory");
        /* W1C the owning error (WRITE_ERROR66 / READ_ERROR65) and trigger. */
        REG(channel + 12) = ctrl | (1u << (CASE == 66 ? 29 : 30));
        while (REG(channel + 12) & (1u << 26)) {
            __asm__ volatile("nop");
        }
        __asm__ volatile("dsb" ::: "memory");
        r->value[6] = REG(channel + 8);
        r->value[7] = REG(dest + (words - 1) * 4);
        for (unsigned k = 0; k < words; k++) {
            if (REG(dest + k * 4) != 0x31a90000 + core * 0x101 + (k & 3) * 0x10203) {
                r->value[5]++;
            }
        }
        if (REG(channel + 12) != ctrl || REG(policy) != 0xff ||
            REG(dest - 4) != 0x5a96c30d || REG(dest + words * 4) != 0x5a96c30d ||
            REG(0x50000480 + n * 4) != 7) {
            r->guard0 = 0;
        }
        for (unsigned k = 0; k < 4; k++) {
            if (REG(source + k * 4) != 0x31a90000 + core * 0x101 + k * 0x10203) {
                r->guard0 = 0;
            }
        }
        REG(channel + 16) = ctrl & ~1u;
    } else if (CASE == 64) {
        uint32_t core = CORE;
        unsigned n = core ? 15 : 0;
        uint32_t channel = 0x50000000 + n * 64;
        uint32_t source = 0x20004000 + core * 64;
        uint32_t dest = 0x20010000 + core * 0x10000;
        uint32_t ctrl = 0x007e0459 | (n << 13);
        unsigned copied = 0;

        if (!core) {
            REG(0x40023000) = 4;
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (!SYNC) {
                __asm__ volatile("wfe");
            }
        }
        for (unsigned k = 0; k < 4; k++) {
            REG(source + k * 4) = 0x31a90000 + core * 0x101 + k * 0x10203;
        }
        REG(dest - 4) = 0x5a96c30d;
        REG(dest + 16384) = 0x5a96c30d;
        for (unsigned k = 0; k < 4096; k++) {
            REG(dest + k * 4) = 0xc37e519a;
        }
        REG(channel) = source;
        REG(channel + 4) = dest;
        REG(channel + 8) = 4096;
        __asm__ volatile("dmb" ::: "memory");
        REG(channel + 12) = ctrl;
        while (REG(channel + 8) == 4096 && (REG(channel + 12) & (1u << 26))) {
            __asm__ volatile("nop");
        }
        uint32_t remaining = REG(channel + 8);
        r->value[0] = remaining > 0 && remaining < 4096 &&
                      !!(REG(channel + 12) & (1u << 26));
        /* E5: remove EN and chaining before abort, through a non-triggering
         * alias. Do not assume ABORT or BUSY clears immediately, or discard
         * in-flight writes. The two cores own separate self-chained channels.
         */
        REG(channel + 16) = ctrl & ~1u;
        __asm__ volatile("dsb" ::: "memory");
        REG(0x50000464) = 1u << n;
        while ((REG(0x50000464) & (1u << n)) ||
               (REG(channel + 12) & (1u << 26))) {
            __asm__ volatile("nop");
        }
        __asm__ volatile("dsb" ::: "memory");
        r->value[2] = REG(0x50000464) & (1u << n);
        r->value[3] = REG(channel + 12);
        r->value[4] = REG(channel + 8);
        for (unsigned k = 0; k < 4096; k++) {
            uint32_t observed = REG(dest + k * 4);
            uint32_t expected = 0x31a90000 + core * 0x101 + (k & 3) * 0x10203;

            /* Any number of valid in-flight writes may drain. No fixed
             * count/prefix/instantaneous-abort assumption is an oracle.
             */
            if (observed != 0xc37e519a) {
                copied++;
                if (observed != expected) {
                    r->value[5]++;
                }
            }
        }
        r->value[1] = copied > 0 && copied < 4096;
        if (REG(dest - 4) != 0x5a96c30d ||
            REG(dest + 16384) != 0x5a96c30d ||
            REG(0x50000480 + n * 4) != 7) {
            r->guard0 = 0;
        }
        for (unsigned k = 0; k < 4096; k++) {
            REG(dest + k * 4) = 0x6e2b974d + core;
        }
        __asm__ volatile("dsb" ::: "memory");
        for (unsigned k = 0; k < 256; k++) {
            __asm__ volatile("nop");
        }
        for (unsigned k = 0; k < 4096; k++) {
            if (REG(dest + k * 4) != 0x6e2b974d + core) {
                r->value[6]++;
            }
        }
        /* Restart only after both quiescence checks and memory inspection. */
        REG(0x50000400) = 1u << n;
        REG(channel) = source + 8;
        REG(channel + 4) = dest;
        REG(channel + 8) = 1;
        REG(channel + 12) = 0x007e0059 | (n << 13);
        while (REG(channel + 12) & (1u << 26)) {
            __asm__ volatile("nop");
        }
        r->value[7] = REG(dest);
        if (REG(channel + 8) || REG(dest + 4) != 0x6e2b974d + core ||
            REG(dest - 4) != 0x5a96c30d || REG(dest + 16384) != 0x5a96c30d) {
            r->guard0 = 0;
        }
        for (unsigned k = 0; k < 4; k++) {
            if (REG(source + k * 4) != 0x31a90000 + core * 0x101 + k * 0x10203) {
                r->guard0 = 0;
            }
        }
        REG(channel + 16) = 0x007e0058 | (n << 13);
    } else if (CASE == 63) {
        uint32_t core = CORE;
        uint32_t own = 0x5555u << core;

        if (!core) {
            REG(0x40023000) = 4;
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (!SYNC) {
                __asm__ volatile("wfe");
            }
        }
        /* Two disjoint eight-channel chains cover every channel window.
         * Arm via non-triggering AL1_CTRL; only the first channel is started.
         * Six words from offset12 cross a16-byte ring twice, distinguishing
         * the wrapped pointer from the unwrapped one and an aligned start.
         */
        for (unsigned write_ring = 0; write_ring < 2; write_ring++) {
            REG(0x50000400) = own;
            for (unsigned n = core; n < 16; n += 2) {
                uint32_t channel = 0x50000000 + n * 64;
                uint32_t source = 0x20004000 + n * 64;
                uint32_t dest = 0x20005000 + n * 64;
                unsigned chain = n < 14 ? n + 2 : n;

                REG(source - 4) = 0x5a96c30d;
                REG(dest - 4) = 0x5a96c30d;
                for (unsigned k = 0; k < 8; k++) {
                    REG(source + k * 4) = 0x31a90000 + n * 0x101 +
                                          k * 0x10203 + write_ring * 0x10000000;
                    REG(dest + k * 4) = 0xc37e519a;
                }
                REG(channel) = source + (write_ring ? 0 : 12);
                REG(channel + 4) = dest + (write_ring ? 12 : 0);
                REG(channel + 8) = 6;
                REG(channel + 16) = 0x007e0459 | (write_ring << 12) |
                                    (chain << 13);
            }
            __asm__ volatile("dmb" ::: "memory");
            REG(0x50000450) = 1u << core; /* MULTI_CHAN_TRIGGER, not CPU copies. */
            while ((REG(0x50000400) & own) != own) {
                __asm__ volatile("nop");
            }
            r->value[4 + write_ring] = REG(0x50000400) & own;
            for (unsigned n = core; n < 16; n += 2) {
                uint32_t channel = 0x50000000 + n * 64;
                uint32_t source = 0x20004000 + n * 64;
                uint32_t dest = 0x20005000 + n * 64;
                unsigned chain = n < 14 ? n + 2 : n;
                uint32_t ctrl = 0x007e0459 | (write_ring << 12) | (chain << 13);

                if (REG(channel) != source + (write_ring ? 24 : 4) ||
                    REG(channel + 4) != dest + (write_ring ? 4 : 24) ||
                    REG(channel + 8) || REG(channel + 12) != ctrl ||
                    REG(0x50000804 + n * 64) != 6 ||
                    REG(0x50000480 + n * 4) != 7 ||
                    REG(source - 4) != 0x5a96c30d ||
                    REG(dest - 4) != 0x5a96c30d) {
                    r->guard0 = 0;
                }
                for (unsigned k = 0; k < 8; k++) {
                    /* Read ring: source indices3,0,1,2,3,0.
                     * Write ring: final slots0..3 hold source5,2,3,4.
                     * Every other destination word must remain untouched.
                     */
                    unsigned index = write_ring ? (k == 0 ? 5 : k + 1) :
                                                  ((k + 3) & 3);
                    uint32_t expected = k < (write_ring ? 4 : 6) ?
                        0x31a90000 + n * 0x101 + index * 0x10203 +
                        write_ring * 0x10000000 : 0xc37e519a;

                    if (REG(dest + k * 4) != expected ||
                        REG(source + k * 4) != 0x31a90000 + n * 0x101 +
                            k * 0x10203 + write_ring * 0x10000000) {
                        r->value[7]++;
                        r->guard0 = 0;
                    }
                }
                if (!write_ring && n == core) {
                    r->value[0] = REG(dest);
                }
                if (n == 14 + core) {
                    if (write_ring) {
                        r->value[2] = REG(dest);
                        r->value[3] = REG(dest + 12);
                    } else {
                        r->value[1] = REG(dest + 20);
                    }
                }
                /* Disarm without triggering/W1C and break the chain. */
                REG(channel + 16) = (ctrl & ~0x1e001u) | (n << 13);
            }
        }
        r->value[6] = REG(0x50000400) & own;
    } else if (CASE == 62) {
        uint32_t sp_before, sp_after;

        CPACR = 3u << 14;
        __asm__ volatile("dsb; isb" ::: "memory");
        r->value[0] = probe_rcp();
        __asm__ volatile("mov %0, sp" : "=r"(sp_before));
        probe_rcp_status_sp();
        probe_rcp_canary_sp();
        probe_rcp_salt_sp0();
        probe_rcp_salt_sp1();
        __asm__ volatile("mov %0, sp" : "=r"(sp_after));
        r->value[1] = probe_rcp();
        r->value[2] = sp_before == sp_after;
        r->value[3] = CPACR;
        if (r->value[0] != 0x00c300c3 || r->value[1] != 0x00c300c3 ||
            !r->value[2] || r->faults != 4) {
            r->guard0 = 0;
        }
    } else if (CASE == 52 || CASE == 53) {
#if CASE == 53
        static const uint8_t profiles[] = {0xff, 0xf8, 0xfa, 0xfb,
                                           0xf1, 0xef, 0xdf, 0};
        /* Literal NSP/NSU masks: NSU requires NSP. */
        static const uint8_t allowed[2][8] = {
            {3, 0, 1, 3, 0, 0, 3, 0},
            {3, 0, 1, 3, 0, 3, 0, 0},
        };
#else
        static const uint8_t profiles[] = {0xff, 0xf8, 0xfc, 0xf4,
                                           0xf1, 0xef, 0xdf, 0};
        /* Literal SP/SU masks: SU requires SP, independently of its own bit. */
        static const uint8_t allowed[2][8] = {
            {3, 1, 3, 0, 0, 0, 3, 0},
            {3, 1, 3, 0, 0, 3, 0, 0},
        };
#endif
        uint32_t core = CORE;
        volatile uint32_t *probe = (volatile uint32_t *)(0x20001280 + core * 16);

        if (core) {
            while (SYNC != 1) {
                __asm__ volatile("wfe");
            }
        }
        /* Serialize shared endpoint policy, but use separate scratch canaries. */
        for (unsigned target = 0; target < 2; target++) {
            uint32_t address = (target ? 0x401000b0 : 0x400d800c) + core * 8;
            uint32_t policy = target ? 0x400600b0 : 0x400600d8;

            for (unsigned profile = 0; profile < 8; profile++) {
                uint32_t expected = 0x5a9137c0 + target * 256 + profile * 16 + core;

                REG(policy) = 0xacce00ff;
                REG(address) = expected;
                REG(address + 4) = 0x7326a9e1 + core;
                REG(policy) = 0xacce0000 | profiles[profile];
                for (unsigned user = 0; user < 2; user++) {
                    for (unsigned step = 0; step < 12; step++) {
                        /* Warm the same context/address, tighten, then reopen.
                         * The selected policy is restored after inspection.
                         */
                        unsigned alias = step / 3, phase = step % 3;
                        uint32_t access = phase == 1 ? profiles[profile] : 0xff;
                        unsigned denied = phase == 1 &&
                            !(allowed[core][profile] & (1u << user));
                        unsigned write_denied = denied || (CASE == 53 && target);
                        uint32_t value, before;
                        uint32_t payload = 0x963ac15e ^ alias * 0x10101 ^ user * 0x10000;

                        REG(policy) = 0xacce0000 | access;
                        __asm__ volatile("dsb; isb" ::: "memory");
                        probe[0] = address + alias * 0x1000;
                        probe[1] = 0;
                        probe[2] = denied;
                        before = r->faults;
                        if (CASE == 53) {
                            __asm__ volatile("msr control_ns, %0; isb" :: "r"(user) : "memory");
                        } else {
                            __asm__ volatile("msr control, %0; isb" :: "r"(user) : "memory");
                        }
                        value = probe_load(probe[0]);
                        if (CASE == 52) {
                            __asm__ volatile("svc #0" ::: "memory");
                        }
                        r->value[0]++;
                        r->value[2] += denied;
                        /* Inspect with full endpoint access, then restore policy. */
                        REG(policy) = 0xacce00ff;
                        if (value != (denied ? 0 : expected) ||
                            r->faults != before + denied || REG(address) != expected ||
                            REG(address + 4) != 0x7326a9e1 + core) {
                            r->guard0 = 0;
                        }
                        REG(policy) = 0xacce0000 | access;
                        __asm__ volatile("dsb; isb" ::: "memory");
                        probe[1] = 1;
                        probe[2] = write_denied;
                        before = r->faults;
                        if (CASE == 53) {
                            __asm__ volatile("msr control_ns, %0; isb" :: "r"(user) : "memory");
                        } else {
                            __asm__ volatile("msr control, %0; isb" :: "r"(user) : "memory");
                        }
                        probe_store(probe[0], payload);
                        if (CASE == 52) {
                            __asm__ volatile("svc #0" ::: "memory");
                        }
                        r->value[1]++;
                        r->value[3] += write_denied;
                        if (!write_denied) {
                            expected = alias == 0 ? payload :
                                       alias == 1 ? expected ^ payload :
                                       alias == 2 ? expected | payload : expected & ~payload;
                        }
                        REG(policy) = 0xacce00ff;
                        if (r->faults != before + write_denied || REG(address) != expected ||
                            REG(address + 4) != 0x7326a9e1 + core) {
                            r->guard0 = 0;
                        }
                        r->value[4] += 2;
                    }
                }
            }
            REG(policy) = 0xacce00ff;
        }
        r->value[5] = 2;
        if (CASE == 53) {
            r->value[6] = REG(0xe002ed28);
            __asm__ volatile("mrs %0, control_ns" : "=r"(r->value[7]));
        }
        SYNC = core ? 2 : 1;
        __asm__ volatile("dmb; sev" ::: "memory");
    } else if (CASE == 51) {
        uint32_t core = CORE;
        uint32_t channel = 0x50000000 + core * 64;
        uint32_t timer = 0x50000440 + core * 4;
        volatile uint8_t *source = (volatile uint8_t *)(0x20005000 + core * 128);
        volatile uint8_t *dest = (volatile uint8_t *)(0x20006000 + core * 128);

        if (!core) {
            REG(0x40023000) = 4;
            REG(0x500004d0) = 0x3c3; /* Timers0/1 visible to NSU channels. */
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (!SYNC) {
                __asm__ volatile("wfe");
            }
        }
        REG(0x50000480 + core * 4) = 0; /* Actual NSU DMA, Secure CPU setup. */
        for (unsigned round = 0; round < 3; round++) {
            unsigned width = 1u << round;
            uint32_t ctrl = 0x00760051 + core * 0x22000 + (round << 2);

            REG(timer) = 0;
            REG(0x50000800 + core * 64) = 0;
            REG(0x50000400) = 1u << core;
            for (unsigned j = 0; j < 64; j++) {
                source[j] = 0x31 + core * 47 + round * 13 + j * 7;
                dest[j] = 0xa5;
            }
            __asm__ volatile("dmb" ::: "memory");
            REG(channel) = (uint32_t)source;
            REG(channel + 4) = (uint32_t)dest;
            REG(channel + 8) = 7;
            REG(channel + 12) = ctrl;
            REG(timer) = 0x00010200; /* Spaced requests, not a time oracle. */
            while (REG(channel + 8) > 5) {
                __asm__ volatile("nop");
            }
            REG(channel + 16) = ctrl & ~1u; /* Nontriggering alias pauses EN. */
            REG(timer) = 0;
            __asm__ volatile("dmb" ::: "memory");
            if (REG(channel + 8) != 5 ||
                REG(channel + 12) != ((ctrl & ~1u) | (1u << 26)) ||
                (REG(0x50000400) & (1u << core))) {
                r->guard0 = 0;
            }
            for (unsigned j = 0; j < 64; j++) {
                uint8_t old = 0x31 + core * 47 + round * 13 + j * 7;

                if (dest[j] != (j < 2 * width ? old : 0xa5)) {
                    r->guard0 = 0;
                }
                /* Rewrite even the consumed prefix: DMA must not copy it twice. */
                source[j] = old ^ 0x96;
            }
            __asm__ volatile("dmb" ::: "memory");
            REG(timer) = 0x00010001;
            REG(channel + 16) = ctrl;
            while (REG(channel + 12) & (1u << 26)) {
                __asm__ volatile("nop");
            }
            __asm__ volatile("dmb" ::: "memory");
            if (REG(channel + 8) || REG(channel + 12) != ctrl ||
                !(REG(0x50000400) & (1u << core))) {
                r->guard0 = 0;
            }
            for (unsigned j = 0; j < 64; j++) {
                uint8_t old = 0x31 + core * 47 + round * 13 + j * 7;
                uint8_t expected = j < 2 * width ? old :
                                   j < 7 * width ? old ^ 0x96 : 0xa5;

                if (dest[j] != expected || source[j] != (old ^ 0x96)) {
                    r->guard0 = 0;
                }
            }
            r->value[round] = 7 * width;
            REG(timer) = 0;
            REG(0x50000400) = 1u << core;
        }
        for (unsigned write = 0; write < 2; write++) {
            uint32_t ctrl = 0x00760059 + core * 0x22000;
            uint32_t bar = 0x50000504 + core * 8;
            uint32_t protected = write ? (uint32_t)dest : (uint32_t)source;
            uint32_t error = write ? 0xa0000000 : 0xc0000000;

            REG(0x50000800 + core * 64) = 0;
            for (unsigned j = 0; j < 64; j++) {
                source[j] = 0x63 + core * 43 + write * 17 + j * 11;
                dest[j] = 0xa5;
            }
            __asm__ volatile("dmb" ::: "memory");
            REG(channel) = (uint32_t)source;
            REG(channel + 4) = (uint32_t)dest;
            REG(channel + 8) = 7;
            REG(channel + 12) = ctrl;
            REG(timer) = 0x00010200;
            while (REG(channel + 8) > 5) {
                __asm__ volatile("nop");
            }
            REG(channel + 16) = ctrl & ~1u;
            REG(timer) = 0;
            if (REG(channel + 8) != 5) {
                r->guard0 = 0;
            }
            REG(bar) = protected;
            REG(bar + 4) = protected | 7; /* SP-only32-byte region. */
            __asm__ volatile("dsb" ::: "memory");
            REG(timer) = 0x00010001;
            REG(channel + 16) = ctrl;
            while (REG(channel + 12) & (1u << 26)) {
                __asm__ volatile("nop");
            }
            if (REG(channel + 8) != 5 || REG(channel + 12) != (ctrl | error) ||
                !(REG(0x50000400) & (1u << core))) {
                r->guard0 = 0;
            }
            for (unsigned j = 0; j < 64; j++) {
                uint8_t input = 0x63 + core * 43 + write * 17 + j * 11;

                if (source[j] != input || dest[j] != (j < 8 ? input : 0xa5)) {
                    r->guard0 = 0;
                }
            }
            REG(bar + 4) = 0;
            REG(0x50000400) = 1u << core;
            REG(0x50000450) = 1u << core; /* Error still blocks retrigger. */
            for (unsigned j = 0; j < 512; j++) {
                __asm__ volatile("nop");
            }
            if (REG(channel + 8) != 5 || REG(channel + 12) != (ctrl | error) ||
                (REG(0x50000400) & (1u << core))) {
                r->guard0 = 0;
            }
            REG(channel) = (uint32_t)source + 8;
            REG(channel + 4) = (uint32_t)dest + 8;
            REG(channel + 8) = 5;
            REG(channel + 12) = ctrl | error;
            while (REG(channel + 12) & (1u << 26)) {
                __asm__ volatile("nop");
            }
            if (REG(channel + 8) || REG(channel + 12) != ctrl) {
                r->guard0 = 0;
            }
            for (unsigned j = 0; j < 64; j++) {
                uint8_t input = 0x63 + core * 43 + write * 17 + j * 11;

                if (source[j] != input || dest[j] != (j < 28 ? input : 0xa5)) {
                    r->guard0 = 0;
                }
            }
            r->value[6]++;
            r->value[7] += 5;
            REG(timer) = 0;
            REG(0x50000400) = 1u << core;
        }
        r->value[3] = REG(channel + 8);
        r->value[4] = REG(0x50000400) & (1u << core);
        r->value[5] = REG(channel + 12);
    } else if (CASE == 48) {
        uint32_t core = CORE;
        volatile uint32_t *boots = (volatile uint32_t *)0x20001240;
        volatile uint32_t *armed = (volatile uint32_t *)0x20001250;
        uint32_t boot = ++boots[core];

        __asm__ volatile("dmb; sev" ::: "memory");
        if (boot == 1) {
            if (!core) {
                while (boots[1] != 1) {
                    __asm__ volatile("wfe");
                }
                CPACR = 3 << 14;
                __asm__ volatile("dsb; isb" ::: "memory");
                __asm__ volatile("mcrr p7, #8, %0, %1, c0" ::
                    "r"(0x9abcdef0), "r"(0x12345678));
                __asm__ volatile("mcrr2 p7, #8, %0, %1, c1" ::
                    "r"(0x0fedcba9), "r"(0x87654321));
                REG(0x40023000) = 0x800004;
                REG(0x400b0030) = 1; /* Paused shared timer canary. */
                REG(0x400b0004) = 0x1234;
                REG(0x400b0000) = 0;
                REG(0x400b0044) = 4;
                REG(0x400b0040) = 4; /* Shared IRQ2 stays high across reset. */
                REG(0x50000000) = 0x20080080;
                REG(0x50000004) = 0x20081080;
                REG(0x50000008) = 3;
                REG(0x5000000c) = 0x00760059; /* Busy, no timer requests. */
                REG(0x400d800c) = 0x7326a9e1;
                REG(0x400da000) = 0x80000000; /* REASON=FORCE, WDSEL=0. */
                ACCESS = 0xacce00f8;
            } else {
                while (SYNC != 1) {
                    __asm__ volatile("wfe");
                }
            }
            CPACR = 0x00f0c000;
            REG(0xe000ed94) = 5; /* MPU enabled, privileged default map. */
            REG(0xe000e100) = 1u << 16;
            REG(0xe000e014) = 123;
            REG(0xe000e010) = 5;
            __asm__ volatile("dsb; isb" ::: "memory");
            /* Core 0 seeded both salts, then its own reset cleared both, so
             * core 1 must already see an invalid salt here. */
            armed[core] = CPACR == 0x00f0c000 && REG(0xe000ed94) == 5 &&
                          REG(0xe000e100) == (1u << 16) &&
                          (REG(0xe000e010) & 7) == 5 &&
                          probe_rcp() == (core ? 0x00c300c3 : 0xa500a500);
            __asm__ volatile("dsb" ::: "memory");
            REG(0xe000ed0c) = 0x05fa0004;
            __asm__ volatile("dsb" ::: "memory");
            for (;;) {
                __asm__ volatile("wfe");
            }
        }
        if (boot != 2 || armed[core] != 1 || (!core && boots[1] != 1) ||
            (core && boots[0] != 2)) {
            r->guard0 = 0;
        }
        r->value[0] = boot;
        r->value[2] = REG(0xe000ed94) | REG(0xe000e100) |
                       REG(0xe000e010) | CPACR;
        r->value[3] = ACCESS;
        r->value[4] = REG(0x400b0028);
        r->value[5] = REG(0x5000000c);
        r->value[6] = REG(0x400d800c);
        r->value[7] = REG(0x400d8008);
        CPACR = 3 << 14;
        __asm__ volatile("dsb; isb" ::: "memory");
        if (probe_rcp() != 0x00c300c3 || REG(0x50000008) != 3 ||
            REG(0xe000e200) != 4 || REG(0x400b0048) != 4) {
            r->guard0 = 0;
        }
        CPACR = 0;
        if (!core) {
            REG(0x400da000) = 0x80000000; /* Core1 must also clear a fresh FORCE. */
        }
        SYNC = core ? 2 : 1;
        __asm__ volatile("dmb; sev" ::: "memory");
        if (!core) {
            while (SYNC != 2) {
                __asm__ volatile("wfe");
            }
        }
        r->value[1] = boots[core ^ 1];
    } else if (CASE == 45) {
        uint32_t core = CORE;
        uint32_t target = 0x20080080 + core * 0x1000;

        REG(0xe000ed38) = 0; /* MemManage must not change the BFAR canary. */
        REG(target) = 0x47702069 + core; /* MOVS r0,#105/106; BX lr. */
        REG(target + 4) = 0x51a7c03d + core;
        REG(target + 32) = 0x2468ace0 + core;
        __asm__ volatile("dsb; isb" ::: "memory");
        r->value[3] = ((uint32_t (*)(void))(target | 1))();
        REG(0xe000edc0) = 0xff; /* MAIR0: normal memory. */
        REG(0xe000ed98) = 0;
        REG(0xe000ed9c) = 0x20000002; /* Code/mailboxes/stacks: user RW/X. */
        REG(0xe000eda0) = 0x2007ffe1;
        REG(0xe000ed98) = 1;
        REG(0xe000ed9c) = target | 5; /* Protected32 bytes: priv RO, XN. */
        REG(0xe000eda0) = target | 1;
        REG(0xe000ed98) = 2;
        REG(0xe000ed9c) = (target + 32) | 3; /* Adjacent32 bytes: user RW/XN. */
        REG(0xe000eda0) = (target + 32) | 1;
        REG(0xe000ed94) = 5; /* ENABLE plus privileged background map. */
        __asm__ volatile("dsb; isb" ::: "memory");
        r->value[0] = probe_load(target + 4);
        probe_store(target + 4, 0xdeadbeef);
        r->value[1] = probe_load(target + 4);
        probe_fetch(target | 1); /* Privileged AP permits access: XN must deny. */
        __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
        r->value[4] = probe_load(target + 4);
        REG(target + 32) = 0x9135ac20 + core;
        r->value[2] = REG(target + 32);
        __asm__ volatile("mrs %0, control" : "=r"(r->value[6]));
    } else if (CASE == 44) {
        static const uint32_t holes[] = {
            0x8000, 0xd000, 0x20082000, 0x21000000,
        };
        uint32_t canary = 0x20080000 + CORE * 0x1000;
        uint32_t last_word = 0x20081ff8 + CORE * 4;
        uint32_t response;

        REG(canary) = 0x51c3a900 + CORE;
        REG(last_word) = 0x925af030 + CORE;
        /* NS SAU over both windows makes absent IDAU mirroring observable. */
        REG(0xe000edd8) = 0;
        REG(0xe000eddc) = 0;
        REG(0xe000ede0) = 0xffe1;
        REG(0xe000edd0) = 1;
        __asm__ volatile("dsb; isb" ::: "memory");
        r->value[1] = probe_load(0x5000);
        /* Attribution repeats every32 KiB; the ROM storage does not. */
        __asm__ volatile("tt %0, %1" : "=r"(response) : "r"(0x5000));
        r->value[2] = response & (1 << 22); /* Architectural TT Secure bit. */
        __asm__ volatile("tt %0, %1" : "=r"(response) : "r"(0xd000));
        r->value[3] = response & (1 << 22);
        for (i = 0; i < sizeof(holes) / sizeof(holes[0]); i++) {
            probe_load(holes[i]);
            probe_store(holes[i], 0xa739d25e + CORE);
        }
        r->value[0] = REG(canary);
        r->value[4] = REG(last_word);
    } else if (CASE == 43) {
        volatile uint32_t *irq = (volatile uint32_t *)(0x20001240 + CORE * 16);
        uint32_t own = 5u << CORE;

        irq[0] = irq[1] = irq[2] = 0;
        if (!CORE) {
            REG(0x40023000) = 0x800000;
            REG(0x4010801c) = 12;
            REG(0x40108018) = 1;
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (!SYNC) {
                __asm__ volatile("wfe");
            }
        }
        REG(0xe000e100) = own;
        for (unsigned round = 0; round < 2; round++) {
            uint32_t alarm = CORE + round * 2;

            REG(0x400b2040) = 1u << alarm;
            REG(0x400b0010 + alarm * 4) = REG(0x400b0028) + 1000 + CORE * 137;
            while (irq[0] != round + 1) {
                __asm__ volatile("wfe");
            }
            REG(0x400b3040) = 1u << alarm;
        }
        r->value[0] = irq[0];
        r->value[1] = irq[1];
        r->value[2] = irq[2];
        r->value[3] = REG(0x400b003c) & own;
        r->value[4] = REG(0x400b0020) & own;
        r->value[5] = REG(0x400b0040) & own;
        r->value[6] = REG(0x400b0030);
        r->value[7] = REG(0x4010801c);
    } else if (CASE == 42) {
        uint32_t channel = 0x50000000 + CORE * 64;
        uint32_t source = 0x20005000 + CORE * 64;
        uint32_t dest = 0x20006000 + CORE * 64;
        volatile uint32_t *irq = (volatile uint32_t *)(0x20001240 + CORE * 16);

        if (!CORE) {
            REG(0x40023000) = 4;
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (!SYNC) {
                __asm__ volatile("wfe");
            }
        }
        irq[0] = irq[1] = irq[2] = 0;
        REG(source) = 0x2d719ac3 + CORE;
        REG(source + 4) = 0xb63845e1 + CORE;
        REG(channel) = source;
        REG(channel + 4) = dest;
        REG(channel + 8) = 1;
        REG(0xe000e100) = (1u << (10 + CORE)) | (1u << (12 + CORE));
        for (unsigned round = 0; round < 2; round++) {
            uint32_t enable = 0x50000404 + (CORE + round * 2) * 16;

            REG(enable) = 1u << CORE;
            REG(channel + 12) = 0x007e0059 | (CORE << 13);
            while (irq[0] != round + 1) {
                __asm__ volatile("wfe");
            }
            REG(enable) = 0;
        }
        r->value[0] = REG(dest);
        r->value[1] = REG(dest + 4);
        r->value[2] = irq[0];
        r->value[3] = irq[1];
        r->value[4] = irq[2];
        r->value[5] = REG(0x50000400) & (1u << CORE);
        r->value[6] = REG(channel + 8);
        r->value[7] = REG(channel + 12);
    } else if (CASE == 41) {
        uint32_t channel = 0x50000000 + CORE * 64;
        uint32_t source = 0x20005000 + CORE * 64;
        uint32_t dest = 0x20006000 + CORE * 64;
        uint32_t timer = 0x50000440 + CORE * 4;

        if (!CORE) {
            REG(0x40023000) = 4;
            REG(0x40060044) = 0xacce00ff;
            REG(0x500004d0) = 0x3eb; /* Timers0/1 SU; timers2/3 remain SP. */
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (!SYNC) {
                __asm__ volatile("wfe");
            }
        }
        REG(source) = 0x31a9c57e + CORE;
        REG(source + 4) = 0x8d62b407 + CORE;
        REG(0x50000480 + CORE * 4) = 2;
        REG(channel) = source;
        REG(channel + 4) = dest;
        REG(channel + 8) = 2;
        r->value[0] = REG(timer);
        __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
        REG(timer) = 0x00640065;
        r->value[1] = REG(timer);
        REG(channel + 12) = 0x00760059 + CORE * 0x22000;
        while (REG(channel + 12) & (1u << 26)) {
            __asm__ volatile("nop");
        }
        r->value[2] = REG(dest);
        r->value[3] = REG(dest + 4);
        r->value[4] = REG(channel + 8);
        r->value[5] = REG(0x50000480 + CORE * 4);
        probe_store(timer + 8, 0x00010001);
        r->value[6] = probe_load(timer + 8);
        r->value[7] = REG(timer);
    } else if (CASE == 39) {
        uint32_t channel = 0x50000000 + CORE * 64;
        uint32_t source = 0x20080100 + CORE * 0x1000;
        uint32_t dest = 0x20006000 + CORE * 64;
        uint32_t policy = 0x4006003c + CORE * 4;
        uint32_t ctrl = 0x007e0059 | (CORE << 13);
        uint32_t canary = 0x400e0020 + CORE * 4;

        if (!CORE) {
            REG(0x40023000) = 4;
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (!SYNC) {
                __asm__ volatile("wfe");
            }
        }
        REG(source) = 0x13579bdf + CORE;
        REG(source + 4) = 0x2468ace0 + CORE;
        REG(canary) = 0x51a7c03d + CORE;
        REG(0x50000480 + CORE * 4) = 0; /* Real NSU bus transfers. */
        REG(channel) = source;
        REG(channel + 4) = dest;
        REG(channel + 8) = 2;
        REG(channel + 12) = ctrl;
        while (REG(channel + 12) & (1u << 26)) {
            __asm__ volatile("nop");
        }
        r->value[0] = REG(dest);
        r->value[1] = REG(dest + 4);
        r->value[2] = REG(channel + 8);
        r->value[3] = REG(0x50000480 + CORE * 4);
        REG(policy) = 0xacce00bf; /* CPU can still read, DMA cannot. */
        REG(channel) = source;
        REG(channel + 4) = dest;
        REG(channel + 12) = ctrl;
        while (REG(channel + 12) & (1u << 26)) {
            __asm__ volatile("nop");
        }
        r->value[4] = REG(channel + 12);
        r->value[7] = REG(source);
        REG(policy) = 0xacce00ff;
        REG(channel) = source;
        REG(channel + 4) = canary;
        REG(channel + 8) = 1;
        REG(channel + 12) = ctrl | (1u << 30); /* Clear read error. */
        while (REG(channel + 12) & (1u << 26)) {
            __asm__ volatile("nop");
        }
        r->value[5] = REG(channel + 12); /* NSU write to Secure BOOTRAM. */
        r->value[6] = REG(canary);
    } else if (CASE == 36) {
        uint32_t addr = 0x20080004 + CORE * 0x1000;
        uint32_t control = 0x4006003c + CORE * 4;
        volatile uint32_t *sync = (volatile uint32_t *)0x20001200;

        REG(addr) = 0x9135ac20 + CORE * 0x10203;
        r->value[0] = REG(addr);
        REG(control) = 0xacce00ff & ~(1u << (4 + CORE));
        sync[CORE] = 1;
        __asm__ volatile("dmb; sev" ::: "memory");
        while (!sync[CORE ^ 1]) {
            __asm__ volatile("wfe");
        }
        r->value[1] = probe_load(addr);
        probe_store(addr, 0xdeadbeef);
        r->value[2] = REG(addr ^ 0x1000); /* Other core remains allowed. */
        REG(control) = 0xacce00ff;
        r->value[3] = REG(addr); /* Denied store left the canary intact. */
        r->value[5] = *(volatile uint8_t *)(addr + 2);
        uint32_t rom = REG(0x7d00);
        REG(0x7d00) = 0xdeadbeef; /* Allowed ROM writes are ignored. */
        r->value[7] = REG(0x7d00) ^ rom;
        REG(control) = 0xacce00fb; /* Allow SP but deny SU. */
        r->value[6] = REG(control);
        __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
        r->value[4] = probe_load(addr);
    } else if (CASE == 37) {
        uint32_t addr = 0x20080000 + CORE * 0x1000;
        uint32_t control = 0x4006003c + CORE * 4;

        REG(0xe000ed38) = 0; /* Instruction bus errors must not update BFAR. */
        REG(addr) = 0x4770; /* BX LR in a real SRAM instruction fetch. */
        r->value[0] = REG(addr);
        probe_fetch(addr | 1);
        r->value[1] = 1;
        REG(control) = 0xacce00ff & ~(1u << (4 + CORE));
        r->value[3] = REG(control);
        probe_fetch(addr | 1); /* A warmed translation must not bypass policy. */
        r->value[2] = 2;
        REG(control) = 0xacce00ff;
        r->value[4] = REG(addr);
        probe_fetch(addr | 1);
        r->value[5] = 1;
        r->value[6] = REG(control);
    } else if (CASE == 35) {
        if (CORE == 0) {
            r->value[0] = REG(0xd000011c); /* Secure lock7. */
            r->value[1] = REG(0xd000005c);
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
            while (SYNC != 2) {
                __asm__ volatile("wfe");
            }
            r->value[2] = REG(0xd000005c);
            r->value[3] = REG(0xd000011c);
            r->value[4] = REG(0xd002011c); /* Already held in NS bank. */
            r->value[5] = REG(0xd002005c);
            SYNC = 3;
            __asm__ volatile("dmb; sev" ::: "memory");
            while (SYNC != 4) {
                __asm__ volatile("wfe");
            }
            r->value[6] = REG(0xd002011c);
            r->value[7] = REG(0xd000017c); /* Lock31's actual mask. */
        } else {
            while (SYNC != 1) {
                __asm__ volatile("wfe");
            }
            r->value[0] = REG(0xd000011c); /* Core0 owns it. */
            r->value[1] = REG(0xd002011c);
            r->value[2] = REG(0xd000005c);
            REG(0xd000011c) = 0x5a96; /* Any core/value releases. */
            r->value[3] = REG(0xd000005c);
            SYNC = 2;
            __asm__ volatile("dmb; sev" ::: "memory");
            while (SYNC != 3) {
                __asm__ volatile("wfe");
            }
            r->value[4] = REG(0xd000011c);
            r->value[5] = REG(0xd002011c);
            REG(0xd002011c) = 0;
            r->value[6] = REG(0xd002005c);
            r->value[7] = REG(0xd0000178);
            SYNC = 4;
            __asm__ volatile("dmb; sev" ::: "memory");
        }
    } else if (CASE == 32) {
        volatile uint32_t *saved = (volatile uint32_t *)(0x20001500 + CORE * 0x100);

        if (REG(0x20001400) == 0x32f1f032) {
            uint32_t reset_state = REG(0xd0000050) |
                (REG(0xd0020050) << 8) |
                (((REG(0xe000e200) >> 25) & 5) << 16);

            for (i = 0; i < sizeof(*r) / 4; i++) {
                ((volatile uint32_t *)r)[i] = saved[i];
            }
            r->value[7] = reset_state;
            goto finished;
        }
        if (CORE == 0) {
            for (i = 0; i < 4; i++) {
                REG(0xd0000054) = 0x91a50000 + i * 0x10203;
            }
            REG(0xd0000054) = 0xdeadbeef; /* Fifth word must be discarded. */
            REG(0xd0020054) = 0x6ac319e7; /* Independent Non-secure mailbox. */
            r->value[4] = REG(0xd0000050);
            r->value[5] = REG(0xd0020050);
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
            while (SYNC != 2) {
                __asm__ volatile("wfe");
            }
            for (i = 0; i < 4; i++) {
                r->value[i] = REG(0xd0000058);
            }
            (void)REG(0xd0000058);
            r->value[6] = REG(0xd0000050);
            REG(0xd0000050) = 0; /* Any value clears both error flags. */
            REG(0xe000e280) = (1 << 25) | (1 << 27);
            if (REG(0xd0000050) != 2 ||
                (REG(0xe000e200) & ((1 << 25) | (1 << 27)))) {
                r->guard0 = 0xbad;
            }
        } else {
            while (SYNC != 1) {
                __asm__ volatile("wfe");
            }
            r->value[4] = REG(0xd0000050) |
                (((REG(0xe000e200) >> 25) & 5) << 8);
            for (i = 0; i < 4; i++) {
                r->value[i] = REG(0xd0000058);
            }
            (void)REG(0xd0000058);
            r->value[6] = REG(0xd0000050);
            REG(0xd0000050) = 0;
            REG(0xe000e280) = (1 << 25) | (1 << 27);
            if ((REG(0xe000e200) & ((1 << 25) | (1 << 27))) != (1 << 27)) {
                r->guard0 = 0xbad;
            }
            r->value[5] = REG(0xd0020058);
            REG(0xe000e280) = 1 << 27;
            if (REG(0xd0000050) != 2 || REG(0xd0020050) != 2) {
                r->guard0 = 0xbad;
            }
            if (REG(0xe000e200) & ((1 << 25) | (1 << 27))) {
                r->guard0 = 0xbad;
            }
            for (i = 0; i < 4; i++) {
                REG(0xd0000054) = 0x2d780000 + i * 0x30507;
            }
            REG(0xd0000054) = 0xfeedface;
            r->value[6] |= REG(0xd0000050) << 8;
            SYNC = 2;
            __asm__ volatile("dmb; sev" ::: "memory");
        }
        for (i = 0; i < sizeof(*r) / 4; i++) {
            saved[i] = ((volatile uint32_t *)r)[i];
        }
        if (CORE == 1) {
            REG(0x20001404) = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (!REG(0x20001404)) {
                __asm__ volatile("wfe");
            }
            /* Leave messages and sticky error IRQs pending across system reset. */
            REG(0xd0000054) = 0x873a19c5;
            REG(0xd0020054) = 0x4e125db9;
            REG(0x20001400) = 0x32f1f032;
            __asm__ volatile("dsb" ::: "memory");
            /* The harness requests a QMP global reset, not core SYSRESETREQ. */
        }
        for (;;) {
            __asm__ volatile("wfe");
        }
    } else if (CASE == 30) {
        uint32_t base = 0x14000000 + CORE * 0x400000;
        uint32_t reg = 0x400d0034 + CORE * 4;

        /* Serialize shared permission changes; each core uses a distinct pane. */
        if (CORE == 1) {
            while (!SYNC) {
                __asm__ volatile("wfe");
            }
        }
        REG(0x40023000) = 0x80;
        REG(0x400d000c) = 4; /* Explicitly disable memory-transfer chaining. */
        REG(0x40030014 + CORE * 8) = 0; /* QMI SCLK / SS, not NULL. */
        r->value[5] = REG(0x40030010 + CORE * 8);
        REG(reg) = 0x10000 | CORE;
        r->value[0] = REG(base);
        r->value[1] = REG(0x1c000000);
        r->value[6] = REG(0x40030010 + CORE * 8);
        REG(reg + 0x3000) = 0x7ff0000;
        probe_load(base); /* SIZE zero rejects before any SPI transaction. */
        REG(reg + 0x2000) = 0x10000;
        r->value[2] = REG(reg);
        probe_load(0x400d0018); /* Memory-mapped writes remain unsupported. */
        probe_store(base, 0xdeadbeef);
        REG(0x400d0000) = 0x01800005; /* Serial direct mode, manual CS0. */
        probe_load(base); /* EN disconnects memory-mapped XIP. */
        probe_store(0x400d0004, 0x1200f5); /* No invented quad transport. */
        REG(0x400d0004) = 0x100003;
        REG(0x400d0004) = 0x100000;
        REG(0x400d0004) = 0x100000 | (CORE << 4);
        REG(0x400d0004) = 0x100000;
        while (REG(0x400d0000) & 2) {
        }
        REG(0x400d0004) = 0x40000;
        REG(0x400d0004) = 0x40000;
        while (REG(0x400d0000) & 2) {
        }
        r->value[7] = REG(0x400d0008);
        r->value[7] |= REG(0x400d0008) << 16;
        REG(0x400d0000) = 0x01800000;
        REG(0x400600e4) = 0xacce0000 | (0xb8 & ~(0x10 << CORE));
        probe_load(reg);
        REG(0x400600e4) = 0xacce00b8;
        base -= 0x4000000;
        (void)REG(base); /* A cache hit must still obey tightened policy. */
        REG(0x40060018) = 0xacce0000 | (0xff & ~(0x10 << CORE));
        probe_load(base);
        REG(0x40060018) = 0xacce00fb; /* CPU allowed; Secure user denied. */
        r->value[3] = REG(base);
        r->value[4] = REG(0x40060018);
        __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
        probe_load(base);
        probe_load(reg);
        if (CORE == 0) {
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
        }
    } else if (CASE == 28) {
        uint32_t ready = 0x20001204 + CORE * 4;

        r->value[0] = REG(0xd0000004);
        r->value[1] = REG(0xd0000008);
        r->value[2] = REG(0xd0020004);
        r->value[3] = REG(0xd0020008);
        REG(ready) = 1;
        __asm__ volatile("dmb; sev" ::: "memory");
        if (CORE == 0) {
            while (!REG(0x20001208)) {
                __asm__ volatile("wfe");
            }
            REG(0x4006000c) = 0x80010002; /* No password on GPIO_NSMASK. */
            REG(0x40060010) = 0x14000001;
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (!SYNC) {
                __asm__ volatile("wfe");
            }
        }
        r->value[4] = REG(0xd0020004);
        r->value[5] = REG(0xd0020008);
        REG(ready) = 2;
        __asm__ volatile("dmb; sev" ::: "memory");
        if (CORE == 0) {
            while (REG(0x20001208) != 2) {
                __asm__ volatile("wfe");
            }
            REG(0x40060008) = 0xacce0001;
            SYNC = 2;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (SYNC != 2) {
                __asm__ volatile("wfe");
            }
        }
        r->value[6] = REG(0xd0020008);
        REG(0x40060000) = 0xacce0000 | (1u << CORE);
        REG(0x40060010) = 0xffffffff;
        r->value[7] = REG(0x40060010);
    } else if (CASE == 27) {
        uint32_t base = 0x50100100 + CORE * 0x100;

        REG(0x40023000) = 0x10000000;
        REG(base) = 0x4770205a;
        REG(0xe000ed98) = 0;
        REG(0xe000ed9c) = base; /* Explicit executable MPU region. */
        REG(0xe000eda0) = base + 0x21;
        REG(0xe000ed94) = 5;
        __asm__ volatile("dsb; isb" ::: "memory");
        r->value[0] = REG(base);
        probe_fetch(base | 1);
    } else if (CASE == 26) {
        uint32_t base = 0x50100100 + CORE * 0x100;
        uint32_t ready = 0x20001204 + CORE * 4;

        probe_load(base);
        probe_store(base, 0xdeadbeef);
        REG(ready) = 1;
        __asm__ volatile("dmb; sev" ::: "memory");
        if (CORE == 0) {
            while (!REG(0x20001208)) {
                __asm__ volatile("wfe");
            }
            REG(0x40023000) = 0x10000000;
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (!SYNC) {
                __asm__ volatile("wfe");
            }
        }
        REG(base) = 0x12345678 + CORE;
        *(volatile uint8_t *)(base + 1) = 0x9a;
        *(volatile uint16_t *)(base + 2) = 0xbcde;
        r->value[0] = REG(base);
        r->value[1] = *(volatile uint8_t *)(base + 3);
        r->value[2] = *(volatile uint16_t *)base;
        r->value[3] = REG(0x40020008) & 0x10000000; /* No clk_usb ready. */
        probe_load(0x50110000); /* No USB controller registers. */
        probe_load(0x50101000); /* No SRAM atomic aliases. */
        REG(ready) = 2;
        __asm__ volatile("dmb; sev" ::: "memory");
        if (CORE == 0) {
            while (REG(0x20001208) != 2) {
                __asm__ volatile("wfe");
            }
            REG(0x40060048) = 0xacce00cc; /* Deny both CPU masters. */
            SYNC = 2;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (SYNC != 2) {
                __asm__ volatile("wfe");
            }
        }
        probe_load(base);
        REG(ready) = 3;
        __asm__ volatile("dmb; sev" ::: "memory");
        if (CORE == 0) {
            while (REG(0x20001208) != 3) {
                __asm__ volatile("wfe");
            }
            REG(0x40060048) = 0xacce00f8;
            SYNC = 3;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (SYNC != 3) {
                __asm__ volatile("wfe");
            }
        }
        r->value[4] = REG(base);
        __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
        probe_load(base);
    } else if (CASE == 25) {
        uint32_t base = CORE ? 0x40030000 : 0x40028000;
        uint32_t ctrl = base + (CORE ? 0x14 : 4);
        uint32_t access = 0x40060068 + CORE * 4;

        REG(0x40023000) = 0x40 << CORE;
        r->value[0] = REG(ctrl);
        REG(ctrl) = 0x901f; /* NULL mux; inverted zero output, forced OE low. */
        r->value[1] = REG(ctrl);
        probe_store(ctrl, 0x6002); /* Mixed override plus unsupported UART mux. */
        r->value[2] = REG(ctrl);
        probe_load(base + (CORE ? 0 : 0x180)); /* USB PHY / unmodeled register. */
        REG(access) = CORE ? 0xacce00dc : 0xacce00ec;
        probe_load(ctrl);
        REG(access) = 0xacce00fc;
        r->value[3] = REG(ctrl - 4);
        REG(access) = 0xacce00f8;
        __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
        probe_load(ctrl);
    } else if (CASE == 24) {
        if (CORE == 0) {
            REG(0x40023000) = 0x800000;
            REG(0x400b0030) = 1;
            REG(0x400b0004) = 0x87654321;
            REG(0x400b0000) = 0x12345678;
            REG(0x40060098) = 0xacce00f8;
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (!SYNC) {
                __asm__ volatile("wfe");
            }
        }
        r->value[0] = REG(0x400b0028);
        r->value[1] = REG(0x400b0024);
        r->value[2] = REG(0x400b0030);
        probe_load(0x400b002c); /* Debug-halt pause remains unsupported. */
        probe_store(0x400b0038, 1); /* No system-clock source. */
        r->value[3] = REG(0x400b0038);
        probe_load(0x400b1028); /* No atomic aliases. */
        __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
        probe_load(0x400b0028);
    } else if (CASE == 23) {
        uint32_t base = 0x40108000 + CORE * 12;

        /* Section8.5 fixes CALIB independently of the programmable tick. */
        if (REG(0xe000e01c) != 100000 || REG(0xe002e01c) != 100000) {
            r->guard0 = 0;
        }
        r->value[0] = REG(base);
        probe_store(base, 1); /* Unknown zero-cycle behavior rejected. */
        REG(base + 4) = 12 + CORE * 5;
        r->value[1] = REG(base + 4);
        REG(base) = 1;
        r->value[2] = REG(base);
        REG(0xe000e01c) = 0x5e913c47; /* Both calibration banks are read-only. */
        REG(0xe002e01c) = 0xa26d08b3;
        if (REG(0xe000e01c) != 100000 || REG(0xe002e01c) != 100000) {
            r->guard0 = 0;
        }
        probe_store(base + 4, 29); /* Stop before reconfiguration. */
        r->value[3] = REG(base + 4);
        probe_load(base + 8); /* Countdown phase not implemented. */
        REG(0xe000e014) = 3;
        REG(0xe000e018) = 0;
        REG(0xe000e010) = 1; /* Enable SysTick using its external tick. */
        /* At least load+branch per iteration: 4096 polls exceed the longest
         * four-tick period (68/12MHz) even with icount shift0 (1ns/instruction).
         * Avoid 100000 redundant MMIO polls dominating sanitizer host time.
         */
        for (i = 0; i < 4096; i++) {
            if (REG(0xe000e010) & 0x10000) {
                r->value[5] = 1;
                break;
            }
        }
        REG(0xe000e010) = 0;
        REG(base) = 0;
        r->value[4] = REG(base);
        REG(0xe000e010) = 5; /* CPU source must ignore external updates. */
        REG(base) = 1;
        REG(base) = 0;
        REG(0xe000e018) = 0; /* Clear any pre-existing COUNTFLAG. */
        for (i = 0; i < 4096; i++) {
            if (REG(0xe000e010) & 0x10000) {
                r->value[6] = 1;
                break;
            }
        }
        REG(0xe000e010) = 0;
        REG(0xe000e018) = 0;
        REG(0xe000e010) = 1; /* External source is stopped on both cores. */
        if (CORE == 1) {
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
            while (SYNC != 2) {
                __asm__ volatile("wfe");
            }
        } else {
            while (SYNC != 1) {
                __asm__ volatile("wfe");
            }
            REG(0x400e8014) = 0xaa07; /* Change only the still-running CPU clock. */
            SYNC = 2;
            __asm__ volatile("dmb; sev" ::: "memory");
        }
        /* Re-arm without changing CLKSOURCE; the stopped input stays selected. */
        REG(0xe000e010) = 0;
        REG(0xe000e018) = 0;
        REG(0xe000e010) = 1;
        for (i = 0; i < 4096; i++) {
            r->value[7] |= (REG(0xe000e010) >> 16) & 1;
        }
        REG(0xe000e010) = 0;
        if (REG(0xe000e01c) != 100000 || REG(0xe002e01c) != 100000) {
            r->guard0 = 0;
        }
        __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
        probe_load(base); /* Default TICKS policy denies unprivileged reads. */
    } else if (CASE == 22) {
        uint32_t base = CORE ? 0x40040000 : 0x40038000;
        uint32_t access = 0x40060070 + CORE * 4;

        r->value[0] = REG(base + 4);
        REG(0x40023000) = 0x200 << CORE;
        REG(base + 0x3004) = 0x100;
        r->value[1] = REG(base + 4);
        probe_store(base + 0x2004, 0x120); /* ISO plus unsupported drive. */
        r->value[2] = REG(base + 4); /* Rejected mixed change is atomic. */
        probe_load(base + (CORE ? 0x1c : 0xc4)); /* Unmodeled pin/register. */
        REG(access) = CORE ? 0xacce00dc : 0xacce00ec;
        probe_load(base + 4); /* Previously allowed core now denied. */
        REG(access) = 0xacce00fc;
        r->value[3] = REG(base + 4);
        REG(base + 0x2004) = 0x80;
        r->value[4] = REG(base + 4); /* OD SET, independent of ISO. */
        REG(base + 0x1004) = 0x80;
        r->value[5] = REG(base + 4); /* OD XOR restores the prior value. */
        REG(base + 0x1004) = 12;
        r->value[6] = REG(base + 4); /* Swap pull-down for pull-up. */
        REG(base + 0x1004) = 12;
        r->value[7] = REG(base + 4);
        REG(access) = 0xacce00f8;
        __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
        probe_load(base + 4); /* User denied independently. */
    } else if (CASE == 20) {
        CPACR = 3 << 14;
        __asm__ volatile("dsb; isb" ::: "memory");
        if (CORE == 0) {
            __asm__ volatile("mcrr2 p7, #8, %0, %1, c0" ::
                             "r"(0xabcdefff), "r"(0x00000012));
            __asm__ volatile("mcrr2 p7, #8, %0, %1, c1" ::
                             "r"(0xabcdefff), "r"(0xffffff12));
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (!SYNC) {
                __asm__ volatile("wfe");
            }
        }
        uint32_t value;
        for (i = 0; i < 3; i++) {
            __asm__ volatile("mrc2 p7, #2, %0, c0, c0, #0" : "=r"(value));
            r->value[i] = value;
        }
        __asm__ volatile("mrc2 p7, #0, %0, c5, c11, #1" : "=r"(value));
        r->value[3] = value;
        __asm__ volatile("mrc p7, #1, %0, c0, c0, #0" : "=r"(value));
        __asm__ volatile("mrc2 p7, #2, %0, c0, c0, #0" : "=r"(value));
        r->value[4] = value;
        __asm__ volatile("mrc2 p7, #0, %0, c5, c11, #1" : "=r"(value));
        r->value[5] = value; /* PRNG updates cannot alter canary salt bits. */
        __asm__ volatile("mrc p7, #2, %0, c0, c0, #0" : "=r"(value));
        r->value[6] = value; /* Random-byte itself advances only once. */
        __asm__ volatile("mrc2 p7, #2, %0, c0, c0, #0" : "=r"(value));
        r->value[7] = value;
    } else if (CASE == 19) {
        if (CORE == 0) {
            r->value[0] = REG(0x40130000);
            r->value[1] = REG(0x40130004);
            r->value[2] = REG(0x40134000);
            REG(0x40120000) = 2; /* Advance Secure page0 to inaccessible. */
            r->value[3] = REG(0x40130000); /* Unguarded: all ones, not fault. */
            probe_load(0x40138000); /* Guarded permission denial faults. */
            r->value[4] = REG(0x40120164);
            REG(0x40120128) = 0;
            probe_load(0x40134000); /* DCTRL off always faults. */
            r->value[5] = REG(0x40120164);
            REG(0x40120128) = 1;
            probe_store(0x40130000, 0xdeadbeef); /* No data-alias writes. */
            r->value[6] = REG(0x40120000);
            probe_store(0x40120100, 0x40000000); /* No SBPI programming. */
            probe_store(0x4001a004, 0x01000000); /* Real power-off unsupported. */
            r->value[7] = REG(0x40018004);
            REG(0x4010308c) = 0x5afe0040; /* Clear disabled GPIO wake enable. */
            REG(0x40103088) = 0x5afe0020; /* Clear disabled timer wake enable. */
            REG(0x40100038) = 0x5afe0000; /* All domains already powered. */
            probe_store(0x40100038, 0x5afe0010); /* No power-down request. */
            probe_store(0x40102088, 0x5afe0002); /* No timer start. */
            probe_store(0x4010208c, 0x5afe0040); /* No GPIO wake enable. */
            r->value[7] |= REG(0x40100038) | REG(0x40100088) |
                           (REG(0x4010008c) ^ 0x3f);
        } else {
            REG(0x40023000) = 0x00200000;
            r->value[0] = REG(0x40000000);
            r->value[1] = REG(0x40000004);
            r->value[2] = REG(0x40000008);
            REG(0x40060060) = 0xacce00df; /* Deny core1 only. */
            probe_load(0x40000000);
            REG(0x40060008) = 0xacce0001;
            REG(0x4001a004) = 0; /* Idempotent force-off SET only. */
            REG(0x4001b004) = 0x01ffffff; /* CLR on zero remains zero. */
            __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
            r->value[3] = REG(0x40000000); /* Secure user allowed by default. */
            r->value[4] = REG(0x40000004);
            probe_load(0x40000014); /* Unknown GITREF stays unsupported. */
            probe_load(0x40018004); /* PSM default denies unprivileged. */
        }
    } else if (CASE == 18) {
        if (CORE == 0) {
            REG(0x40023000) = 0x02000000;
            probe_store(0x400f012c, 1); /* Conditioned mode is unsupported. */
            r->value[0] = REG(0x400f012c);
            REG(0x400f0138) = 0xff;
            REG(0x400f0130) = 0;
            REG(0x400f012c) = 1;
            while (REG(0x400f01b8)) {
                __asm__ volatile("nop");
            }
            r->value[1] = REG(0x400f0110);
            r->value[2] = REG(0x400f0104);
            (void)REG(0x400f0128);
            r->value[3] = REG(0x400f0110);
            REG(0x400f012c) = 0;
            REG(0x400f010c) = 0xff;
            r->value[4] = REG(0x400f010c);
            __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
            r->value[5] = probe_load(0x400f0104);
        } else {
            REG(0x40023000) = 0x00020000;
            REG(0x400f8000) = 0x207; /* START, native big-endian words. */
            for (i = 0; i < 16; i++) {
                REG(0x400f8004) = i == 0 ? 0x61626380 : i == 15 ? 24 : 0;
            }
            while (!(REG(0x400f8000) & 4)) {
                __asm__ volatile("nop");
            }
            for (i = 0; i < 8; i++) {
                r->value[i] = REG(0x400f8008 + i * 4);
            }
            __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
            probe_load(0x400f8000);
        }
    } else if (CASE == 17) {
        uint32_t bit = CORE == 0 ? 0x02000000 : 0x00020000;

        r->value[0] = REG(0x40020000) & bit;
        REG(0x40023000) = bit;
        r->value[1] = REG(0x40021000) & bit; /* Alias reads are canonical. */
        REG(0x40021000) = bit;
        r->value[2] = REG(0x40022000) & bit;
        /* Reserved words reject, without changing RESET or supported WDSEL. */
        probe_store(0x4002300c, bit | 0x04000000);
        r->value[3] = REG(0x40020000) & bit;
        (void)probe_load(0x4002000c);
        REG(0x40022004) = bit;
        r->value[4] = REG(0x40020004) & bit;
        REG(0x40023004) = bit;
        r->value[6] = REG(0x40020008) & bit;
        REG(0x40023000) = bit;
        r->value[7] = REG(0x40020008) & bit;
        REG(0x40022000) = bit;
        __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
        r->value[5] = REG(0x40020000) & bit; /* RESETS permits Secure user. */
    } else if (CASE == 16) {
        r->value[0] = REG(0x400100ac);
        r->value[1] = REG(0x400100b0);
        REG(0x400100ac) = 0xffffffff;
        REG(0x400100b0) = 0xffffffff; /* Reserved bit must read zero. */
        REG(0x400100b0) = 0x7fffffff; /* Reserved bit need not be written. */
        probe_store(0x400100ac, 0xfffffffe);
        probe_store(0x400100b0, 0xffffffef);
        r->value[2] = REG(0x400100ac);
        r->value[3] = REG(0x400100b0);
        __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
        r->value[4] = probe_load(0x400100b0);
    } else if (CASE == 1) {
        if (CORE == 0) {
            ACCESS = 0xacce00dc; /* core0 allowed, core1 denied */
            r->value[0] = probe_load(0x40070fe0);
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
            while (REG(0x20001100) == 0) {
                __asm__ volatile("wfe");
            }
            ACCESS = 0xacce00cc; /* tighten after successful read */
            r->value[1] = probe_load(0x40070fe0);
        } else {
            while (SYNC == 0) {
                __asm__ volatile("wfe");
            }
            r->value[0] = probe_load(0x40070fe0);
        }
    } else if (CASE == 2) {
        /* Table220: BFAR is UNKNOWN with BFARVALID clear. Exercise nonzero
         * retained contents; NOCP must not turn them into an address oracle. */
        REG(0xe000ed38) = 0x62a91c53;
        CPACR = 3 << 14;
        __asm__ volatile("dsb; isb" ::: "memory");
        r->value[0] = probe_rcp();
        CPACR = 0;
        __asm__ volatile("dsb; isb" ::: "memory");
        r->value[1] = probe_rcp();
        r->value[2] = probe_cp6();
    } else if (CASE == 3 || CASE == 7) {
        REG(0xe000edd8) = 0; /* SAU region 0: entire ROM is NS */
        REG(0xe000eddc) = 0;
        REG(0xe000ede0) = 0x7fe1;
        REG(0xe000edd0) = 1;
        __asm__ volatile("dsb; isb" ::: "memory");
        r->value[0] = probe_load(ROM_PROBE);
        uint32_t response;
        __asm__ volatile("tt %0, %1" : "=r"(response) : "r"(ROM_PROBE));
        r->value[1] = response & (1 << 22); /* TT uses DATA attribution */
        probe_fetch(ROM_PROBE | 1);
        /* Repeat after the first fault with another data read. */
        r->value[2] = probe_load(ROM_PROBE);
        probe_fetch(ROM_PROBE | 1);
    } else if (CASE == 4) {
        /* Preserve core permission; reject Secure unprivileged accesses. */
        if (CORE == 0) {
            ACCESS = 0xacce00f8;
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (SYNC == 0) {
                __asm__ volatile("wfe");
            }
        }
        r->value[0] = probe_load(0x40070fe0);
        __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
        r->value[1] = probe_load(0x40070fe0);
    } else if (CASE == 15) {
        r->value[0] = REG(0x4010002c);
        r->value[1] = REG(0x400d8008);
        REG(0x400d800c + CORE * 4) = 0x51a70100 + CORE;
        r->value[2] = REG(0x400d800c + CORE * 4);
        REG(0x20001220 + CORE * 4) = 1;
        __asm__ volatile("dmb; sev" ::: "memory");
        if (CORE == 0) {
            while (REG(0x20001224) == 0) {
                __asm__ volatile("wfe");
            }
            /* No reset destinations selected: both cores continue running. */
            REG(0x40108034) = 12;
            REG(0x40108030) = 1;
            REG(0x400d8004) = 20;
            REG(0x400da000) = 0x40000000;
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (SYNC == 0) {
                __asm__ volatile("wfe");
            }
        }
        while (REG(0x400d8008) == 0) {
            __asm__ volatile("nop");
        }
        r->value[4] = REG(0x400d8008);
        r->value[5] = REG(0x400d8000) & 0xffffff; /* TIME only, not EN retention. */
        __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
        r->value[3] = probe_load(0x400d8008);
        probe_store(0x400d8004, 0x5a);
    } else if (CASE == 14) {
        REG(0x400e0000) = 0x4770205a; /* MOVS r0,#0x5a; BX lr. */
        REG(0xe000ed98) = 0;
        REG(0xe000ed9c) = 0x400e0000; /* Privileged RW, executable. */
        REG(0xe000eda0) = 0x400e03e1;
        REG(0xe000ed94) = 5; /* MPU + privileged background map. */
        __asm__ volatile("dsb; isb" ::: "memory");
        r->value[0] = probe_load(0x400e0000);
        probe_fetch(0x400e0001);
    } else if (CASE == 11) {
        if (CORE == 0) {
            REG(0x400e0000) = 0x51a7c03d;
            REG(0x400e0800) = 0x12560000;
            REG(0x400e0800) = 0x00003478;
            r->value[0] = REG(0x400e0820); /* Claim lock 5, not lock 0. */
            ACCESS = 0xacce00dc;
            REG(0x40060008) = 0xacce0001;
            r->value[3] = ACCESS;
            r->value[4] = REG(0x40060000);
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
            while (SYNC != 2) {
                __asm__ volatile("wfe");
            }
            REG(0x400e0820) = 0;
            SYNC = 3;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (SYNC != 1) {
                __asm__ volatile("wfe");
            }
            r->value[0] = REG(0x400e0820); /* Contended claim must fail. */
            SYNC = 2;
            __asm__ volatile("dmb; sev" ::: "memory");
            while (SYNC != 3) {
                __asm__ volatile("wfe");
            }
            r->value[3] = REG(0x400e0820); /* Release allows core1 to claim. */
        }
        r->value[1] = REG(0x400e0000);
        r->value[2] = REG(0x400e0800);
        uint32_t low, high;
        uint32_t pair = 0x400e0040 + CORE * 8;
        __asm__ volatile("strd %1, %2, [%0]; ldrd %1, %2, [%0]"
                         : "+r"(pair), "=&r"(low), "=&r"(high)
                         : "1"(0x1b7a395du ^ CORE), "2"(0x86e4c201u ^ CORE)
                         : "memory");
        if (low != (0x1b7a395du ^ CORE) || high != (0x86e4c201u ^ CORE)) {
            r->guard0 = 0xbad;
        }
    } else if (CASE >= 8 && CASE <= 10) {
        CPACR = 3 << 14;
        __asm__ volatile("dsb; isb" ::: "memory");
        r->value[0] = probe_rcp();
        if (CORE == 0) {
            while (SYNC != 1) {
                __asm__ volatile("wfe");
            }
            __asm__ volatile("mcrr p7, #8, %0, %1, c0" ::
                "r"(0x9abcdef0), "r"(0x12345678));
            __asm__ volatile("mcrr2 p7, #8, %0, %1, c1" ::
                "r"(0x0fedcba9), "r"(0x87654321));
            SYNC = 2;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
            while (SYNC != 2) {
                __asm__ volatile("wfe");
            }
        }
        r->value[1] = probe_rcp();
        r->value[2] = probe_rcp_flags();
        uint32_t canary;
        __asm__ volatile("mrc p7, #0, %0, c10, c6, #1" : "=r"(canary));
        r->value[3] = canary;
        __asm__ volatile("mcr p7, #0, %0, c10, c6, #1" :: "r"(canary));
        __asm__ volatile("mrc2 p7, #0, %0, c3, c9, #1" : "=r"(canary));
        r->value[4] = canary;
        __asm__ volatile("mcrr p7, #0, %0, %1, c8" ::
            "r"(0xa500a500), "r"(0x00c300c3));
        __asm__ volatile("mcr p7, #4, r0, c15, c14, #0\n"
                         "mcr p7, #5, r0, c15, c14, #1\n"
                         "mcr p7, #5, r0, c15, c15, #1\n"
                         "mcr p7, #5, r0, c0, c0, #1" ::: "memory");
        r->value[5] = 1;
        if (CASE != 8) {
            if (CORE == 1) {
                SYNC = 3;
                __asm__ volatile("dmb; sev" ::: "memory");
                for (;;) {
                    __asm__ volatile("wfe");
                }
            }
            while (SYNC != 3) {
                __asm__ volatile("wfe");
            }
            if (CASE == 9) {
                __asm__ volatile("mcrr p7, #8, %0, %1, c0" ::
                    "r"(0x9abcdef0), "r"(0x12345678));
            } else {
                __asm__ volatile("dmb" ::: "memory");
                r->done = 0x434f4d50;
                probe_panic();
            }
            r->value[7] = 0xdead;
        }
    } else if (CASE == 5) {
        if (CORE == 0) {
            ACCESS = 0xacce00bc; /* both cores allowed, DMA master denied */
            SYNC = 1;
            __asm__ volatile("dmb; sev" ::: "memory");
        } else {
            while (SYNC == 0) {
                __asm__ volatile("wfe");
            }
        }
        r->value[0] = probe_load(0x40070fe0);
    }
finished:
    __asm__ volatile("dmb" ::: "memory");
    r->done = 0x434f4d50;
    __asm__ volatile("dmb; sev" ::: "memory");
    for (;;) {
        __asm__ volatile("wfe");
    }
}
