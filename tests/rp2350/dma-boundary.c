/* SPDX-License-Identifier: GPL-2.0-or-later */
/* D01/D04: static aligned MPU edges, lowest-region priority and default.
 * Release8 12.6.2.1.1,12.6.6.3,12.6.7.2 and Tables1298-1300.
 */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define BYTE(a) (*(volatile uint8_t *)(a))
#define CORE REG(0xd0000000)
#define SYNC REG(0x20001200)
#define READY(c) REG(0x20001240 + (c) * 4)
#define CTRL_FIELDS 0xe7ffffffu

/* Host-only wrong interpretations; programmed regions/transfers unchanged. */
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
    fail(); /* No frame access/edit, status clear or exception return. */
}

static uint8_t input(unsigned core, unsigned index)
{
    return 0x49 + core * 53 + index * 11;
}

static void transfer(unsigned size, unsigned direction, unsigned position)
{
    volatile Result *r = result();
    unsigned core = CORE, n = core ? 15 : 0, width = 1u << size;
    uint32_t source = 0x20004000 + core * 0x100;
    uint32_t dest = 0x20005000 + core * 0x100;
    uint32_t channel = 0x50000000 + n * 64;
    uint32_t ctrl = 0x007e0051 | (n << 13) | (size << 2);
    volatile uint32_t *trace = (volatile uint32_t *)(0x20002000 + core * 0x100);
    unsigned offsets[] = {32 - width, 32, 64 - width, 64, 128 - width, 128};
    unsigned offset = offsets[position];
    unsigned from = direction ? 32 : offset;
    unsigned to = direction ? offset : 32;
    unsigned denied = position == 0 || position == 3 || position == 4;

#if REFERENCE_MODE == 1
    denied |= position == 1 || position == 2; /* Wrong: later SP region wins. */
#elif REFERENCE_MODE == 2
    denied |= position == 2; /* Wrong: exclude final aligned allowed element. */
#elif REFERENCE_MODE == 3
    denied |= position == 5; /* Wrong: default is SP rather than programmed0. */
#elif REFERENCE_MODE != 0
#error invalid REFERENCE_MODE
#endif
    uint32_t errors = denied ? (direction ? 0xa0000000u : 0xc0000000u) : 0;

    trace[0] = r->value[0];
    trace[1] = width;
    trace[2] = direction;
    trace[3] = position;
    trace[4] = source + from;
    trace[5] = dest + to;
    trace[6] = denied;
    REG(source - 4) = REG(source + 192) = 0x91e5073b + core;
    REG(dest - 4) = REG(dest + 192) = 0x5a96c30d + core;
    for (unsigned j = 0; j < 192; j++) {
        BYTE(source + j) = input(core, j);
        BYTE(dest + j) = 0xa5;
    }
    /* Previous phase is already quiescent. W1C without triggering/EN;
     * exact error pointers/counts are deliberately not part of the oracle.
     */
    REG(channel + 16) = (ctrl & ~1u) | 0x60000000u;
    REG(0x50000400) = 1u << n;
    if ((REG(channel + 12) & CTRL_FIELDS) != (ctrl & ~1u) ||
        (REG(0x50000400) & (1u << n))) {
        fail();
    }
    REG(channel) = source + from;
    REG(channel + 4) = dest + to;
    REG(channel + 8) = 1;
    __asm__ volatile("dmb" ::: "memory");
    REG(channel + 12) = ctrl;
    while (REG(channel + 12) & (1u << 26)) {
        __asm__ volatile("yield");
    }
    /* Normal MODE0 completion drains; 12.6.7.2 explicitly requires BUSY0
     * to flush in-flight error transfers before W1C/restart or buffer reuse.
     * Exactly one attempted element, no prefix/stop-beat/address inference.
     */
    __asm__ volatile("dmb" ::: "memory");
    trace[7] = REG(channel + 12) & CTRL_FIELDS;
    trace[8] = REG(0x50000400) & (1u << n);
    trace[9] = REG(channel + 8); /* Only last successful COUNT0 is literal. */
    if (trace[7] != (ctrl | errors) || trace[8] != (1u << n) ||
        REG(0x50000480 + n * 4) != 4) {
        fail();
    }
    for (unsigned j = 0; j < 192; j++) {
        uint8_t expected = !denied && j >= to && j < to + width ?
                           input(core, from + j - to) : 0xa5;

        if (BYTE(source + j) != input(core, j) || BYTE(dest + j) != expected) {
            fail();
        }
    }
    if (REG(source - 4) != 0x91e5073b + core ||
        REG(source + 192) != 0x91e5073b + core ||
        REG(dest - 4) != 0x5a96c30d + core ||
        REG(dest + 192) != 0x5a96c30d + core) {
        fail();
    }
    if (denied) {
        r->value[2]++;
        trace[10 + direction]++;
    } else {
        if (REG(channel + 8) || REG(channel) != source + from + width ||
            REG(channel + 4) != dest + to + width) {
            fail();
        }
        r->value[1]++;
        r->value[3] = REG(channel);
        r->value[4] = REG(channel + 4);
    }
    r->value[0]++;
    r->value[5] = trace[7];
    r->value[6] = REG(0x50000480 + n * 4);
    r->value[7] = REG(dest + 128);
}

void main(void)
{
    volatile Result *r = result();
    unsigned core = CORE, n = core ? 15 : 0;
    uint32_t control, ipsr;
    volatile uint32_t *trace = (volatile uint32_t *)(0x20002000 + core * 0x100);

    for (unsigned k = 0; k < sizeof(*r) / 4; k++) {
        ((volatile uint32_t *)r)[k] = 0;
    }
    for (unsigned k = 0; k < 12; k++) {
        trace[k] = 0;
    }
    r->core = core;
    r->case_id = 71;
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
            fail();
        }
        REG(0x40023000) = 4;
        while (!(REG(0x40020008) & 4)) {
            __asm__ volatile("yield");
        }
        if (REG(0x50000468) != 16 || REG(0x50000500)) {
            fail();
        }
        /* Four disjoint pairs, source/dest for each core. Lower index
         * permits central32B as NSU, higher index requires SP over128B.
         * Outside both, the checked unmatched default0 permits NSU again.
         */
        for (unsigned pair = 0; pair < 4; pair++) {
            uint32_t base = (pair & 1 ? 0x20005000 : 0x20004000) +
                            (pair >> 1) * 0x100;
            uint32_t bar = 0x50000504 + pair * 16;

            if ((REG(bar + 4) | REG(bar + 12)) & 1) {
                fail();
            }
            REG(bar) = base + 32;
            REG(bar + 4) = (base + 32) | 1;
            REG(bar + 8) = base;
            REG(bar + 12) = (base + 96) | 7;
            if (REG(bar) != base + 32 || REG(bar + 4) != ((base + 32) | 1) ||
                REG(bar + 8) != base || REG(bar + 12) != ((base + 96) | 7)) {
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
    REG(0x50000480 + n * 4) = 0;
    for (unsigned size = 0; size < 3; size++) {
        for (unsigned direction = 0; direction < 2; direction++) {
            for (unsigned position = 0; position < 6; position++) {
                transfer(size, direction, position);
            }
        }
    }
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
