/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Release8 12.6.6.1: actual SU private/public access, not NSP SECCFG writes. */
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
typedef struct Probe { uint32_t armed, address, value, store; } Probe;

static volatile Result *result(void)
{
    return (volatile Result *)(0x20001000 + CORE * 0x100);
}
static volatile Probe *probe(void)
{
    return (volatile Probe *)(0x20001300 + CORE * 0x40);
}
static volatile uint32_t *observations(void)
{
    return (volatile uint32_t *)(0x20002000 + CORE * 0x100);
}

extern uint32_t guarded_load(uint32_t address);
extern void guarded_store(uint32_t address, uint32_t value);
extern void privileged_return(void);
extern char cpu_load_instruction, cpu_store_instruction, cpu_svc_instruction;
__asm__(".text\n.thumb_func\n.global guarded_load\n"
        "guarded_load: mov r2, r0\nldr r0, =0x6d10e953\n"
        ".global cpu_load_instruction\ncpu_load_instruction: ldr r0, [r2]\nbx lr\n"
        ".thumb_func\n.global guarded_store\n"
        "guarded_store:\n.global cpu_store_instruction\n"
        "cpu_store_instruction: str r1, [r0]\nbx lr\n"
        ".thumb_func\n.global privileged_return\n"
        "privileged_return:\n.global cpu_svc_instruction\n"
        "cpu_svc_instruction: svc #0x53\nbx lr\n");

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
    volatile Probe *p = probe();
    uint32_t control;
    __asm__ volatile("mrs %0, control" : "=r"(control));
    if (exception == 11 && p->armed == 2 && r->value[4] == 7 &&
        frame[6] == (uint32_t)&cpu_svc_instruction + 2 &&
        *(uint16_t *)&cpu_svc_instruction == 0xdf53 && control == 1 &&
        (frame[7] & 0x010001ff) == 0x01000000 &&
        !REG(0xe000ed28) && !REG(0xe000ed2c) && !REG(0xe000ede4)) {
        p->armed = 0;
        __asm__ volatile("msr control, %0; isb" :: "r"(0) : "memory");
        return;
    }
    r->faults++; r->exception = exception;
    r->cfsr = REG(0xe000ed28); r->sfsr = REG(0xe000ede4);
    r->bfar = r->cfsr & 0x8000 ? REG(0xe000ed38) : 0;
    uint32_t pc = p->store ? (uint32_t)&cpu_store_instruction :
                             (uint32_t)&cpu_load_instruction;
    if (p->armed != 1 || exception != 5 || control != 1 ||
        r->value[4] < 1 || r->value[4] > 6 ||
        frame[6] != pc || (frame[7] & 0x010001ff) != 0x01000000 ||
        r->cfsr != 0x8200 || r->sfsr || REG(0xe000ed2c) ||
        r->bfar != p->address ||
        (p->store ? frame[0] != p->address || frame[1] != p->value ||
                    *(uint16_t *)pc != 0x6001 :
                    frame[2] != p->address || frame[0] != 0x6d10e953 ||
                    *(uint16_t *)pc != 0x6810)) { fail(); }
    volatile uint32_t *o = observations() + (r->value[4] - 1) * 3;
    o[1] = r->cfsr; o[2] = r->bfar;
    /* Only the exact expected16-bit data operation is skipped/acknowledged. */
    frame[6] = pc + 2; REG(0xe000ed28) = 0x8200;
    __asm__ volatile("dsb; isb" ::: "memory");
    if (REG(0xe000ed28)) { fail(); }
    p->armed = 0;
}

static uint32_t access(unsigned stage, unsigned store, uint32_t address,
                       uint32_t value, unsigned denied)
{
    volatile Result *r = result();
    volatile Probe *p = probe();
    uint32_t control, ipsr, before = r->faults;
    r->value[4] = stage;
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr" : "=r"(control), "=r"(ipsr));
    if (control != 1 || ipsr) { fail(); }
    observations()[(stage - 1) * 3] = control;
    r->value[3] |= 1u << (stage - 1);
    p->address = address; p->value = value; p->store = store;
    p->armed = denied;
    __asm__ volatile("dmb" ::: "memory");
    uint32_t actual = 0;
    if (store) { guarded_store(address, value); }
    else { actual = guarded_load(address); }
    if (p->armed || r->faults != before + denied ||
        (!store && actual != (denied ? 0x6d10e953 : value))) { fail(); }
    r->value[denied ? 2 : 1]++; r->value[0]++;
    return actual;
}

void main(void)
{
    unsigned core = CORE, n = core * 8 + 4;
    uint32_t lower = 0x50000000 + n * 64, higher = lower + 64;
    uint32_t sec = 0x50000480 + n * 4, spare = sec + 8;
    uint32_t base = 0x20004000 + core * 0x400;
    volatile Result *r = result();
    uint32_t control, ipsr;
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) { ((volatile uint32_t *)r)[k] = 0; }
    r->core = core; r->case_id = 83; r->guard0 = 0x13579bdf; r->guard1 = 0x2468ace0;
    for (unsigned k = 0; k < 18; k++) { observations()[k] = 0; }
    REG(0x20001ffc + core * 0x100) = 0x13579bdf;
    REG(0x20002048 + core * 0x100) = 0x2468ace0;
    probe()->armed = 0;
    REG(0xe000ed24) = 0xf0000;
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr" : "=r"(control), "=r"(ipsr));
    if (control || ipsr || REG(0xe000ed28) || REG(0xe000ed2c) || REG(0xe000ede4) ||
        REG(0xe000e100) || REG(0xe000e104) || REG(0xe002e100) || REG(0xe002e104) ||
        (REG(0xe000e010) & 3) || (REG(0xe002e010) & 3)) { fail(); }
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
    if (REG(sec) != 3 || REG(sec + 4) != 3 || REG(spare) != 3 ||
        REG(lower) || REG(higher) || REG(0x50000400) || REG(0x50000500)) { fail(); }
    REG(sec) = 1; REG(spare) = 1;
    REG(lower) = base; REG(higher) = base + 0x100;
    REG(lower + 16) = 0x007e0000 | n << 13;
    REG(higher + 16) = 0x007e0000 | (n + 1) << 13;
    __asm__ volatile("dmb; msr control, %0; isb" :: "r"(1) : "memory");
    access(1, 0, sec + 4, 7, REFERENCE_MODE == 2);
    access(2, 0, lower, base, REFERENCE_MODE == 1);
    access(3, 1, lower, base + 0x200, 0);
    access(4, 0, higher, 0, REFERENCE_MODE == 4 ? 0 : 1);
    access(5, 1, higher, base + 0x300, 1);
    access(6, 1, spare, 0, REFERENCE_MODE == 3 ? 0 : 1);
    r->value[4] = 7; probe()->armed = 2;
    __asm__ volatile("dmb" ::: "memory"); privileged_return();
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr" : "=r"(control), "=r"(ipsr));
    if (control || ipsr || probe()->armed || r->faults != 3 || r->value[3] != 63 ||
        REG(lower) != base + 0x200 || REG(higher) != base + 0x100 ||
        REG(sec) != 5 || REG(sec + 4) != 7 || REG(spare) != 1 ||
        REG(0x50000400) || REG(0xe000ed2c) ||
        REG(0x20001ffc + core * 0x100) != 0x13579bdf ||
        REG(0x20002048 + core * 0x100) != 0x2468ace0) { fail(); }
    for (unsigned k = 0; k < 16; k++) {
        if (REG(0x5000000c + k * 64) & 0x04000001) { fail(); }
    }
    r->value[5] = REG(higher); r->value[6] = REG(lower); r->value[7] = REG(spare);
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
