/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Release8 12.6.6.2/Table1274/1275: actual DMA force write/read/clear. */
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

static void sequence(unsigned level, uint32_t source, uint32_t dest,
                     unsigned read, unsigned denied)
{
    unsigned n = CORE * 8 + level;
    uint32_t ch = 0x50000000 + n * 64, bit = 1u << n;
    uint32_t ctrl = (read ? 0x007e0049 : 0x007e0019) | n << 13;
    REG(ch + 16) = (ctrl & ~1u) | 0x60000000;
    REG(ch) = source; REG(ch + 4) = dest; REG(ch + 8) = 1;
    __asm__ volatile("dmb" ::: "memory"); REG(ch + 12) = ctrl;
    while (REG(ch + 12) & 0x04000000) { __asm__ volatile("yield"); }
    __asm__ volatile("dmb" ::: "memory");
    uint32_t errors = denied ? read ? 0xc0000000 : 0xa0000000 : 0;
    if (REG(ch + 12) != (ctrl | errors) ||
        (REG(0x50000400) & (255u << (CORE * 8))) != bit ||
        REG(0x50000480 + n * 4) != (level | 4)) { fail(); }
    if (!denied && (REG(ch + 8) || REG(ch) != source + (read ? 0 : 4) ||
        REG(ch + 4) != dest + (read ? 4 : 0))) { fail(); }
    /* Error BUSY0 precedes W1C/reprogramming; no exact error pointer/count. */
    REG(ch + 16) = (ctrl & ~1u) | 0x60000000;
    REG(0x50000400) = bit;
    if (REG(0x50000400) & (255u << (CORE * 8))) { fail(); }
    result()->value[denied ? read ? 2 : 3 : 1]++;
}

static void check_banks(unsigned bank, uint32_t expected)
{
    for (unsigned k = 0; k < 4; k++) {
        uint32_t irq = 0x50000400 + k * 16;
        uint32_t value = k == bank ? expected : 0;
        if (REG(irq + 4) || REG(irq + 8) != value || REG(irq + 12) != value) {
            fail();
        }
    }
}

void main(void)
{
    unsigned core = CORE, first = core * 8, victim = first + 4;
    uint32_t source = 0x20004000 + core * 0x400;
    uint32_t dest = 0x20005000 + core * 0x400, mask = 15u << victim;
    volatile Result *r = result();
    uint32_t control, ipsr;
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) { ((volatile uint32_t *)r)[k] = 0; }
    r->core = core; r->case_id = 79; r->guard0 = 0x13579bdf; r->guard1 = 0x2468ace0;
    REG(0xe000ed24) = 0xf0000;
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr" : "=r"(control), "=r"(ipsr));
    if (control || ipsr || REG(0xe000e100) || REG(0xe000e104) ||
        REG(0xe002e100) || REG(0xe002e104) ||
        (REG(0xe000e010) & 3) || (REG(0xe002e010) & 3) ||
        (REG(0xe000e380) & 0x3c00) ||
        REG(0xe000ed28) || REG(0xe000ede4)) { fail(); }
    if (!core) {
        if (!(REG(0x40020000) & 4) || REG(0x40060044) != 0xfc) { fail(); }
        REG(0x40023000) = 4;
        while (!(REG(0x40020008) & 4)) { __asm__ volatile("yield"); }
        if (REG(0x50000468) != 16 || REG(0x50000500)) { fail(); }
        for (unsigned k = 0; k < 8; k++) {
            if (REG(0x50000508 + k * 8) & 1) { fail(); }
        }
        REG(0x40060044) = 0xacce00ff;
        __asm__ volatile("dmb" ::: "memory"); SYNC = 1;
        __asm__ volatile("dsb" ::: "memory");
    } else {
        while (!SYNC || !READY(0)) { __asm__ volatile("yield"); }
        __asm__ volatile("dmb" ::: "memory");
    }
    check_banks(0, 0);
    for (unsigned k = 0; k < 4; k++) {
        REG(0x500004c0 + k * 4) = k;
        REG(0x50000480 + (first + k) * 4) = k;
        REG(0x50000480 + (victim + k) * 4) = k;
        REG(0x50000010 + (victim + k) * 64) = 0x00fe0008 | (victim + k) << 13;
    }
    REG(source) = mask; REG(source + 4) = 0;
    REG(source - 4) = 0x61e4a79b; REG(source + 8) = 0xd39a07c5;
    REG(dest - 4) = 0x5f198c3d; REG(dest + 16) = 0x2a67b095;
    for (unsigned phase = 0; phase < 16; phase++) {
        unsigned level = phase % 4, bank = phase / 4, denied = level < bank;
        uint32_t irq = 0x50000400 + bank * 16;
        uint32_t visible = ((1u << (bank + 1)) - 1) << victim;
        uint32_t forced = denied ? 0 : visible;
        for (unsigned k = 0; k < 4; k++) { REG(dest + k * 4) = 0x9381a7c5u + k; }
        r->value[4] = 1;
        sequence(level, source, irq + 8, 0, denied);
        uint32_t expected = forced;
#if REFERENCE_MODE == 1
        expected = denied ? 0 : mask; /* Wrong: INTF ignores bank visibility. */
#elif REFERENCE_MODE < 0 || REFERENCE_MODE > 3
#error invalid REFERENCE_MODE
#endif
        check_banks(bank, expected);
        r->value[4] = 2;
        REG(irq + 12) = mask; /* Raw W1C must not clear independent INTF. */
#if REFERENCE_MODE == 2
        expected = 0; /* Wrong: acknowledging INTS clears force. */
#endif
        check_banks(bank, expected);
        r->value[4] = 3;
        sequence(level, irq + 8, dest + level * 4, 1, denied);
        uint32_t readback = visible;
#if REFERENCE_MODE == 3
        readback = ((1u << (level + 1)) - 1) << victim;
#endif
        for (unsigned k = 0; k < 4; k++) {
            expected = !denied && k == level ? readback : 0x9381a7c5u + k;
            if (REG(dest + k * 4) != expected) { fail(); }
        }
        check_banks(bank, forced);
        r->value[4] = 4;
        sequence(level, source + 4, irq + 8, 0, denied);
        check_banks(bank, 0);
        if (REG(source) != mask || REG(source + 4) ||
            REG(source - 4) != 0x61e4a79b || REG(source + 8) != 0xd39a07c5 ||
            REG(dest - 4) != 0x5f198c3d || REG(dest + 16) != 0x2a67b095) { fail(); }
        for (unsigned k = 0; k < 4; k++) {
            if (REG(0x50000480 + (victim + k) * 4) != (k | 4) ||
                REG(0x5000000c + (victim + k) * 64) !=
                    (0x00fe0008 | (victim + k) << 13)) { fail(); }
        }
        r->value[0]++;
    }
    r->value[5] = REG(dest + 12);
    r->value[6] = REG(0x5000000c + (first + 3) * 64);
    r->value[7] = REG(0x50000400) & (255u << first);
    for (unsigned k = 0; k < 4; k++) { REG(0x500004c0 + k * 4) = 3; }
    __asm__ volatile("dmb" ::: "memory"); READY(core) = 1;
    __asm__ volatile("dsb" ::: "memory");
    while (!READY(0) || !READY(1)) { __asm__ volatile("yield"); }
    if (!core) { REG(0x40060044) = 0xacce00fc; }
    REG(0xe000e280) = 0x3c00;
    r->cfsr = REG(0xe000ed28); r->sfsr = REG(0xe000ede4);
    if (r->value[7] || r->cfsr || r->sfsr ||
        (REG(0xe000e200) & 0x3c00)) { fail(); }
    r->done = 0x434f4d50;
    __asm__ volatile("dmb; sev\n.global completed_thread_stop\n"
                     "completed_thread_stop: 1: wfe\nb.w 1b" ::: "memory");
    __builtin_unreachable();
}
