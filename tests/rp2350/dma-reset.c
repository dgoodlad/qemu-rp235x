/* SPDX-License-Identifier: GPL-2.0-or-later */
/* D05: actual CPU reset of two pending channels; not physical drain timing. */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define SYNC REG(0x20001200)
#define READY(c) REG(0x20001240 + (c) * 4)
#define DMA_CTRL_FIELDS 0xe7ffffffu /* Table1259 excludes Reserved28:27. */

typedef struct Result {
    uint32_t done, core, case_id, guard0;
    uint32_t value[8];
    uint32_t faults, exception, cfsr, sfsr, bfar, guard1;
} Result;

static volatile Result *result(void)
{
    return (volatile Result *)(0x20001000 + CORE * 0x100);
}

static void publish(volatile uint32_t *flag, uint32_t value)
{
    __asm__ volatile("dmb" ::: "memory");
    *flag = value;
    __asm__ volatile("dsb; sev" ::: "memory");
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

    r->faults++;
    r->exception = exception;
    r->cfsr = REG(0xe000ed28);
    r->sfsr = REG(0xe000ede4);
    r->bfar = (r->cfsr & 0x8000) ? REG(0xe000ed38) : 0;
    r->value[7] = frame[6];
    /* No expected exception, frame edits, syndrome clears or return. */
    fail();
}

void main(void)
{
    volatile Result *r = result();
    uint32_t core = CORE, n = core ? 15 : 0;
    uint32_t channel = 0x50000000 + n * 64;
    uint32_t source = 0x20004000 + core * 64;
    uint32_t dest = 0x20010000 + core * 0x10000;
    uint32_t ctrl = (59u << 17) | (n << 13) | 0x459;
    unsigned copied = 0;

    for (unsigned k = 0; k < sizeof(*r) / 4; k++) {
        ((volatile uint32_t *)r)[k] = 0;
    }
    r->core = core;
    r->case_id = 67;
    r->guard0 = 0x13579bdf;
    r->guard1 = 0x2468ace0;
    REG(0xe000ed24) = 0xf0000;
    if (!core) {
        READY(0) = READY(1) = 0;
        REG(0x40023000) = 4;
        while (!(REG(0x40020008) & 4)) {
            __asm__ volatile("nop");
        }
        /* Shared timer0, IRQ0 routing/forced pending state, initially idle.
         * NVIC remains disabled; this is DMA reset, not NVIC reset coverage.
         */
        REG(0x50000440) = 0x00011000; /* 1/4096; no timing oracle. */
        REG(0x50000404) = 0x8001;
        REG(0x50000408) = 0x8001;
        if (REG(0x50000440) != 0x00011000 || (REG(0x50000404) & 0xffff) != 0x8001 ||
            (REG(0x50000408) & 0xffff) != 0x8001 ||
            (REG(0x5000040c) & 0xffff) != 0x8001) {
            fail();
        }
        publish(&SYNC, 1);
    } else {
        while (SYNC != 1) {
            __asm__ volatile("wfe");
        }
        __asm__ volatile("dmb" ::: "memory");
    }
    for (unsigned k = 0; k < 4; k++) {
        REG(source + k * 4) = 0x31a90000 + core * 0x101 + k * 0x10203;
    }
    REG(dest - 4) = REG(dest + 2048) = 0x5a96c30d;
    for (unsigned k = 0; k < 512; k++) {
        REG(dest + k * 4) = 0xc37e519a;
    }
    REG(channel) = source;
    REG(channel + 4) = dest;
    REG(channel + 8) = 512;
    __asm__ volatile("dmb" ::: "memory");
    REG(channel + 12) = ctrl;
    while (REG(channel + 8) == 512 && (REG(channel + 12) & (1u << 26))) {
        __asm__ volatile("nop");
    }
    uint32_t remaining = REG(channel + 8);
    r->value[0] = remaining > 0 && remaining < 512 &&
                  !!(REG(channel + 12) & (1u << 26));
    if (!r->value[0] || (REG(0x50000480 + n * 4) & 7) != 7) {
        fail();
    }
    publish(&READY(core), 1);
    if (!core) {
        while (READY(1) != 1) {
            __asm__ volatile("wfe");
        }
        __asm__ volatile("dmb" ::: "memory");
        /* Recheck both channels before the one shared reset owner acts.
         * No EN clear, abort or artificial pause substitutes for pending work.
         */
        for (unsigned c = 0; c < 2; c++) {
            uint32_t ch = 0x50000000 + (c ? 15 : 0) * 64;
            uint32_t count = REG(ch + 8);

            if (!count || count >= 512 || !(REG(ch + 12) & (1u << 26))) {
                fail();
            }
        }
        REG(0x40022000) = 4;
        __asm__ volatile("dsb" ::: "memory");
        while (REG(0x40020008) & 4) {
            __asm__ volatile("nop");
        }
        REG(0x40023000) = 4;
        while (!(REG(0x40020008) & 4)) {
            __asm__ volatile("nop");
        }
        __asm__ volatile("dsb" ::: "memory");
        publish(&SYNC, 2);
    } else {
        while (SYNC != 2) {
            __asm__ volatile("wfe");
        }
        __asm__ volatile("dmb" ::: "memory");
    }
    r->value[2] = REG(channel) | REG(channel + 4) |
                  REG(channel + 8) | (REG(channel + 12) & DMA_CTRL_FIELDS);
    r->value[3] = REG(0x50000480 + n * 4) & 7;
    r->value[4] = ((REG(0x50000400) | REG(0x50000404) |
                   REG(0x50000408) | REG(0x5000040c)) & 0xffff) | REG(0x50000440);
    if (r->value[2] || r->value[3] != 3 || r->value[4]) {
        fail();
    }
    /* Reset has completed before inspecting memory. Accepted writes may drain;
     * no exact count, prefix or first stopping beat is prescribed.
     */
    for (unsigned k = 0; k < 512; k++) {
        uint32_t observed = REG(dest + k * 4);

        if (observed != 0xc37e519a) {
            copied++;
            if (observed != 0x31a90000 + core * 0x101 + (k & 3) * 0x10203) {
                fail();
            }
        }
        REG(dest + k * 4) = 0x6e2b974d + core;
    }
    r->value[1] = copied > 0 && copied < 512;
    __asm__ volatile("dsb" ::: "memory");
    for (unsigned k = 0; k < 256; k++) {
        __asm__ volatile("nop");
    }
    for (unsigned k = 0; k < 512; k++) {
        if (REG(dest + k * 4) != 0x6e2b974d + core) {
            r->value[5]++;
        }
    }
    publish(&READY(core), 2);
    if (!core) {
        while (READY(1) != 2) {
            __asm__ volatile("wfe");
        }
        __asm__ volatile("dmb" ::: "memory");
        publish(&SYNC, 3);
    } else {
        while (SYNC != 3) {
            __asm__ volatile("wfe");
        }
        __asm__ volatile("dmb" ::: "memory");
    }
    /* Neither core can contaminate the other's reset-state observation. */
    REG(channel) = source;
    REG(channel + 4) = dest;
    REG(channel + 8) = 512;
    REG(channel + 12) = 0x007e0459 | (n << 13);
    while (REG(channel + 12) & (1u << 26)) {
        __asm__ volatile("nop");
    }
    __asm__ volatile("dsb" ::: "memory");
    for (unsigned k = 0; k < 512; k++) {
        if (REG(dest + k * 4) != 0x31a90000 + core * 0x101 + (k & 3) * 0x10203) {
            r->value[5]++;
        }
    }
    r->value[6] = REG(dest + 2044);
    r->value[7] = REG(channel + 8);
    if ((REG(channel + 12) & DMA_CTRL_FIELDS) != (0x007e0459 | (n << 13)) ||
        (REG(0x50000480 + n * 4) & 7) != 7 || REG(dest - 4) != 0x5a96c30d ||
        REG(dest + 2048) != 0x5a96c30d) {
        fail();
    }
    for (unsigned k = 0; k < 4; k++) {
        if (REG(source + k * 4) != 0x31a90000 + core * 0x101 + k * 0x10203) {
            fail();
        }
    }
    REG(channel + 16) = 0x007e0458 | (n << 13);
    __asm__ volatile("dmb" ::: "memory");
    r->done = 0x434f4d50;
    __asm__ volatile("dmb; sev\n.global completed_thread_stop\n"
                     "completed_thread_stop: 1: wfe\nb.w 1b" ::: "memory");
    __builtin_unreachable();
}
