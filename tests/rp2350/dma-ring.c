/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Release8 Table1259: selected low-bit wrap, four address step modes. */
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

static unsigned position(unsigned start, unsigned element, unsigned width,
                         unsigned mode, unsigned ring)
{
    /* Arithmetic oracle: not the device's bitmask/update implementation. */
    int step = mode == 0 ? 0 : mode == 1 ? 1 : mode == 2 ? -1 : 2;
#if REFERENCE_MODE == 1
    if (mode == 2) { step = 1; } /* Wrong: REV never decrements. */
#elif REFERENCE_MODE == 2
    if (mode == 3) { step = 0; } /* Wrong: INCR0/REV1 means fixed. */
#elif REFERENCE_MODE < 0 || REFERENCE_MODE > 3
#error invalid REFERENCE_MODE
#endif
    int offset = start + (int)element * step * (int)width;
    if (ring) {
#if REFERENCE_MODE == 3
        return offset; /* Wrong: ignore selected ring boundary. */
#else
        int span = 1 << ring;
        int base = 0;
        while ((int)start >= base + span) { base += span; }
        offset -= base;
        while (offset < 0) { offset += span; }
        while (offset >= span) { offset -= span; }
        offset += base;
#endif
    }
    return offset;
}

static unsigned pattern(unsigned byte, unsigned phase, unsigned core)
{
    return (byte * 29 + phase * 7 + core * 83 + 0x31) & 255;
}

static uint32_t pattern_word(unsigned byte, unsigned phase, unsigned core)
{
    return pattern(byte, phase, core) | pattern(byte + 1, phase, core) << 8 |
           pattern(byte + 2, phase, core) << 16 |
           pattern(byte + 3, phase, core) << 24;
}

void main(void)
{
    unsigned core = CORE, n = core ? 15 : 0;
    uint32_t ch = 0x50000000 + n * 64, bit = 1u << n;
    uint32_t source = 0x20004000 + core * 0x400;
    uint32_t dest = 0x20005000 + core * 0x400;
    volatile Result *r = result();
    uint32_t expected_words[80];
    uint8_t *expected = (uint8_t *)expected_words;
    uint32_t control, ipsr;
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) {
        ((volatile uint32_t *)r)[k] = 0;
    }
    r->core = core; r->case_id = 74;
    r->guard0 = 0x13579bdf; r->guard1 = 0x2468ace0;
    REG(0xe000ed24) = 0xf0000;
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr"
                     : "=r"(control), "=r"(ipsr));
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
    REG(0x50000480 + n * 4) = 0;
    for (unsigned size = 0; size < 3; size++) {
        unsigned width = 1u << size;
        for (unsigned write_ring = 0; write_ring < 2; write_ring++) {
            for (unsigned setting = 0; setting < 4; setting++) {
                unsigned ring = setting == 0 ? 0 : setting == 1 ? 1 :
                                setting == 2 ? 4 : 8;
                for (unsigned mode = 0; mode < 4; mode++) {
                    unsigned phase = r->value[0];
                    unsigned start = !ring ? 128 : mode == 2 ? 0 :
                                     ring == 1 ? 0 : (1u << ring) - width;
                    unsigned rs = write_ring ? 128 : start;
                    unsigned ws = write_ring ? start : 128;
                    unsigned flags = mode == 0 ? 0 : mode == 1 ? 1 :
                                     mode == 2 ? 3 : 2;
                    uint32_t ctrl = 0x007e0001 | size << 2 | n << 13 |
                        ring << 8 | write_ring << 12 |
                        (write_ring ? 0x10 | (flags & 1) << 6 |
                                      (flags >> 1) << 7 :
                                      0x40 | (flags & 1) << 4 |
                                      (flags >> 1) << 5);
                    /* Previous finite MODE0 completion precedes reuse. */
                    for (unsigned k = 0; k < 80; k++) {
                        REG(source + k * 4) = pattern_word(k * 4, phase, core);
                        REG(dest + k * 4) = 0xa7a7a7a7;
                        expected_words[k] = 0xa7a7a7a7;
                    }
                    for (unsigned e = 0; e < 8; e++) {
                        unsigned w = position(ws, e, width,
                            write_ring ? mode : 1, write_ring ? ring : 0);
                        unsigned rd = position(rs, e, width,
                            write_ring ? 1 : mode, write_ring ? 0 : ring);
                        if (w > 320 - width || rd > 320 - width) { fail(); }
                        for (unsigned lane = 0; lane < width; lane++) {
                            expected[w + lane] = pattern(rd + lane, phase, core);
                        }
                    }
                    REG(source - 4) = 0x61e4a79b; REG(source + 320) = 0xd39a07c5;
                    REG(dest - 4) = 0x5f198c3d; REG(dest + 320) = 0x2a67b095;
                    REG(ch + 16) = ctrl & ~1u;
                    REG(0x50000400) = bit;
                    REG(ch) = source + rs; REG(ch + 4) = dest + ws;
                    REG(ch + 8) = 8;
                    __asm__ volatile("dmb" ::: "memory");
                    REG(ch + 12) = ctrl;
                    while (REG(ch + 12) & (1u << 26)) { __asm__ volatile("yield"); }
                    __asm__ volatile("dmb" ::: "memory");
                    unsigned re = position(rs, 8, width, write_ring ? 1 : mode,
                                           write_ring ? 0 : ring);
                    unsigned we = position(ws, 8, width, write_ring ? mode : 1,
                                           write_ring ? ring : 0);
                    if (REG(ch) != source + re || REG(ch + 4) != dest + we ||
                        REG(ch + 8) || (REG(ch + 12) & 0xe7ffffffu) != ctrl ||
                        (REG(0x50000400) & bit) != bit ||
                        REG(0x50000480 + n * 4) != 4) { fail(); }
                    for (unsigned k = 0; k < 80; k++) {
                        if (REG(source + k * 4) != pattern_word(k * 4, phase, core) ||
                            REG(dest + k * 4) != expected_words[k]) { fail(); }
                    }
                    if (REG(source - 4) != 0x61e4a79b ||
                        REG(source + 320) != 0xd39a07c5 ||
                        REG(dest - 4) != 0x5f198c3d ||
                        REG(dest + 320) != 0x2a67b095) { fail(); }
                    r->value[0]++; r->value[1] = width;
                    r->value[2] = ring; r->value[3] = mode;
                }
            }
        }
    }
    r->value[4] = REG(ch); r->value[5] = REG(ch + 4);
    r->value[6] = REG(ch + 12) & 0xe7ffffffu;
    r->value[7] = REG(dest + 52);
    REG(ch + 16) = r->value[6] & ~1u; REG(0x50000400) = bit;
    r->cfsr = REG(0xe000ed28); r->sfsr = REG(0xe000ede4);
    if (r->cfsr || r->sfsr || (REG(0x50000400) & bit)) { fail(); }
    r->done = 0x434f4d50;
    __asm__ volatile("dmb; sev\n.global completed_thread_stop\n"
                     "completed_thread_stop: 1: wfe\nb.w 1b" ::: "memory");
    __builtin_unreachable();
}
