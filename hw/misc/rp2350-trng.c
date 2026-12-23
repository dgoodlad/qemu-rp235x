/*
 * RP2350 TRNG digital model, never a physical entropy-quality model.
 * Contract and synthetic health boundary: docs/specs/rp2350-trng.rst.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/guest-random.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/host-utils.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "hw/core/resettable.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/irq.h"
#include "hw/core/cpu.h"
#include "hw/core/qdev-properties.h"

#define TYPE_RP2350_TRNG "rp2350-trng"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350TRNG, RP2350_TRNG)

struct RP2350TRNG {
    SysBusDevice parent;
    MemoryRegion mmio;
    Clock *clk;
    QEMUTimer *timer;
    uint32_t imr, isr, config, sample_count, debug, ehr[6];
    uint16_t autocorr_tries;
    uint8_t autocorr_fails, consecutive_fails;
    bool health_failure[3];
    qemu_irq irq;
    /* Q22 sampling cycles: 768 * 2^32 cycles, the largest checked
     * candidate, fits in 64 bits. */
    uint64_t remaining;
    int64_t last_ns;
    bool enabled, valid, held, entropy_failed, measured_health;
};

static void trng_irq(RP2350TRNG *s)
{
    qemu_set_irq(s->irq, (s->isr & ~s->imr & 0xf) != 0);
}

static void trng_schedule(RP2350TRNG *s)
{
    uint64_t lo, hi, ns;

    timer_del(s->timer);
    s->last_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (s->remaining && clock_is_enabled(s->clk)) {
        /* Q22 cycles times Q32 ns/cycle gives Q54 ns. Keep unrepresentable
         * deadlines pending without a timer, never publish a sample early. */
        mulu64(&lo, &hi, s->remaining, clock_get(s->clk));
        if (hi >> 53) {
            return;
        }
        ns = (hi << 10) | (lo >> 54);
        if (lo & MAKE_64BIT_MASK(0, 54)) {
            ns++;
        }
        if (ns > INT64_MAX - s->last_ns) {
            return;
        }
        timer_mod(s->timer, s->last_ns + ns);
    }
}

static void trng_collect(RP2350TRNG *s)
{
    if (s->enabled && !s->valid && !s->entropy_failed && !(s->isr & 2) &&
        !s->remaining) {
        /* Scheduling model, not an entropy-rate or silicon-cycle claim.
         * A2 measurement at SAMPLE_CNT1 100: bypass (DEBUG 0xe) within
         * 19,419 cycles; all checks on (DEBUG 0) 61,997 and 77,829. With
         * the von Neumann stage enabled the sampling term is quadrupled (its
         * expected cost for an unbiased source, inside the measured range).
         * Only DEBUG 0/0xe were measured; attributing the slowdown to bit1
         * alone is extrapolated. Sampled at the start of each candidate. */
        uint64_t cycles = 192 * ((uint64_t)s->sample_count + 1) *
                          (s->debug & 2 ? 1 : 4) + 43;

        s->remaining = cycles << 22;
        trng_schedule(s);
    }
}

/*
 * Opt-in threshold law (docs/specs/rp2350-trng.rst), a regression guard
 * rather than a silicon failure-rate model: an autocorrelation trial fails
 * when the evidence puts its pass probability below 1e-3. Quiet means every
 * core is halted (WFI/WFE, off or parked) when the trial completes; any
 * running core counts as busy.
 * - Quiet 25: fails (Embassy, core in WFE: never completes). Quiet 50
 *   passes (Embassy: 761 ms per 1024 bytes, about 1 trial in 80).
 *   Log-linear between them, from an assumed 1-in-4000 anchor at 25,
 *   crosses 1e-3 at 34: extrapolated.
 * - Busy 25: fails, chosen as the guard. An A2 chip (polled on core
 *   0 under SWD) latched AUTOCORR_ERR twice, and firmware on A4 stalled on
 *   2 boots in 10 (inferred health failures). Two A4 boots at 25 were fast,
 *   and Embassy says 25 works while busy. Busy 200 passes (A4: 30+
 *   boots without an autocorrelation restart). A
 *   busy core is not worse than a quiet one, and no busy point lies
 *   between, so 26 and up pass: extrapolated.
 */
static bool trng_measured_failure(RP2350TRNG *s)
{
    CPUState *cpu;
    bool quiet = true;

    if (!s->measured_health) {
        return false;
    }
    CPU_FOREACH(cpu) {
        quiet &= qatomic_read(&cpu->halted) != 0;
    }
    return s->sample_count <= (quiet ? 33 : 25);
}

static bool trng_health_passes(RP2350TRNG *s)
{
    bool pass = true;

    /* Synthetic outcomes, not statistical tests of host-random bytes. */
    if (!(s->debug & 8)) {
        bool fail = s->health_failure[0] || trng_measured_failure(s);

        if (s->autocorr_tries < 0x3fff && s->autocorr_fails < 0xff) {
            s->autocorr_tries++;
            s->autocorr_fails += fail;
        }
        s->consecutive_fails = fail ? s->consecutive_fails + 1 : 0;
        if (s->consecutive_fails == 4) {
            s->isr |= 2;
        }
        pass = !fail;
    }
    if (!(s->debug & 4) && s->health_failure[1]) {
        s->isr |= 4;
        pass = false;
    }
    if (!(s->debug & 2) && s->health_failure[2]) {
        s->isr |= 8;
        pass = false;
    }
    return pass;
}

static void trng_complete(void *opaque)
{
    RP2350TRNG *s = opaque;
    Error *err = NULL;
    uint8_t bytes[24];
    unsigned i;

    s->remaining = 0;
    /* QEMU host entropy, or explicit -seed mode; no implicit PRNG fallback. */
    if (qemu_guest_getrandom(bytes, sizeof(bytes), &err) < 0) {
        error_report_err(err);
        s->entropy_failed = true;
        return;
    }
    if (!trng_health_passes(s)) {
        trng_irq(s);
        trng_collect(s);
        return;
    }
    for (i = 0; i < 6; i++) {
        s->ehr[i] = ldl_le_p(bytes + i * 4);
    }
    s->valid = true;
    s->isr |= 1;
    trng_irq(s);
}

static void trng_clock(void *opaque, ClockEvent event)
{
    RP2350TRNG *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (event == ClockPreUpdate && s->remaining && clock_is_enabled(s->clk)) {
        if (timer_pending(s->timer) && timer_expire_time_ns(s->timer) <= now) {
            timer_del(s->timer);
            trng_complete(s);
        } else {
            uint64_t elapsed = now - s->last_ns;
            uint64_t lo = elapsed << 54, hi = elapsed >> 10;

            /* Old period, before replacement: Q22 cycles elapsed. Work is
             * still pending even if its deadline could not fit a timer. */
            divu128(&lo, &hi, clock_get(s->clk));
            s->remaining -= MIN(lo, s->remaining);
        }
    } else if (event == ClockUpdate) {
        trng_schedule(s);
    }
}

static void trng_reset(Object *obj, ResetType type)
{
    RP2350TRNG *s = RP2350_TRNG(obj);

    timer_del(s->timer);
    s->remaining = 0;
    s->isr = s->config = s->debug = 0;
    s->imr = 0xf;
    s->autocorr_tries = s->autocorr_fails = s->consecutive_fails = 0;
    s->sample_count = 0xffff;
    s->enabled = s->valid = s->entropy_failed = false;
    memset(s->ehr, 0, sizeof(s->ehr));
    trng_irq(s);
}

static void trng_health_input(void *opaque, int n, int level)
{
    RP2350_TRNG(opaque)->health_failure[n] = level != 0;
}

static void trng_reset_input(void *opaque, int n, int level)
{
    RP2350TRNG *s = opaque;

    if (level) {
        trng_reset(OBJECT(s), RESET_TYPE_COLD);
    }
    s->held = level;
}

static MemTxResult trng_read(void *opaque, hwaddr offset, uint64_t *data,
                            unsigned size, MemTxAttrs attrs)
{
    RP2350TRNG *s = opaque;

    /* Held in RESETS: the state is at reset and reads return it (A2
     * measurement, IMR window only); trng_write drops writes. */
    if (s->entropy_failed) {
        return MEMTX_ACCESS_ERROR;
    }
    offset &= 0xfff;
    if (offset >= 0x114 && offset <= 0x128) {
        *data = s->ehr[(offset - 0x114) / 4];
        if (offset == 0x128) {
            memset(s->ehr, 0, sizeof(s->ehr));
            s->valid = false;
            trng_collect(s);
        }
        return MEMTX_OK;
    }
    switch (offset) {
    case 0x100:
        *data = s->imr;
        break;
    case 0x104:
        *data = s->isr;
        break;
    case 0x108:
    case 0x140:
    case 0x1b4: /* A2 measurement: reads 0 after all-ones writes. */
    case 0x1bc:
    case 0x1e0:
    case 0x1e4:
    case 0x1e8:
        *data = 0;
        break;
    case 0x10c:
        *data = s->config;
        break;
    case 0x110:
        *data = s->valid;
        break;
    case 0x12c:
        *data = s->enabled;
        break;
    case 0x130:
        *data = s->sample_count;
        break;
    case 0x134:
        *data = s->autocorr_tries | (s->autocorr_fails << 14);
        break;
    case 0x138:
        *data = s->debug;
        break;
    case 0x1b8:
        /* A2 measurement: 3 while collecting; bit1 is documented reserved. */
        *data = s->remaining ? 3 : 0;
        break;
    case 0x1c0:
        *data = 0xf; /* A2 measurement; the register table's reset is 0. */
        break;
    default:
        return MEMTX_DECODE_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult trng_write(void *opaque, hwaddr offset, uint64_t data,
                             unsigned size, MemTxAttrs attrs)
{
    RP2350TRNG *s = opaque;
    unsigned alias = offset >> 12;
    uint64_t old;
    MemTxResult result;

    if (s->held) {
        return MEMTX_OK; /* A2 measurement: dropped, not retained. */
    }
    offset &= 0xfff;
    if (alias && (offset == 0x100 || offset == 0x108 || offset == 0x10c ||
                  offset == 0x12c || offset == 0x130 || offset == 0x134 ||
                  offset == 0x138 || offset == 0x140 || offset == 0x1b4 ||
                  offset == 0x1bc)) {
        result = trng_read(s, offset, &old, size, attrs);
        if (result != MEMTX_OK) {
            return result;
        }
        data = alias == 1 ? old ^ data :
               alias == 2 ? old | data : old & ~data;
    }
    switch (offset) {
    case 0x100:
        s->imr = data & 0xf;
        break;
    case 0x108:
        s->isr &= ~(data & 0xd); /* AUTOCORR_ERR is reset-only. */
        break;
    case 0x10c:
        /* Host input cannot model analog chain-length entropy changes. */
        s->config = data & 3;
        break;
    case 0x12c:
        s->enabled = data & 1;
        if (!s->enabled) {
            timer_del(s->timer);
            s->remaining = 0;
        }
        trng_collect(s);
        break;
    case 0x130:
        s->sample_count = data;
        timer_del(s->timer);
        s->remaining = 0;
        trng_collect(s);
        break;
    case 0x138:
        s->debug = data & 0xe;
        break;
    case 0x134:
        s->autocorr_tries = s->autocorr_fails = 0;
        break;
    case 0x1b4:
    case 0x1bc:
        /* RST_BITS_COUNTER: with SRC 0 and a valid block, A2 measurement
         * saw VALID, ISR and EHR unchanged. Disabling already discards the
         * model's partial collection; enabled writes are ignored per the
         * register table. Its effect on a live collection is unmeasured. */
        break;
    case 0x140:
        if (data & 1) {
            trng_reset(OBJECT(s), RESET_TYPE_COLD);
        }
        break;
    case 0x104:
    case 0x110:
    case 0x114 ... 0x128:
    case 0x1b8:
    case 0x1c0:
    case 0x1e0:
    case 0x1e4:
    case 0x1e8:
        break; /* Documented read-only words; no action on writes. */
    default:
        goto unsupported;
    }
    trng_irq(s);
    return MEMTX_OK;

unsupported:
    qemu_log_mask(LOG_UNIMP, "rp2350-trng: unsupported write at 0x%"
                  HWADDR_PRIx "\n", offset);
    return MEMTX_DECODE_ERROR;
}

static const MemoryRegionOps trng_ops = {
    .read_with_attrs = trng_read,
    .write_with_attrs = trng_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void trng_init(Object *obj)
{
    RP2350TRNG *s = RP2350_TRNG(obj);

    s->held = true;
    s->clk = qdev_init_clock_in(DEVICE(s), "clk", trng_clock, s,
                               ClockPreUpdate | ClockUpdate);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, trng_complete, s);
    qdev_init_gpio_in_named(DEVICE(s), trng_reset_input, "reset", 1);
    qdev_init_gpio_in_named(DEVICE(s), trng_health_input, "health-failure", 3);
    memory_region_init_io(&s->mmio, obj, &trng_ops, s, TYPE_RP2350_TRNG, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static void trng_finalize(Object *obj)
{
    timer_free(RP2350_TRNG(obj)->timer);
}

static const Property trng_properties[] = {
    DEFINE_PROP_BOOL("measured-health", RP2350TRNG, measured_health, false),
};

static void trng_class_init(ObjectClass *oc, const void *data)
{
    RESETTABLE_CLASS(oc)->phases.hold = trng_reset;
    device_class_set_props(DEVICE_CLASS(oc), trng_properties);
}

static const TypeInfo trng_info = {
    .name = TYPE_RP2350_TRNG,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350TRNG),
    .instance_init = trng_init,
    .instance_finalize = trng_finalize,
    .class_init = trng_class_init,
};

static void trng_register_types(void)
{
    type_register_static(&trng_info);
}

type_init(trng_register_types)
