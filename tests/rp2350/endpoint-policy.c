/* Actual CPU peripheral policy; canonical reads or idempotent word stores.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define SYNC REG(0x20001200)

typedef struct Result {
    uint32_t done, core, case_id, guard0;
    uint32_t value[8];
    uint32_t faults, exception, cfsr, sfsr, bfar, guard1;
} Result;

#if CASE >= 58
extern void probe_store(uint32_t, uint32_t);
extern void probe_ns_store(uint32_t, uint32_t);
extern void ns_probe_store(uint32_t, uint32_t);
#else
extern uint32_t probe_load(uint32_t);
extern uint32_t probe_ns_load(uint32_t);
extern uint32_t ns_probe_load(uint32_t);
#endif

static volatile Result *result(void)
{
    return (volatile Result *)(0x20001000 + CORE * 256);
}

void record_fault(uint32_t *frame, uint32_t exception)
{
    volatile Result *r = result();
    volatile uint32_t *probe = (volatile uint32_t *)(0x20001280 + CORE * 16);

    if (exception == 11 && !probe[3]) {
        __asm__ volatile("msr control, %0; isb" :: "r"(0) : "memory");
        return;
    }
    r->faults++;
    r->exception = exception;
    r->cfsr = REG(0xe000ed28);
    r->sfsr = REG(0xe000ede4);
    r->bfar = REG(0xe000ed38);
#if CASE >= 58
    uint32_t pc = probe[3] ? (uint32_t)ns_probe_store : (uint32_t)probe_store;
#else
    uint32_t pc = probe[3] ? (uint32_t)ns_probe_load : (uint32_t)probe_load;
#endif

    if (probe[2] != 1 || exception != 5 || frame[6] != (pc & ~1u) ||
        r->cfsr != 0x8200 || r->sfsr || r->bfar != probe[0]) {
        r->guard0 = 0;
    }
    frame[6] += 2; /* Explicit fault probes are sixteen-bit LDR/STR. */
    frame[0] = 0;
    REG(0xe000ed28) = r->cfsr;
    REG(0xe000ede4) = r->sfsr;
}

void main(void)
{
    /* Pinned ACCESSCTRL definitions; literal context masks, core0 then core1.
     * SP/SU/NSP/NSU occupy bits0..3; SU-without-SP and NSU-without-NSP deny.
     */
    static const uint8_t profiles[8] = {0xff, 0xfc, 0xfa, 0xf4, 0xf1, 0xef, 0xdf, 0};
    static const uint8_t allowed[2][8] = {
        {15, 3, 5, 0, 0, 0, 15, 0},
        {15, 3, 5, 0, 0, 15, 0, 0},
    };
    static const struct {
        uint32_t address, policy, expected;
    } targets[] = {
#if CASE < 58
        {0x40000000, 0x40060060, 0x30004927}, /* SYSINFO CHIP_ID */
#endif
        {0x40020004, 0x40060064, 0},          /* RESETS WDSEL */
        {0x40028004, 0x40060068, 31},         /* IO_BANK0 GPIO0 */
        {0x40030014, 0x4006006c, 31},         /* IO_QSPI SCLK */
        {0x40038000, 0x40060070, 0},          /* PADS voltage */
        {0x40040000, 0x40060074, 0},
#if CASE < 58
        {0x40070fe0, 0x400600a0, 0x11},       /* PL011 ID */
#endif
        {0x4012000c, 0x400600a8, 0},          /* OTP SW_LOCK3 */
        {0x401000b0, 0x400600b0, 0x7326a9e1}, /* POWMAN scratch */
        {0x400f0100, 0x400600b4, 15},         /* TRNG IMR */
        {0x400f8000, 0x400600b8, 0x1206},     /* SHA CSR */
        {0x400100ac, 0x400600c0, 0xffffffff}, /* CLOCKS WAKE_EN0 */
        {0x40048008, 0x400600c4, 0x77616b65}, /* XOSC DORMANT */
        {0x400e8000, 0x400600c8, 0x00fabaa0}, /* ROSC CTRL */
#if CASE >= 58
        {0x40050004, 0x400600cc, 0x2d},       /* PLL PWR */
        {0x40058004, 0x400600d0, 0x2d},
#else
        {0x40050008, 0x400600cc, 0},          /* PLL FBDIV */
        {0x40058008, 0x400600d0, 0},
#endif
        {0x40108004, 0x400600d4, 0},          /* TICKS PROC0 cycles */
        {0x400d800c, 0x400600d8, 0x5e913c47}, /* WATCHDOG scratch */
        {0x40018008, 0x400600dc, 0},          /* PSM WDSEL */
#if CASE < 58
        {0x400c8000, 0x400600e0, 0x83},       /* XIP CTRL */
#endif
        {0x400d0034, 0x400600e4, 0x04000000}, /* QMI ATRANS0 */
        {0x400b0040, 0x40060098, 0},          /* TIMER0 INTE */
#if CASE >= 58
        {0x50000400, 0x40060044, 0},          /* DMA INTR, W1C zero */
#else
        {0x50000468, 0x40060044, 16},         /* DMA channel count */
#endif
        {0x5011004c, 0x40060048, 0x8000},     /* USB latch */
        {0x50100ffc, 0x40060048, 0x963ac15e}, /* USB DPRAM end */
    };
    volatile Result *r = result();
    uint32_t core = CORE;
    volatile uint32_t *probe = (volatile uint32_t *)(0x20001280 + core * 16);

    for (unsigned i = 0; i < sizeof(*r) / 4; i++) {
        ((volatile uint32_t *)r)[i] = 0;
    }
    r->core = core;
    r->case_id = CASE;
    r->guard0 = 0x13579bdf;
    r->guard1 = 0x2468ace0;
    REG(0xe000ed24) = 1u << 17; /* Secure BusFault, including NS bus rejection. */
    if (core) {
        while (SYNC != 1) {
            __asm__ volatile("wfe");
        }
    } else {
        REG(0x40020000) = 0;
        REG(0x401000b0) = 0x7326a9e1;
        REG(0x400d800c) = 0x5e913c47;
        REG(0x50100ffc) = 0x963ac15e;
    }
    REG(0x4006000c) = 0xffffffff;
    REG(0x40060010) = 0xff00ffff;
    for (unsigned t = 0; t < sizeof(targets) / sizeof(targets[0]); t++) {
        for (unsigned p = 0; p < 8; p++) {
            for (unsigned context = (CASE & 1) ? 2 : 0;
                 context < ((CASE & 1) ? 4 : 2); context++) {
                for (unsigned phase = 0; phase < 3; phase++) {
                    unsigned denied = phase == 1 &&
                        !(allowed[core][p] & (1u << context));
                    unsigned ns = context >= 2, user = context & 1;
                    uint32_t before = r->faults;
#if CASE >= 58
                    /* POWMAN timer delegation remains off: NS writes deny
                     * independently of its ACCESSCTRL policy. */
                    denied |= ns && targets[t].address == 0x401000b0;
#else
                    uint32_t value;
#endif

                    probe[0] = targets[t].address;
                    probe[2] = denied;
                    probe[3] = ns;
                    REG(targets[t].policy) = 0xacce0000 |
                        (phase == 1 ? profiles[p] : 0xff);
                    __asm__ volatile("dsb; isb" ::: "memory");
                    if (ns) {
                        __asm__ volatile("msr control_ns, %0; isb" :: "r"(user) : "memory");
#if CASE >= 58
                        probe_ns_store(probe[0], targets[t].expected);
#else
                        value = probe_ns_load(probe[0]);
#endif
                    } else {
                        __asm__ volatile("msr control, %0; isb" :: "r"(user) : "memory");
#if CASE >= 58
                        probe_store(probe[0], targets[t].expected);
#else
                        value = probe_load(probe[0]);
#endif
                        __asm__ volatile("svc #0" ::: "memory");
                    }
                    REG(targets[t].policy) = 0xacce00ff;
                    if (
#if CASE < 58
                        value != (denied ? 0 : targets[t].expected) ||
#endif
                        r->faults != before + denied ||
                        REG(targets[t].address) != targets[t].expected) {
                        r->guard0 = 0;
                    }
                    r->value[0]++;
                    r->value[1] += denied;
                    r->value[2] += !denied;
                    r->value[4] += ns;
                    r->value[5] += ns && denied;
                }
            }
        }
        r->value[3]++;
    }
    REG(0x40060008) = 0xacce0001; /* Restore the fixture's baseline policies. */
    __asm__ volatile("mrs %0, control_ns" : "=r"(r->value[6]));
    r->value[7] = REG(0xe002ed28);
    SYNC = core ? 2 : 1;
    __asm__ volatile("dmb; sev" ::: "memory");
    r->done = 0x434f4d50;
    for (;;) {
        __asm__ volatile("wfe");
    }
}
