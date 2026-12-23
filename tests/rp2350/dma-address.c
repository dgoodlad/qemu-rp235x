/* SPDX-License-Identifier: GPL-2.0-or-later */
/* D01: aligned widths, independent address modes, byte swap and intact lanes.
 * Release8 12.6.2.1/12.6.2.2.1 and Table1259. No bus timing/error oracle.
 */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define BYTE(a) (*(volatile uint8_t *)(a))
#define CORE REG(0xd0000000)
#define SYNC REG(0x20001200)
#define READY(c) REG(0x20001240 + (c) * 4)
#define CTRL_FIELDS 0xe7ffffffu

/* Deliberately wrong reference interpretations, host-only rejection controls.
 * The programmed channel configuration is identical in all variants.
 */
#ifndef REFERENCE_MODE
#define REFERENCE_MODE 0
#endif

typedef struct Result {
    uint32_t done, core, case_id, guard0;
    uint32_t value[8];
    uint32_t faults, exception, cfsr, sfsr, bfar, guard1;
} Result;

static volatile Result *result(void)
{
    return (volatile Result *)(0x20001000 + CORE * 0x100);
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
    /* No frame access, status clear, expected exception or recovery. */
    fail();
}

static uint8_t input(unsigned core, unsigned index)
{
    return 0x31 + core * 47 + index * 7;
}

static void transfer(unsigned size, unsigned rm, unsigned wm, unsigned swap)
{
    /* Table1259 encodings 00/01/10/11 mean fixed/+1/+2/-1 elements.
     * Reference bytes are derived from input indices, never DMA output.
     */
    static const int steps[] = {0, 1, 2, -1};
    volatile Result *r = result();
    unsigned core = CORE, n = core ? 15 : 0, width = 1u << size;
    uint32_t source = 0x20004000 + core * 0x100;
    uint32_t dest = 0x20005000 + core * 0x100;
    uint32_t channel = 0x50000000 + n * 64;
    uint32_t ctrl = (63u << 17) | (n << 13) | (swap << 24) |
                    (wm << 6) | (rm << 4) | (size << 2) | 1;
    volatile uint32_t *trace = (volatile uint32_t *)(0x20002000 + core * 0x100);
    uint8_t expected[128];
    int read = 32, write = 32, rs = steps[rm], ws = steps[wm];

#if REFERENCE_MODE == 1
    if (rm == 3) {
        rs = 1; /* Wrong: interpret decrement as forward increment. */
    }
#elif REFERENCE_MODE == 2
    if (wm == 3) {
        ws = 1;
    }
#elif REFERENCE_MODE != 0 && REFERENCE_MODE != 3
#error invalid REFERENCE_MODE
#endif
    trace[0] = r->value[0];
    trace[1] = width;
    trace[2] = rm;
    trace[3] = wm;
    trace[4] = swap;
    trace[5] = source + 32;
    trace[6] = dest + 32;
    trace[7] = 6;
    REG(source - 4) = REG(source + 128) = 0x91e5073b + core;
    REG(dest - 4) = REG(dest + 128) = 0x5a96c30d + core;
    for (unsigned j = 0; j < 128; j++) {
        BYTE(source + j) = input(core, j);
        BYTE(dest + j) = expected[j] = 0xa5;
    }
    /* Six ordered element copies. A fixed destination retains the last
     * element, +2 leaves holes and -1 visits decreasing aligned addresses.
     */
    for (unsigned t = 0; t < 6; t++) {
        for (unsigned k = 0; k < width; k++) {
            unsigned lane = swap && REFERENCE_MODE != 3 ? width - 1 - k : k;

            expected[write + k] = input(core, read + lane);
        }
        read += rs * (int)width;
        write += ws * (int)width;
    }
    REG(channel) = source + 32;
    REG(channel + 4) = dest + 32;
    REG(channel + 8) = 6; /* Finite mode0, not self-trigger or endless. */
    __asm__ volatile("dmb" ::: "memory");
    REG(channel + 12) = ctrl;
    while (REG(channel + 12) & (1u << 26)) {
        __asm__ volatile("yield");
    }
    /* Section12.6.2.2.1: normal finite completion includes in-flight writes.
     * No pending-reset/error-pointer or exact-progress inference is used.
     */
    __asm__ volatile("dmb" ::: "memory");
    for (unsigned j = 0; j < 128; j++) {
        if (BYTE(source + j) != input(core, j) || BYTE(dest + j) != expected[j]) {
            fail();
        }
    }
    if (REG(source - 4) != 0x91e5073b + core ||
        REG(source + 128) != 0x91e5073b + core ||
        REG(dest - 4) != 0x5a96c30d + core ||
        REG(dest + 128) != 0x5a96c30d + core ||
        REG(channel) != source + read || REG(channel + 4) != dest + write ||
        REG(channel + 8) || (REG(channel + 12) & CTRL_FIELDS) != ctrl ||
        REG(0x50000480 + n * 4) != 4) {
        fail();
    }
    r->value[0]++;
    r->value[1] += 128;
    r->value[2] += 128;
    r->value[3] = REG(channel);
    r->value[4] = REG(channel + 4);
    r->value[5] = REG(channel + 12) & CTRL_FIELDS;
    r->value[6] = REG(0x50000480 + n * 4);
    r->value[7] = REG(dest + 12);
}

void main(void)
{
    volatile Result *r = result();
    unsigned core = CORE, n = core ? 15 : 0;
    uint32_t control, ipsr;

    for (unsigned k = 0; k < sizeof(*r) / 4; k++) {
        ((volatile uint32_t *)r)[k] = 0;
    }
    r->core = core;
    r->case_id = 70;
    r->guard0 = 0x13579bdf;
    r->guard1 = 0x2468ace0;
    REG(0xe000ed24) = 0xf0000;
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr"
                     : "=r"(control), "=r"(ipsr));
    if (control || ipsr || REG(0xe000e100) || REG(0xe000e104) ||
        REG(0xe002e100) || REG(0xe002e104) ||
        (REG(0xe000e010) & 3) || (REG(0xe002e010) & 3) ||
        REG(0xe000ed28) || REG(0xe000ede4)) {
        fail();
    }
    if (!core) {
        if (!(REG(0x40020000) & 4)) {
            fail(); /* Adapter must start with DMA held, no outside masters. */
        }
        REG(0x40023000) = 4; /* Release only DMA; no reassertion/reset race. */
        while (!(REG(0x40020008) & 4)) {
            __asm__ volatile("yield");
        }
        if (REG(0x50000468) != 16 || REG(0x50000500)) {
            fail();
        }
        for (unsigned region = 0; region < 8; region++) {
            if (REG(0x50000508 + region * 8) & 1) {
                fail();
            }
        }
        __asm__ volatile("dmb" ::: "memory");
        SYNC = 1;
        __asm__ volatile("dsb" ::: "memory");
    } else {
        while (SYNC != 1) {
            __asm__ volatile("yield");
        }
        __asm__ volatile("dmb" ::: "memory");
    }
    REG(0x50000480 + n * 4) = 0; /* NSU master; first trigger autoLOCKs. */
    for (unsigned size = 0; size < 3; size++) {
        for (unsigned swap = 0; swap < 2; swap++) {
            for (unsigned rm = 0; rm < 4; rm++) {
                for (unsigned wm = 0; wm < 4; wm++) {
                    transfer(size, rm, wm, swap);
                }
            }
        }
    }
    /* Non-triggering EN clear and own completion acknowledgement only. */
    REG(0x50000010 + n * 64) = r->value[5] & ~1u;
    REG(0x50000400) = 1u << n;
    r->cfsr = REG(0xe000ed28);
    r->sfsr = REG(0xe000ede4);
    if (r->cfsr || r->sfsr) {
        fail();
    }
    __asm__ volatile("dmb" ::: "memory");
    READY(core) = 1;
    __asm__ volatile("dsb" ::: "memory");
    while (!READY(core ^ 1)) {
        __asm__ volatile("yield");
    }
    __asm__ volatile("dmb" ::: "memory");
    r->done = 0x434f4d50;
    __asm__ volatile("dmb; sev\n.global completed_thread_stop\n"
                     "completed_thread_stop: 1: wfe\nb.w 1b" ::: "memory");
    __builtin_unreachable();
}
