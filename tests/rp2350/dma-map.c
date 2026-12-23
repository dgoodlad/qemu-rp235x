/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Release8 2.2.3 Tables11/12,4.2/Table444,12.6.2.1/12.6.7. */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))
#define BYTE(a) (*(volatile uint8_t *)(a))
#define CORE REG(0xd0000000)
#define SYNC REG(0x20001200)
#define READY(c) REG(0x20001240 + (c) * 4)
#define CTRL_FIELDS 0xe7ffffffu
#ifndef REFERENCE_MODE
#define REFERENCE_MODE 0
#endif

typedef struct Result {
    uint32_t done, core, case_id, guard0, value[8];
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
                     "unexpected_fault_stop: 1: wfe\nb.w 1b"
                     ::: "memory");
    __builtin_unreachable();
}

void record_fault(uint32_t *frame, uint32_t exception)
{
    volatile Result *r = result();
    r->faults++;
    r->exception = exception;
    r->cfsr = REG(0xe000ed28);
    r->sfsr = REG(0xe000ede4);
    r->bfar = r->cfsr & 0x8000 ? REG(0xe000ed38) : 0;
    fail(); /* No exception frame edit, fault clear or exception return. */
}

static uint8_t input(unsigned core, unsigned phase, unsigned index)
{
    return 0x37 + core * 61 + phase * 13 + index * 7;
}

/* kind0: cross internal edge;1:last element;2:past end;3:old mirror;
 * kind4: read the immutable vector SP at the first SRAM word, no vector write.
 */
static void transfer(unsigned size, unsigned direction, unsigned kind,
                     uint32_t edge)
{
    unsigned core = CORE, n = core ? 15 : 0, width = 1u << size;
    volatile Result *r = result();
    volatile uint32_t *t = (volatile uint32_t *)(0x20002000 + core * 0x100);
    uint32_t channel = 0x50000000 + n * 64;
    uint32_t source = 0x20004000 + core * 0x100;
    uint32_t dest = 0x20005000 + core * 0x100;
    uint32_t from = source, to = dest, ctrl = 0x007e0051 | n << 13 | size << 2;
    unsigned phase = r->value[0], count = kind ? 1 : 8;
    unsigned denied = kind == 2 || kind == 3;
    uint32_t window = kind == 0 ? edge - 32 : 0x20081fc0;
    unsigned offset = kind == 0 ? 32 - 4 * width : 64 - width;
    unsigned edge_window = kind < 2;
    uint32_t probe = kind < 2 ? window + offset : kind == 2 ? 0x20082000 :
                     kind == 3 ? 0x21000000 : 0x20000000;

    if (direction) {
        to = probe;
    } else {
        from = probe;
    }
    t[0] = phase; t[1] = width; t[2] = kind; t[3] = direction;
    t[4] = edge; t[5] = from; t[6] = to;
    REG(source - 4) = REG(source + 64) = 0x91e5073b + core;
    REG(dest - 4) = REG(dest + 64) = 0x5a96c30d + core;
    for (unsigned j = 0; j < 64; j++) {
        BYTE(source + j) = input(core, phase, j);
        BYTE(dest + j) = 0xa5;
    }
    if (edge_window) {
        REG(window - 4) = 0x6bd193e7;
        if (!kind) {
            REG(window + 64) = 0x3a57c90d;
        }
        for (unsigned j = 0; j < 64; j++) {
            BYTE(window + j) = direction ? 0xa5 : input(core, phase, j);
        }
    }
#if REFERENCE_MODE == 2
    denied |= kind == 1; /* Wrong: excludes final aligned SRAM element. */
#elif REFERENCE_MODE == 3
    denied = kind == 2; /* Wrong: RP2040's old mirror is still mapped. */
#elif REFERENCE_MODE != 0 && REFERENCE_MODE != 1
#error invalid REFERENCE_MODE
#endif
    uint32_t errors = denied ? (direction ? 0xa0000000u : 0xc0000000u) : 0;
    REG(channel + 16) = (ctrl & ~1u) | 0x60000000u;
    REG(0x50000400) = 1u << n;
    if ((REG(channel + 12) & CTRL_FIELDS) != (ctrl & ~1u) ||
        (REG(0x50000400) & (1u << n))) {
        fail();
    }
    REG(channel) = from;
    REG(channel + 4) = to;
    REG(channel + 8) = count;
    __asm__ volatile("dmb" ::: "memory");
    REG(channel + 12) = ctrl;
    while (REG(channel + 12) & (1u << 26)) {
        __asm__ volatile("yield");
    }
    /* MODE0 normal completion; error BUSY0 flush per12.6.7.2. Neither
     * reset nor elapsed time supplies the buffer reuse boundary.
     */
    __asm__ volatile("dmb" ::: "memory");
    t[7] = REG(channel + 12) & CTRL_FIELDS;
    t[8] = REG(0x50000400) & (1u << n);
    t[9] = REG(channel + 8);
    if (t[7] != (ctrl | errors) || t[8] != (1u << n) ||
        REG(0x50000480 + n * 4) != 4) {
        fail();
    }
    for (unsigned j = 0; j < 64; j++) {
        uint8_t expected = 0xa5;
        if (!denied && !direction && j < count * width) {
            unsigned index = kind < 2 ? offset + j : j;
#if REFERENCE_MODE == 1
            if (!kind) {
                index %= 32; /* Wrong: transfer wraps at internal boundary. */
            }
#endif
            expected = kind == 4 ? (0x20070000u >> (j * 8)) :
                       input(core, phase, index);
        }
        if (BYTE(source + j) != input(core, phase, j) ||
            BYTE(dest + j) != expected) {
            fail();
        }
        if (edge_window) {
            uint8_t value = direction ? 0xa5 : input(core, phase, j);
            if (direction && j >= offset && j < offset + count * width) {
                value = input(core, phase, j - offset);
            }
            if (BYTE(window + j) != value) {
                fail();
            }
        }
    }
    if (REG(source - 4) != 0x91e5073b + core ||
        REG(source + 64) != 0x91e5073b + core ||
        REG(dest - 4) != 0x5a96c30d + core ||
        REG(dest + 64) != 0x5a96c30d + core ||
        (edge_window && (REG(window - 4) != 0x6bd193e7 ||
                        (!kind && REG(window + 64) != 0x3a57c90d)))) {
        fail();
    }
    if (denied) {
        r->value[2]++;
        t[10 + direction]++;
    } else {
        if (REG(channel + 8) || REG(channel) != from + count * width ||
            REG(channel + 4) != to + count * width) {
            fail();
        }
        r->value[1]++;
        r->value[3] = REG(channel);
        r->value[4] = REG(channel + 4);
    }
    r->value[0]++;
    r->value[5] = t[7];
    r->value[6] = REG(0x50000480 + n * 4);
    r->value[7] = REG(dest);
}

void main(void)
{
    unsigned core = CORE, n = core ? 15 : 0;
    volatile Result *r = result();
    volatile uint32_t *t = (volatile uint32_t *)(0x20002000 + core * 0x100);
    uint32_t control, ipsr;
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) {
        ((volatile uint32_t *)r)[k] = 0;
    }
    for (unsigned k = 0; k < 12; k++) {
        t[k] = 0;
    }
    r->core = core; r->case_id = 72;
    r->guard0 = 0x13579bdf; r->guard1 = 0x2468ace0;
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
        if (!(REG(0x40020000) & 4)) { fail(); }
        REG(0x40023000) = 4;
        while (!(REG(0x40020008) & 4)) { __asm__ volatile("yield"); }
        if (REG(0x50000468) != 16 || REG(0x50000500)) { fail(); }
        for (unsigned k = 0; k < 8; k++) {
            if (REG(0x50000508 + k * 8) & 1) { fail(); }
        }
        __asm__ volatile("dmb" ::: "memory");
        SYNC = 1;
        __asm__ volatile("dsb" ::: "memory");
    } else {
        /* Shared physical edge windows belong exclusively to core0 first. */
        while (!SYNC || !READY(0)) { __asm__ volatile("yield"); }
        __asm__ volatile("dmb" ::: "memory");
    }
    REG(0x50000480 + n * 4) = 0;
    for (unsigned size = 0; size < 3; size++) {
        for (unsigned direction = 0; direction < 2; direction++) {
            transfer(size, direction, 0, 0x20040000);
            transfer(size, direction, 0, 0x20080000);
            transfer(size, direction, 0, 0x20081000);
            transfer(size, direction, 1, 0x20082000);
            transfer(size, direction, 2, 0x20082000);
            transfer(size, direction, 3, 0x21000000);
        }
    }
    for (unsigned size = 0; size < 3; size++) {
        transfer(size, 0, 4, 0x20000000);
    }
    REG(0x50000010 + n * 64) = r->value[5] & ~1u;
    REG(0x50000400) = 1u << n;
    r->cfsr = REG(0xe000ed28); r->sfsr = REG(0xe000ede4);
    if (r->cfsr || r->sfsr) { fail(); }
    __asm__ volatile("dmb" ::: "memory");
    READY(core) = 1;
    __asm__ volatile("dsb" ::: "memory");
    while (!READY(core ^ 1)) { __asm__ volatile("yield"); }
    __asm__ volatile("dmb" ::: "memory");
    r->done = 0x434f4d50;
    __asm__ volatile("dmb; sev\n.global completed_thread_stop\n"
                     "completed_thread_stop: 1: wfe\nb.w 1b" ::: "memory");
    __builtin_unreachable();
}
