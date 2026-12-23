/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Release8 Tables1253/1292: alias decoding, successful-write LOCK, reset. */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define SYNC REG(0x20001200)
#define READY(c) REG(0x20001210 + (c) * 4)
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
                     "unexpected_fault_stop: 1: wfe\nb.w 1b" ::: "memory");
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

static void sequence(unsigned level, uint32_t source, uint32_t dest, unsigned denied)
{
    unsigned n = CORE * 8 + level;
    uint32_t ch = 0x50000000 + n * 64, bit = 1u << n;
    uint32_t ctrl = 0x007e0019 | n << 13;
    REG(0x50000480 + n * 4) = level;
    REG(ch + 16) = (ctrl & ~1u) | 0x60000000;
    REG(ch) = source; REG(ch + 4) = dest; REG(ch + 8) = 1;
    __asm__ volatile("dmb" ::: "memory"); REG(ch + 12) = ctrl;
    while (REG(ch + 12) & 0x04000000) { __asm__ volatile("yield"); }
    __asm__ volatile("dmb" ::: "memory");
    if (REG(ch + 12) != (ctrl | (denied ? 0xa0000000 : 0)) ||
        REG(0x50000400) != bit || REG(0x50000480 + n * 4) != (level | 4)) { fail(); }
    if (!denied && (REG(ch) != source + 4 || REG(ch + 4) != dest ||
                    REG(ch + 8))) { fail(); }
    REG(ch + 16) = (ctrl & ~1u) | 0x60000000;
    REG(0x50000400) = bit;
    if (REG(0x50000400)) { fail(); }
    result()->value[denied ? 3 : 1]++;
}

/* A full block reset is permitted only with all channels idle, never ABORT. */
static void reset_idle(void)
{
    if (REG(0x50000464) || REG(0x50000400)) { fail(); }
    for (unsigned n = 0; n < 16; n++) {
        if (REG(0x5000000c + n * 64) & 0x04000001) { fail(); }
    }
    REG(0x40022000) = 4;
    if (!(REG(0x40020000) & 4)) { fail(); }
    while (REG(0x40020008) & 4) { __asm__ volatile("yield"); }
    REG(0x40023000) = 4;
    while (!(REG(0x40020008) & 4)) { __asm__ volatile("yield"); }
    for (unsigned n = 0; n < 16; n++) {
        uint32_t ch = 0x50000000 + n * 64;
        if (REG(ch) || REG(ch + 4) || REG(ch + 8) || REG(ch + 12) ||
            REG(0x50000480 + n * 4) != 3 ||
            REG(0x50000800 + n * 64) || REG(0x50000804 + n * 64)) { fail(); }
    }
    for (unsigned k = 0; k < 4; k++) {
        if (REG(0x50000404 + k * 16) || REG(0x50000408 + k * 16) ||
            REG(0x5000040c + k * 16) || REG(0x500004c0 + k * 4) != 3) { fail(); }
    }
    if (REG(0x50000400) || REG(0x50000464) || REG(0x50000500) ||
        REG(0x500004d0) != 0x3ff || REG(0x40060044) != 0xff) { fail(); }
    for (unsigned k = 0; k < 8; k++) {
        if (REG(0x50000504 + k * 8) || REG(0x50000508 + k * 8)) { fail(); }
    }
    result()->value[7]++;
}

/* Table1253 orders: R/W/N/C, C/R/W/N, C/N/R/W, C/W/N/R. */
static const uint8_t order[16] = {0,1,2,3, 3,0,1,2, 3,2,0,1, 3,1,2,0};

static void check_target(uint32_t ch, unsigned reg, uint32_t value)
{
#if REFERENCE_MODE == 4
    if (result()->value[0] == 9 && reg == 2) { reg = 0; } /* Wrong AL2 count map. */
#endif
    for (unsigned k = 0; k < 16; k++) {
        unsigned logical = order[k];
        uint32_t expected = logical == reg && reg != 2 ? value : 0;
        if (REG(ch + k * 4) != expected) { fail(); }
    }
    if (REG(ch + 0x804) != (reg == 2 ? value : 0)) { fail(); }
}

void main(void)
{
    unsigned core = CORE, victim = core * 8 + 4;
    uint32_t source = 0x20004000 + core * 0x400;
    uint32_t ch = 0x50000000 + victim * 64, sec = 0x50000480 + victim * 4;
    volatile Result *r = result();
    uint32_t control, ipsr;
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) { ((volatile uint32_t *)r)[k] = 0; }
    r->core = core; r->case_id = 82; r->guard0 = 0x13579bdf; r->guard1 = 0x2468ace0;
    REG(0xe000ed24) = 0xf0000;
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr" : "=r"(control), "=r"(ipsr));
    if (control || ipsr || REG(0xe000e100) || REG(0xe000e104) ||
        REG(0xe002e100) || REG(0xe002e104) ||
        (REG(0xe000e010) & 3) || (REG(0xe002e010) & 3) ||
        REG(0xe000ed28) || REG(0xe000ede4)) { fail(); }
    if (!core) {
        if (!(REG(0x40020000) & 4) || REG(0x40060044) != 0xfc) { fail(); }
        REG(0x40023000) = 4;
        while (!(REG(0x40020008) & 4)) { __asm__ volatile("yield"); }
        REG(0x40060044) = 0xacce00ff;
        __asm__ volatile("dmb" ::: "memory"); SYNC = 1;
        __asm__ volatile("dsb" ::: "memory");
    } else {
        while (!SYNC || !READY(0)) { __asm__ volatile("yield"); }
        __asm__ volatile("dmb" ::: "memory");
    }
    REG(source + 4) = 0;
    REG(source - 4) = 0x61e4a79b; REG(source + 8) = 0xd39a07c5;
    for (unsigned phase = 0; phase < 16; phase++) {
        reset_idle();
        unsigned reg = order[phase];
        uint32_t value = reg < 2 ? source + 0x80 + phase * 4 :
                         reg == 2 ? 5 : 0x007e0000 | victim << 13;
        REG(source) = value;
        r->value[4] = 1;
        sequence(0, source, ch + phase * 4, 1);
        if (REG(sec) != (REFERENCE_MODE == 1 ? 7 : 3)) { fail(); }
        check_target(ch, 4, 0);
        r->value[4] = 2;
        sequence(3, source, ch + phase * 4, 0);
        if (REG(sec) != (REFERENCE_MODE == 2 && phase >= 4 ? 3 : 7)) { fail(); }
        check_target(ch, reg, value);
        r->value[4] = 3;
        sequence(3, source + 4, sec, 0);
        if (REG(sec) != (REFERENCE_MODE == 3 ? 0 : 7)) { fail(); }
        check_target(ch, reg, value);
        if (REG(source) != value || REG(source + 4) ||
            REG(source - 4) != 0x61e4a79b || REG(source + 8) != 0xd39a07c5) { fail(); }
        r->value[0]++;
    }
    r->value[5] = REG(sec); r->value[6] = REG(ch);
    r->value[4] = 4; reset_idle();
    __asm__ volatile("dmb" ::: "memory"); READY(core) = 1;
    __asm__ volatile("dsb" ::: "memory");
    while (!READY(0) || !READY(1)) { __asm__ volatile("yield"); }
    if (!core) { REG(0x40060044) = 0xacce00fc; }
    r->cfsr = REG(0xe000ed28); r->sfsr = REG(0xe000ede4);
    if (r->cfsr || r->sfsr) { fail(); }
    r->done = 0x434f4d50;
    __asm__ volatile("dmb; sev\n.global completed_thread_stop\n"
                     "completed_thread_stop: 1: wfe\nb.w 1b" ::: "memory");
    __builtin_unreachable();
}
