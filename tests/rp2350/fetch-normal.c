/* SPDX-License-Identifier: GPL-2.0-or-later */
/* S01: explicit NormalNC control, not an oracle change to Device14/27. */
#include <stdint.h>
#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define PHASE REG(0x20002200 + CORE * 4)
#define MPU REG(0xe000ed94)
#define RNR REG(0xe000ed98)
#define RBAR REG(0xe000ed9c)
#define RLAR REG(0xe000eda0)
#define MAIR REG(0xe000edc0)
#define CFSR REG(0xe000ed28)
#define SFSR REG(0xe000ede4)

typedef struct Result {
    uint32_t done, core, case_id, guard0, value[8];
    uint32_t faults, exception, cfsr, sfsr, bfar, guard1;
} Result;

/* Each phase: actual CTRL/RNR/RBAR/RLAR/MAIR/CONTROL/IPSR, then outcome/frame.
 * Kept outside the public18-word row; runner checks every word independently.
 */
typedef struct Phase {
    uint32_t phase, ctrl, rnr, rbar, rlar, mair, control, ipsr;
    uint32_t returned, exception, cfsr, sfsr, pc, lr, exc_return, count;
} Phase;

extern uint32_t probe_fetch(uint32_t);
extern void fetch_resume(void);

static volatile Result *result(void)
{
    return (volatile Result *)(0x20001000 + CORE * 0x100);
}

static volatile Phase *trace(void)
{
    return (volatile Phase *)(0x20002000 + CORE * 0x100) + PHASE - 1;
}

__attribute__((noreturn, noinline)) static void fail(void)
{
    result()->guard0 = 0;
    __asm__ volatile(".global unexpected_fault_stop\n"
                     "unexpected_fault_stop: 1: wfe\nb.w 1b" ::: "memory");
    __builtin_unreachable();
}

static uint32_t control(void)
{
    uint32_t value;
    __asm__ volatile("mrs %0, control" : "=r"(value));
    return value;
}

static uint32_t ipsr(void)
{
    uint32_t value;
    __asm__ volatile("mrs %0, ipsr" : "=r"(value));
    return value;
}

static void check_config(uint32_t exception)
{
    uint32_t slot = 0x20004000 + CORE * 0x100;
    uint32_t base = PHASE == 3 ? 0x400e0000 : slot;
    if (MPU != 5 || RNR != 0 || RBAR != (base | (PHASE == 2)) ||
        RLAR != (base | 1) || MAIR != 0x44 || control() || ipsr() != exception) {
        fail();
    }
}

void record_fault(uint32_t *frame, uint32_t exception, uint32_t exc_return)
{
    volatile Result *r = result();
    uint32_t phase = PHASE;
    uint32_t expected_exception = phase == 2 ? 4 : 5;
    uint32_t syndrome = phase == 2 ? 1 : 0x100;
    uint32_t pc = phase == 2 ? 0x20004000 + CORE * 0x100 : 0x400e0000;
    uint32_t top = 0x20080000 - CORE * 0x1000;

    /* Reject before reading an unclassified frame, changing PC/status or returning. */
    if ((phase != 2 && phase != 3) || exception != expected_exception ||
        exc_return != 0xfffffff9 || (uint32_t)frame < top - 0x800 ||
        (uint32_t)frame > top - 32 || ((uint32_t)frame & 7) ||
        r->faults != phase - 2 || CFSR != syndrome || SFSR) {
        fail();
    }
    check_config(exception);
    if (frame[6] != pc || frame[5] != ((uint32_t)fetch_resume | 1) ||
        frame[0] != (pc | 1) || (frame[7] & 0x0700ffff) != 0x01000000) {
        fail();
    }
    volatile Phase *p = trace();
    p->exception = exception;
    p->cfsr = CFSR;
    p->sfsr = SFSR;
    p->pc = frame[6];
    p->lr = frame[5];
    p->exc_return = exc_return;
    p->count = ++r->faults;
    r->exception = exception;
    r->cfsr |= syndrome;
    /* Only this exact classified fetch may recover to the known wrapper POP. */
    CFSR = syndrome;
    __asm__ volatile("dsb; isb" ::: "memory");
    frame[6] = (uint32_t)fetch_resume & ~1u;
}

void main(void)
{
    volatile Result *r = result();
    uint32_t slot = 0x20004000 + CORE * 0x100;
    for (unsigned k = 0; k < sizeof(*r) / 4; k++) {
        ((volatile uint32_t *)r)[k] = 0;
    }
    r->core = CORE;
    r->case_id = 68;
    r->guard0 = 0x13579bdf;
    r->guard1 = 0x2468ace0;
    if (control() || ipsr() || CFSR || SFSR || REG(0xe000ed90) != 0x800) {
        fail();
    }
    /* Both MPU banks/SAU unused regions require independent canonical preflight.
     * This image changes only Secure region0, and checks all other S regions off.
     */
    MPU = 0;
    for (unsigned k = 1; k < 8; k++) {
        RNR = k;
        if (RLAR & 1) {
            fail();
        }
    }
    RNR = 0;
    REG(0xe000ed24) = 0xf0000;
    /* DDI0553A.m D1.2.144 pp1077–78: Outer4 + Inner4 = NormalNC0x44. */
    MAIR = 0x44;
    REG(slot) = 0x4770205a; /* MOVS r0,#0x5a; BX LR. No peripheral side effect. */
    REG(0x400e0000) = 0x4770205a; /* Shared identical word; preserve before reset. */
    for (unsigned phase = 1; phase <= 3; phase++) {
        PHASE = phase;
        volatile Phase *p = trace();
        for (unsigned k = 0; k < sizeof(*p) / 4; k++) {
            ((volatile uint32_t *)p)[k] = 0;
        }
        MPU = 0;
        __asm__ volatile("dsb; isb" ::: "memory");
        uint32_t base = phase == 3 ? 0x400e0000 : slot;
        RBAR = base | (phase == 2);
        RLAR = base | 1;
        MPU = 5;
        __asm__ volatile("dsb; isb" ::: "memory");
        check_config(0);
        p->phase = phase;
        p->ctrl = MPU;
        p->rnr = RNR;
        p->rbar = RBAR;
        p->rlar = RLAR;
        p->mair = MAIR;
        p->control = control();
        p->ipsr = ipsr();
        if (REG(base) != 0x4770205a || CFSR || SFSR) {
            fail();
        }
        uint32_t returned = probe_fetch(base | 1);
        if (phase == 1) {
            p->returned = returned;
            p->cfsr = CFSR;
            p->sfsr = SFSR;
            r->value[0] = returned;
            if (returned != 0x5a || r->faults) {
                fail();
            }
        } else if (r->faults != phase - 1) {
            fail(); /* Absent denial executes only the harmless probe, then FAIL. */
        }
        if (CFSR || SFSR) {
            fail();
        }
    }
    volatile Phase *phases = (volatile Phase *)(0x20002000 + CORE * 0x100);
    r->value[1] = phases[1].exception;
    r->value[2] = phases[1].cfsr;
    r->value[3] = phases[2].exception;
    r->value[4] = phases[2].cfsr;
    r->value[5] = MAIR;
    r->value[6] = RBAR;
    r->value[7] = RLAR;
    r->sfsr = SFSR;
    check_config(0);
    __asm__ volatile("dmb" ::: "memory");
    r->done = 0x434f4d50;
    __asm__ volatile("dmb; sev\n.global completed_thread_stop\n"
                     "completed_thread_stop: 1: wfe\nb.w 1b" ::: "memory");
    __builtin_unreachable();
}
