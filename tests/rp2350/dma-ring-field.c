/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Release8 Table1259: remaining RING_SIZE encodings and retained high bits. */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define SYNC REG(0x20001200)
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
    r->faults++; r->exception = exception;
    r->cfsr = REG(0xe000ed28); r->sfsr = REG(0xe000ede4);
    r->bfar = r->cfsr & 0x8000 ? REG(0xe000ed38) : 0;
    fail();
}

static unsigned position(unsigned bits, unsigned mode, unsigned element)
{
    int span = 1 << bits;
    int start = mode == 2 ? 0 : span - 4;
    int offset = start + (int)element * (mode == 2 ? -4 : mode == 3 ? 8 : 4);
#if REFERENCE_MODE == 1
    return offset; /* Wrong: no wrapping. */
#elif REFERENCE_MODE == 2
    if (bits == 15) {
        /* Wrong: top RING_SIZE bit lost, preserving a smaller region's base. */
        span = 1 << 7;
        int base = start / span * span;
        offset -= base;
        while (offset < 0) { offset += span; }
        while (offset >= span) { offset -= span; }
        return base + offset;
    }
#elif REFERENCE_MODE < 0 || REFERENCE_MODE > 3
#error invalid REFERENCE_MODE
#endif
    while (offset < 0) { offset += span; }
    while (offset >= span) { offset -= span; }
    return offset;
}

static uint32_t pattern(unsigned word, unsigned phase, unsigned core)
{
    return 0x714b09d3u + core * 0x01020304 + phase * 0x10001 + word * 0x0305070b;
}

static uint32_t initial(int offset, unsigned span, unsigned phase,
                        unsigned core, unsigned write_ring)
{
    if (offset < 0 || offset >= (int)span) {
        return 0xe17539abu ^ (uint32_t)offset ^ core;
    }
    return write_ring ? 0xa79c13e5u ^ offset : pattern(offset / 4, phase, core);
}

void main(void)
{
    static const uint8_t sizes[] = {2, 3, 5, 6, 7, 9, 10, 11, 12, 13, 14, 15};
    unsigned core = CORE, n = core ? 15 : 0;
    uint32_t ch = 0x50000000 + n * 64, bit = 1u << n;
    uint32_t arena = 0x20010000 + core * 0x20000;
    uint32_t source = 0x20004000 + core * 0x400;
    uint32_t dest = 0x20005000 + core * 0x400;
    volatile Result *r = result();
    uint32_t control, ipsr;
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) { ((volatile uint32_t *)r)[k] = 0; }
    r->core = core; r->case_id = 77; r->guard0 = 0x13579bdf; r->guard1 = 0x2468ace0;
    REG(0xe000ed24) = 0xf0000;
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr" : "=r"(control), "=r"(ipsr));
    if (control || ipsr || REG(0xe000e100) || REG(0xe000e104) ||
        REG(0xe002e100) || REG(0xe002e104) ||
        (REG(0xe000e010) & 3) || (REG(0xe002e010) & 3) ||
        REG(0xe000ed28) || REG(0xe000ede4)) { fail(); }
    if (!core) {
        if (!(REG(0x40020000) & 4)) { fail(); }
        REG(0x40023000) = 4;
        while (!(REG(0x40020008) & 4)) { __asm__ volatile("yield"); }
        if (REG(0x50000468) != 16 || REG(0x50000500)) { fail(); }
        for (unsigned k = 0; k < 8; k++) {
            if (REG(0x50000508 + k * 8) & 1) { fail(); }
        }
        __asm__ volatile("dmb" ::: "memory"); SYNC = 1;
        __asm__ volatile("dsb" ::: "memory");
    } else {
        while (!SYNC) { __asm__ volatile("yield"); }
        __asm__ volatile("dmb" ::: "memory");
    }
    for (unsigned phase = 0; phase < 28; phase++) {
        unsigned bits = phase < 24 ? sizes[phase / 2] : 15;
        unsigned mode = phase < 24 ? 1 : phase < 26 ? 2 : 3;
        unsigned wr = phase & 1, span = 1u << bits;
        unsigned start = mode == 2 ? 0 : span - 4;
        unsigned flags = mode == 2 ? 3 : mode == 3 ? 2 : 1;
        uint32_t ctrl = 0x007e0009 | n << 13 | bits << 8 | wr << 12 |
            (wr ? 0x10 | (flags & 1) << 6 | (flags >> 1) << 7 :
                  0x40 | (flags & 1) << 4 | (flags >> 1) << 5);
        /* Two 32B edge windows, including 16B exterior guards. Small
         * spans overlap; initial() makes every duplicate store identical.
         * The unvisited interior of large rings is not a checked buffer.
         */
        for (unsigned edge = 0; edge < 2; edge++) {
            for (int k = -16; k < 16; k += 4) {
                int offset = (edge ? (int)span : 0) + k;
                REG(arena + offset) = initial(offset, span, phase, core, wr);
            }
        }
        for (unsigned k = 0; k < 8; k++) {
            REG(source + k * 4) = pattern(k, phase, core);
            REG(dest + k * 4) = 0xa7a7a7a7;
        }
        REG(source - 4) = 0x61e4a79b; REG(source + 32) = 0xd39a07c5;
        REG(dest - 4) = 0x5f198c3d; REG(dest + 32) = 0x2a67b095;
        REG(ch + 16) = ctrl & ~1u; REG(0x50000400) = bit;
        REG(ch) = wr ? source : arena + start;
        REG(ch + 4) = wr ? arena + start : dest;
        REG(ch + 8) = 3;
        __asm__ volatile("dmb" ::: "memory"); REG(ch + 12) = ctrl;
        while (REG(ch + 12) & 0x04000000) { __asm__ volatile("yield"); }
        __asm__ volatile("dmb" ::: "memory");
        uint32_t next = arena + position(bits, mode, 3);
#if REFERENCE_MODE == 3
        next -= arena; /* Wrong: wrapping clears the retained high bits. */
#endif
        if (REG(ch) != (wr ? source + 12 : next) ||
            REG(ch + 4) != (wr ? next : dest + 12) || REG(ch + 8) ||
            REG(ch + 12) != ctrl || (REG(0x50000400) & bit) != bit ||
            REG(0x50000480 + n * 4) != 7) { fail(); }
        for (unsigned k = 0; k < 8; k++) {
            uint32_t expected = !wr && k < 3 ?
                pattern(position(bits, mode, k) / 4, phase, core) : 0xa7a7a7a7;
            if (REG(source + k * 4) != pattern(k, phase, core) ||
                REG(dest + k * 4) != expected) { fail(); }
        }
        for (unsigned edge = 0; edge < 2; edge++) {
            for (int k = -16; k < 16; k += 4) {
                int offset = (edge ? (int)span : 0) + k;
                uint32_t expected = initial(offset, span, phase, core, wr);
                if (wr) {
                    for (unsigned e = 0; e < 3; e++) {
                        if (offset >= 0 && (unsigned)offset == position(bits, mode, e)) {
                            expected = pattern(e, phase, core);
                        }
                    }
                }
                if (REG(arena + offset) != expected) { fail(); }
            }
        }
        if (REG(source - 4) != 0x61e4a79b || REG(source + 32) != 0xd39a07c5 ||
            REG(dest - 4) != 0x5f198c3d || REG(dest + 32) != 0x2a67b095) { fail(); }
        r->value[0]++; r->value[1] = bits; r->value[2] = wr; r->value[3] = mode;
    }
    r->value[4] = REG(ch); r->value[5] = REG(ch + 4); r->value[6] = REG(ch + 12);
    r->value[7] = REG(arena + 12);
    REG(ch + 16) = r->value[6] & ~1u; REG(0x50000400) = bit;
    r->cfsr = REG(0xe000ed28); r->sfsr = REG(0xe000ede4);
    if (r->cfsr || r->sfsr || (REG(0x50000400) & bit)) { fail(); }
    r->done = 0x434f4d50;
    __asm__ volatile("dmb; sev\n.global completed_thread_stop\n"
                     "completed_thread_stop: 1: wfe\nb.w 1b" ::: "memory");
    __builtin_unreachable();
}
