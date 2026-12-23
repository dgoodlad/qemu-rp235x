/* A4-control RAM diagnostics only. Never run on hardware.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define SYNC REG(0x20001200)
#define CFSR REG(0xe000ed28)
#define SFSR REG(0xe000ede4)
#define CPACR REG(0xe000ed88)

typedef struct Result {
    uint32_t done, core, case_id, guard0, value[8];
    uint32_t faults, exception, cfsr, sfsr, bfar, guard1;
} Result;

extern uint32_t probe_load(uint32_t address);
extern void probe_store(uint32_t address, uint32_t data);
extern uint32_t gpioc_lo(void), gpioc_hi(void);
extern uint64_t gpioc_pair(void);

static volatile Result *result(void)
{
    return (volatile Result *)(0x20001000 + CORE * 256);
}

/* start.S reserves word 3 for the NS frame selector. All probes are Secure. */
static volatile uint32_t *probe(void)
{
    return (volatile uint32_t *)(0x20001280 + CORE * 16);
}

/* Only recover the armed Thumb16 LDR/STR or Thumb32 GPIOC instruction.
 * Never skip a fault in an expected-success operation or a second fault. */
void record_fault(uint32_t *frame, uint32_t exception)
{
    volatile Result *r = result();
    volatile uint32_t *p = probe();

    r->faults++;
    r->exception = exception;
    r->cfsr = CFSR;
    r->sfsr = SFSR;
    r->bfar = r->cfsr & 0x8000 ? REG(0xe000ed38) : 0;
    if (!p[0] || frame[6] != p[0] || r->sfsr ||
        exception != (CASE == 61 ? 6 : 5) ||
        r->cfsr != (CASE == 61 ? 0x80000 : 0x8200) ||
        r->bfar != p[1] || (CASE != 61 && frame[0] != p[1])) {
        r->guard0 = 0;
        for (;;) {
            __asm__ volatile("wfe");
        }
    }
    p[0] = 0;
    frame[6] += CASE == 61 ? 4 : 2;
    CFSR = r->cfsr;
    if (CFSR || SFSR) {
        r->guard0 = 0;
    }
}

#define DENIED(fn, address, operation) do { \
    volatile uint32_t *p = probe(); \
    p[1] = (address); \
    p[0] = (uint32_t)(fn) & ~1u; \
    operation; \
    if (p[0]) { \
        r->guard0 = 0; \
        p[0] = 0; \
    } \
} while (0)
#define DENY_LOAD(a) DENIED(probe_load, a, probe_load(a))
#define DENY_STORE(a, v) DENIED(probe_store, a, probe_store(a, v))

static void user(void)
{
    __asm__ volatile("msr control, %0; isb" :: "r"(1) : "memory");
}

static void trng_sha(volatile Result *r, unsigned core)
{
    if (core) {
        REG(0x40023000) = 0x00020000;
        REG(0x400f8000) = 0x207; /* SHA256("abc"), big-endian words. */
        for (unsigned i = 0; i < 16; i++) {
            REG(0x400f8004) = i == 0 ? 0x61626380 : i == 15 ? 24 : 0;
        }
        while (!(REG(0x400f8000) & 4)) {
        }
        for (unsigned i = 0; i < 8; i++) {
            r->value[i] = REG(0x400f8008 + i * 4);
        }
        user();
        DENY_LOAD(0x400f8000);
        return;
    }

    /* §12.12.3: start with checks enabled. Cancel the long reset-count
     * collection before configuring bypass. Never publish entropy words. */
    REG(0x40023000) = 0x02000000;
    r->value[0] = REG(0x400f0138);
    REG(0x400f012c) = 1;
    r->value[1] = REG(0x400f012c);
    r->value[2] = REG(0x400f01b8) & 1;
    REG(0x400f012c) = 0;
    if (REG(0x400f012c) || REG(0x400f01b8) || REG(0x400f0110) || REG(0x400f0104)) {
        r->guard0 = 0;
    }
    REG(0x400f0138) = 0xff;
    r->value[3] = REG(0x400f0138);
    REG(0x400f0130) = 0;
    REG(0x400f012c) = 1;
    while (REG(0x400f01b8)) {
    }
    r->value[4] = REG(0x400f0110);
    r->value[5] = REG(0x400f0104);
    (void)REG(0x400f0128);
    r->value[6] = REG(0x400f0110);
    REG(0x400f012c) = 0;
    REG(0x400f010c) = 0xff;
    r->value[7] = REG(0x400f010c);
    user();
    DENY_LOAD(0x400f0104);
}

static void otp_sysinfo(volatile Result *r, unsigned core)
{
    if (core) {
        REG(0x40023000) = 0x00200000;
        r->value[0] = REG(0x40000000);
        r->value[1] = REG(0x40000004);
        r->value[2] = REG(0x40000008);
        REG(0x40060060) = 0xacce00df; /* Deny core 1, then CFGRESET. */
        DENY_LOAD(0x40000000);
        REG(0x40060008) = 0xacce0001;
        REG(0x4001a004) = 0;
        REG(0x4001b004) = 0x01ffffff;
        r->value[5] = REG(0x40018004);
        user();
        r->value[3] = REG(0x40000000);
        r->value[4] = REG(0x40000004);
        DENY_LOAD(0x40000014); /* No A4 GITREF fixture. */
        DENY_LOAD(0x40018004); /* PSM denies user reads. */
        return;
    }

    r->value[0] = REG(0x40130000);
    r->value[1] = REG(0x40130004);
    r->value[2] = REG(0x40134000);
    REG(0x40120000) = 2; /* Secure page 0 inaccessible. */
    r->value[3] = REG(0x40130000); /* Unguarded returns all ones. */
    DENY_LOAD(0x40138000);
    r->value[4] = REG(0x40120164);
    REG(0x40120128) = 0;
    DENY_LOAD(0x40134000); /* DCTRL off. */
    r->value[5] = REG(0x40120164);
    REG(0x40120128) = 1;
    DENY_STORE(0x40130000, 0xdeadbeef);
    r->value[6] = REG(0x40120000);
    DENY_STORE(0x40120100, 0x40000000); /* Unsupported SBPI command. */

    /* §7.4.4: leave PROC1 up. test_proc1_hold.py owns hold/release. */
    r->value[7] = REG(0x40018004);
    REG(0x4010308c) = 0x5afe0040;
    REG(0x40103088) = 0x5afe0020;
    REG(0x40100038) = 0x5afe0000;
    DENY_STORE(0x40100038, 0x5afe0010); /* Power down. */
    DENY_STORE(0x40102088, 0x5afe0002); /* Start timer. */
    DENY_STORE(0x4010208c, 0x5afe0040); /* Enable GPIO wake. */
    if (REG(0x40100038) || REG(0x40100088) || REG(0x4010008c) != 0x3f) {
        r->guard0 = 0;
    }
}

static void pads(volatile Result *r, unsigned core)
{
    uint32_t base = core ? 0x40040000 : 0x40038000;
    uint32_t access = 0x40060070 + core * 4;

    r->value[0] = REG(base + 4);
    REG(0x40023000) = 0x200 << core;
    REG(base + 0x3004) = 0x100;
    r->value[1] = REG(base + 4);
    if (core) {
        /* QSPI subset refuses the whole mixed write, including ISO. */
        DENY_STORE(base + 0x2004, 0x120);
    } else {
        REG(base + 0x2004) = 0x120; /* §9.11.3: ISO and DRIVE are RW. */
    }
    r->value[2] = REG(base + 4);
    DENY_LOAD(base + (core ? 0x1c : 0xc4));
    REG(access) = core ? 0xacce00dc : 0xacce00ec;
    DENY_LOAD(base + 4);
    REG(access) = 0xacce00fc;
    r->value[3] = REG(base + 4);
    REG(base + 0x2004) = 0x80;
    r->value[4] = REG(base + 4);
    REG(base + 0x1004) = 0x80;
    r->value[5] = REG(base + 4);
    REG(base + 0x1004) = 12;
    r->value[6] = REG(base + 4);
    REG(base + 0x1004) = 12;
    r->value[7] = REG(base + 4);
    REG(access) = 0xacce00f8;
    user();
    DENY_LOAD(base + 4);
}

static void qmi(volatile Result *r, unsigned core)
{
    uint32_t base = 0x14000000 + core * 0x400000;
    uint32_t reg = 0x400d0034 + core * 4;
    uint32_t before;

    REG(0x40023000) = 0x80;
    REG(0x400d000c) = 4; /* Disable transfer chaining. */
    REG(0x40030014 + core * 8) = 0; /* QMI SCLK / SS. */
    r->value[5] = REG(0x40030010 + core * 8);
    REG(reg) = 0x10000 | core;
    r->value[0] = REG(base);
    r->value[1] = REG(0x1c000000);
    r->value[6] = REG(0x40030010 + core * 8);
    REG(reg + 0x3000) = 0x7ff0000;
    DENY_LOAD(base); /* SIZE zero. */
    REG(reg + 0x2000) = 0x10000;
    r->value[2] = REG(reg);
    DENY_LOAD(0x400d0018); /* Unsupported write format. */

    /* §4.4.5: a read-only store must count as an access, not disappear.
     * Only this core accesses XIP; code and mailboxes are in SRAM. */
    if (REG(0x400c8000) & (1u << 10)) { /* WRITABLE_M0 */
        r->guard0 = 0;
    }
    before = REG(0x400c8010);
    REG(base) = 0xdeadbeef;
    if (REG(0x400c8010) != before + 1 || REG(base) != r->value[0]) {
        r->guard0 = 0;
    }
    REG(0x400d0000) = 0x01800005; /* Serial direct mode, manual CS0. */
    DENY_LOAD(base);
    DENY_STORE(0x400d0004, 0x1200f5); /* Unsupported quad transfer. */
    REG(0x400d0004) = 0x100003;
    REG(0x400d0004) = 0x100000;
    REG(0x400d0004) = 0x100000 | (core << 4);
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
    REG(0x400600e4) = 0xacce0000 | (0xb8 & ~(0x10 << core));
    DENY_LOAD(reg);
    REG(0x400600e4) = 0xacce00b8;
    base -= 0x4000000;
    (void)REG(base); /* Warm the cache before tightening XIP_MAIN. */
    REG(0x40060018) = 0xacce0000 | (0xff & ~(0x10 << core));
    DENY_LOAD(base);
    REG(0x40060018) = 0xacce00fb;
    r->value[3] = REG(base);
    r->value[4] = REG(0x40060018);
    user();
    DENY_LOAD(base);
    DENY_LOAD(reg);
}

static void gpioc(volatile Result *r, unsigned core)
{
    /* §3.6.1.5 Table 113: sample the same word as SIO. Enable input on
     * just one idle, pulled-high board I2C line, then disable it again. */
    uint32_t pad = 0x40038004 + 4 * (12 + core);

    CPACR = 3;
    __asm__ volatile("dsb; isb" ::: "memory");
    REG(0x40023000) = 0x240; /* IO_BANK0 and PADS_BANK0. */
    r->value[0] = CPACR & 3;
    r->value[1] = gpioc_lo();
    REG(pad) = 0x4a;
    r->value[2] = REG(0xd0000004);
    r->value[3] = gpioc_lo();
    DENIED(gpioc_hi, 0, gpioc_hi());
    DENIED(gpioc_pair, 0, gpioc_pair());
    r->value[4] = gpioc_lo();
    REG(pad) = 0x16;
    r->value[5] = gpioc_lo();
    r->value[6] = CPACR & 3;
}

void main(void)
{
    volatile Result *r = result();
    unsigned core = CORE;

    for (unsigned i = 0; i < sizeof(*r) / 4; i++) {
        ((volatile uint32_t *)r)[i] = 0;
    }
    r->core = core;
    r->case_id = CASE;
    r->guard0 = 0x13579bdf;
    r->guard1 = 0x2468ace0;
    probe()[0] = probe()[3] = 0;
    REG(0xe000ed24) = 0xf0000;
    if (core && (CASE == 30 || CASE == 61)) {
        while (!SYNC) {
            __asm__ volatile("wfe");
        }
    }
    switch (CASE) {
    case 18:
        trng_sha(r, core);
        break;
    case 19:
        otp_sysinfo(r, core);
        break;
    case 22:
        pads(r, core);
        break;
    case 30:
        qmi(r, core);
        break;
    case 61:
        gpioc(r, core);
        break;
    }
    if (!core && (CASE == 30 || CASE == 61)) {
        SYNC = 1;
    }
    __asm__ volatile("dmb" ::: "memory");
    r->done = 0x434f4d50;
    __asm__ volatile("dmb; sev" ::: "memory");
    for (;;) {
        __asm__ volatile("wfe");
    }
}
