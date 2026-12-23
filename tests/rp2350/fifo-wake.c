/* SPDX-License-Identifier: GPL-2.0-or-later */
/* B02: disabled Secure FIFO IRQ -> SEVONPEND -> WFE, in both directions.
 * Release8 3.1.5, 3.2/Table95, 3.3 and SCR/Table210. No sleep-time oracle.
 */
#include <stdint.h>

#define REG(a) (*(volatile uint32_t *)(a))
#define CORE REG(0xd0000000)
#define PHASE REG(0x20001200)
#define READY(c) REG(0x20001240 + (c) * 4)
#define FIFO_ST REG(0xd0000050)
#define FIFO_WR REG(0xd0000054)
#define FIFO_RD REG(0xd0000058)
#define PENDING REG(0xe000e200)
#define SCR REG(0xe000ed10)
#define FIFO_IRQS ((1u << 25) | (1u << 27))

/* Altered guests are semantic rejection controls, never production evidence. */
#ifndef WAKE_SCR
#define WAKE_SCR 16
#endif
#ifndef SEND_MODE
#define SEND_MODE 0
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
    /* No intended exception or recovery: no frame reads/edits/status clear. */
    fail();
}

static void publish(uint32_t phase)
{
    __asm__ volatile("dmb" ::: "memory");
    PHASE = phase;
    __asm__ volatile("dsb" ::: "memory");
    /* Deliberately NO SEV: publication is not a wake source. */
}

static void wait_phase(uint32_t phase)
{
    while (PHASE != phase) {
        __asm__ volatile("yield");
    }
    __asm__ volatile("dmb" ::: "memory");
}

static void send(uint32_t phase, uint32_t value)
{
    wait_phase(phase);
#if SEND_MODE == 0
    FIFO_WR = value;
#elif SEND_MODE == 1
    /* Wrong bank still produces an event, but must not pass classification. */
    REG(0xd0020054) = value;
#elif SEND_MODE == 2
    __asm__ volatile("sev" ::: "memory");
#elif SEND_MODE != 3
#error invalid SEND_MODE
#endif
    __asm__ volatile("dsb" ::: "memory");
    wait_phase(phase + 1);
}

__attribute__((noinline)) static void receive(uint32_t phase, uint32_t value)
{
    volatile Result *r = result();
    volatile uint32_t *trace = (volatile uint32_t *)(0x20002000 + CORE * 0x100);
    uint32_t control, ipsr;

    SCR = WAKE_SCR;
    __asm__ volatile("dsb; isb" ::: "memory");
    trace[0] = CORE;
    trace[1] = phase;
    trace[2] = SCR;
    trace[3] = REG(0xe000e100);
    trace[4] = REG(0xe000e104);
    trace[5] = FIFO_ST;
    trace[6] = PENDING & FIFO_IRQS;
    r->value[1] = trace[5];
    if (trace[2] != WAKE_SCR || trace[3] || trace[4] || trace[5] != 2 || trace[6]) {
        fail();
    }
    /* Clear an already-sticky event BEFORE arming the sender. Its polling
     * performs no SEV, LDREX/STREX or interrupt-generating action but FIFO_WR.
     * A request arriving before the next WFE is valid: its event is sticky.
     */
    __asm__ volatile("sev; wfe" ::: "memory");
    publish(phase);
    __asm__ volatile(".global fifo_wait\nfifo_wait: wfe" ::: "memory");
    trace[7] = FIFO_ST;
    trace[8] = PENDING & FIFO_IRQS;
    r->value[2] = trace[7];
    r->value[3] = trace[8];
    r->value[7]++;
    if (trace[7] != 3 || trace[8] != (1u << 25)) {
        fail();
    }
    trace[9] = FIFO_RD;
    trace[10] = FIFO_ST;
    REG(0xe000e280) = 1u << 25;
    __asm__ volatile("dsb; isb" ::: "memory");
    trace[11] = PENDING & FIFO_IRQS;
    trace[12] = SCR;
    __asm__ volatile("mrs %0, ipsr\nmrs %1, control"
                     : "=r"(ipsr), "=r"(control));
    trace[13] = ipsr;
    trace[14] = control;
    trace[15] = phase + 1;
    r->value[0] = trace[9];
    r->value[4] = trace[10];
    r->value[5] = trace[11];
    r->value[6] = trace[12];
    if (trace[9] != value || trace[10] != 2 || trace[11] ||
        trace[12] != WAKE_SCR || ipsr || control) {
        fail();
    }
    SCR = 0;
    __asm__ volatile("dsb; isb" ::: "memory");
    publish(phase + 1);
}

void main(void)
{
    volatile Result *r = result();
    uint32_t core = CORE, control, ipsr;

    for (unsigned k = 0; k < sizeof(*r) / 4; k++) {
        ((volatile uint32_t *)r)[k] = 0;
    }
    r->core = core;
    r->case_id = 69;
    r->guard0 = 0x13579bdf;
    r->guard1 = 0x2468ace0;
    __asm__ volatile("mrs %0, control\nmrs %1, ipsr"
                     : "=r"(control), "=r"(ipsr));
    REG(0xe000ed24) = 0xf0000;
    if (control || ipsr || SCR || REG(0xe000e100) || REG(0xe000e104) ||
        REG(0xe002e100) || REG(0xe002e104) ||
        (REG(0xe000e010) & 3) || (REG(0xe002e010) & 3) ||
        REG(0xe000ed28) || REG(0xe000ede4) ||
        FIFO_ST != 2 || REG(0xd0020050) != 2 || (PENDING & FIFO_IRQS)) {
        fail();
    }
    if (!core) {
        PHASE = 0;
    }
    __asm__ volatile("dmb" ::: "memory");
    READY(core) = 1;
    while (!READY(core ^ 1)) {
        __asm__ volatile("yield");
    }
    __asm__ volatile("dmb" ::: "memory");
    if (!core) {
        receive(1, 0x6ac319e7);
        send(3, 0x91a50317);
    } else {
        send(1, 0x6ac319e7);
        receive(3, 0x91a50317);
    }
    r->cfsr = REG(0xe000ed28);
    r->sfsr = REG(0xe000ede4);
    if (r->cfsr || r->sfsr || SCR || FIFO_ST != 2 ||
        REG(0xd0020050) != 2 || (PENDING & FIFO_IRQS)) {
        fail();
    }
    __asm__ volatile("dmb" ::: "memory");
    r->done = 0x434f4d50;
    /* Both receive windows have closed before completion can send an event. */
    __asm__ volatile("dmb; sev\n.global completed_thread_stop\n"
                     "completed_thread_stop: 1: wfe\nb.w 1b" ::: "memory");
    __builtin_unreachable();
}
