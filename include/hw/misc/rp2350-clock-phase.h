/*
 * Retained Q32-cycle phases for the RP2350 XIP/QMI functional schedulers.
 * Not serial edge timing or a physical clock-gate model.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_MISC_RP2350_CLOCK_PHASE_H
#define HW_MISC_RP2350_CLOCK_PHASE_H

#include "qemu/host-utils.h"
#include "qemu/timer.h"
#include "hw/core/clock.h"

typedef struct RP2350ClockPhase {
    uint64_t remaining;
    int64_t epoch;
} RP2350ClockPhase;

static inline void rp2350_phase_start(RP2350ClockPhase *p, unsigned cycles)
{
    p->remaining = (uint64_t)cycles << 32;
    p->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
}

/* Call before replacing the input period, including a change to/from zero. */
static inline void rp2350_phase_sync(RP2350ClockPhase *p, Clock *clk)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t period = clock_get(clk);

    if (p->remaining && period) {
        uint64_t lo = 0, hi = now - p->epoch;

        /* (elapsed ns << 64) / Q32 period gives elapsed Q32 cycles.
         * A quotient wider than64 bits necessarily exhausts this phase. */
        if (hi >= period) {
            p->remaining = 0;
        } else {
            divu128(&lo, &hi, period);
            p->remaining -= MIN(lo, p->remaining);
        }
    }
    p->epoch = now;
}

static inline void rp2350_phase_schedule(RP2350ClockPhase *p, QEMUTimer *timer,
                                         Clock *clk)
{
    uint64_t lo, hi, ns;

    timer_del(timer);
    p->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (!p->remaining || !clock_is_enabled(clk)) {
        return;
    }
    /* Q32 cycles times Q32 ns/cycle, rounded up. No fabricated completion
     * at the virtual-time horizon if the real deadline cannot be armed. */
    mulu64(&lo, &hi, p->remaining, clock_get(clk));
    ns = hi + (lo != 0);
    if (ns <= INT64_MAX - p->epoch) {
        timer_mod(timer, p->epoch + ns);
    }
}

#endif
