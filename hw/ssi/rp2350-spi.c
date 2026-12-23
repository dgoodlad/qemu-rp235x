/*
 * RP2350 SSP component. Initial register/FIFO scaffolding adapted from pl022.c.
 * Copyright (c) 2007 CodeSourcery. Written by Paul Brook.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Supported configurations: docs/specs/rp2350-spi.rst.
 * Existing PL022 consumers are deliberately unaffected.
 */
#include "qemu/osdep.h"
#include "hw/ssi/rp2350-spi.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/resettable.h"
#include "qemu/int128.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "qemu/timer.h"

typedef enum SPIPhase {
    SPI_BEGIN, SPI_SETUP, SPI_EDGE, SPI_END, SPI_GAP,
    SPI_TI_SYNC, SPI_TI_EDGE, SPI_MW_EDGE
} SPIPhase;

struct RP2350SPI {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    Clock *peri, *sys;
    qemu_irq irq, serial[RP2350_SPI_OUTPUTS], *output;
    bool levels[RP2350_SPI_OUTPUTS];
    SSIBus *byte_bus;
    void *endpoint;
    bool (*admit)(void *);
    void (*partial)(void *, uint8_t, unsigned);
    bool bulk, bulk_running;
    bool quick_mode, quick_running;
    Int128 bulk_end;
    uint64_t route_epoch;
    ObjectPropertyAccessor *wire_set;
    qemu_irq dma_request[RP2350_SPI_DMA_OUTPUTS];
    bool dma_clear[RP2350_SPI_DMA_INPUTS];
    uint8_t dma_pending;
    uint32_t cr0, cr1, cpsr, imsc, sticky, dmacr;
    uint16_t tx[8], rx[8];
    unsigned tx_head, rx_head, tx_len, rx_len;
    bool rx_pin, sck_in, fss_in;
    QEMUTimer *timer, *timeout;
    bool active, tx_pin, slave_wait_fss, ti_chain;
    bool slave_ti_sync;
    bool reset_line;
    uint16_t shift_tx, shift_rx;
    unsigned edge, width, half_ticks;
    Int128 deadline; /* Absolute serial deadline in Q32 ns. */
    uint64_t remaining_ticks; /* Q32 input-clock work while stopped. */
    SPIPhase phase;
};

static void spi_start(RP2350SPI *s);
static void spi_step(RP2350SPI *s);
static void spi_arm(RP2350SPI *s);

static void spi_publish(void *opaque, int n, int level)
{
    RP2350SPI *s = opaque;

    s->levels[n] = level != 0;
    if (!s->bulk_running) {
        qemu_set_irq(s->serial[n], level);
    }
}

SSIBus *rp2350_spi_byte_bus(DeviceState *dev)
{
    return RP2350_SPI(dev)->byte_bus;
}

void rp2350_spi_invalidate(DeviceState *dev)
{
    rp2350_spi_observe(dev);
    RP2350_SPI(dev)->route_epoch++;
}

uint64_t rp2350_spi_route_epoch(DeviceState *dev)
{
    return RP2350_SPI(dev)->route_epoch;
}

ObjectPropertyAccessor *rp2350_spi_watch_gpio(DeviceState *dev, const char *name,
    unsigned count, ObjectPropertyAccessor *setter)
{
    ObjectPropertyAccessor *original = NULL;

    for (unsigned n = 0; n < count; n++) {
        g_autofree char *key = g_strdup_printf("%s[%u]", name, n);
        ObjectProperty *prop = object_property_find(OBJECT(dev), key);

        assert(prop && prop->set && (!original || original == prop->set));
        original = prop->set;
        prop->set = setter;
    }
    return original;
}

static void spi_wire_set(Object *obj, Visitor *v, const char *name,
                         void *opaque, Error **errp)
{
    RP2350SPI *s = RP2350_SPI(obj);

    rp2350_spi_invalidate(DEVICE(s));
    s->wire_set(obj, v, name, opaque, errp);
}

void rp2350_spi_observe(DeviceState *dev)
{
    RP2350SPI *s = RP2350_SPI(dev);
    Int128 now;
    unsigned edges = 0;
    uint8_t word;

    if (!s->bulk || s->bulk_running) {
        return;
    }
    now = int128_lshift(int128_make64(
        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)), 32);
    word = s->shift_tx;
    s->bulk_running = true;
    /* Replay only elapsed work. No intermediate GPIO publication or timer
     * insertion, and no RX/FIFO event before its original sampling deadline.
     */
    while (edges < 16 && int128_le(s->deadline, now)) {
        spi_step(s);
        edges++;
    }
    if (edges < 16) {
        s->partial(s->endpoint, word, edges);
    }
    s->bulk = s->bulk_running = false;
    for (unsigned n = 0; n < RP2350_SPI_OUTPUTS; n++) {
        qemu_set_irq(s->serial[n], s->levels[n]);
    }
    /* spi_step retained the next original fractional deadline. */
    if (s->active) {
        spi_arm(s);
    }
}

void rp2350_spi_byte_endpoint(DeviceState *dev, void *opaque,
                             bool (*admit)(void *),
                             void (*partial)(void *, uint8_t, unsigned))
{
    RP2350SPI *s = RP2350_SPI(dev);

    rp2350_spi_observe(dev);
    s->endpoint = opaque;
    s->admit = admit;
    s->partial = partial;
}

static unsigned spi_ris(RP2350SPI *s)
{
    return s->sticky | (s->rx_len >= 4 ? 4 : 0) |
           (s->tx_len <= 4 ? 8 : 0);
}

static void spi_update(RP2350SPI *s)
{
    unsigned eligible = (s->tx_len < 8 ? 1 : 0) |
                        (s->tx_len <= 4 ? 2 : 0) |
                        (s->rx_len ? 4 : 0) | (s->rx_len >= 4 ? 8 : 0);
    unsigned enabled = (s->cr1 & 2) ?
        ((s->dmacr & 2) && !s->dma_clear[RP2350_SPI_TX_CLEAR] ? 3 : 0) |
        ((s->dmacr & 1) && !s->dma_clear[RP2350_SPI_RX_CLEAR] ? 12 : 0) : 0;

    /* PL022 requests latch until clear/gating, not until FIFO service.
     * These levels are not the RP2350 DMA wrapper's one-clock credits.
     */
    s->dma_pending = (s->dma_pending | eligible) & enabled;
    for (unsigned i = 0; i < RP2350_SPI_DMA_OUTPUTS; i++) {
        qemu_set_irq(s->dma_request[i], (s->dma_pending >> i) & 1);
    }
    qemu_set_irq(s->irq, (spi_ris(s) & s->imsc) != 0);
}

static uint64_t spi_duration(RP2350SPI *s, uint64_t ticks)
{
    uint64_t ns = clock_ticks_to_ns(s->peri, ticks);
    /*
     * Expire no earlier than the absolute fractional clock deadline.
     * Low product bits retain the Q32 fractional ns, even on overflow.
     */
    if (ns < INT64_MAX && (uint32_t)(clock_get(s->peri) * ticks)) {
        ns++;
    }
    return ns;
}

static void spi_arm(RP2350SPI *s)
{
    Int128 ns = int128_rshift(int128_add(s->bulk ? s->bulk_end : s->deadline,
                                       int128_make64(UINT32_MAX)), 32);

    if (s->bulk_running || s->quick_running) {
        return;
    }
    if (clock_get(s->peri)) {
        ns = int128_min(ns, int128_make64(INT64_MAX));
        timer_mod_ns(s->timer, int128_get64(ns));
    } else {
        timer_del(s->timer);
    }
}

static void spi_schedule(RP2350SPI *s, unsigned halves)
{
    uint64_t low, high;
    uint64_t ticks = (uint64_t)s->half_ticks * halves;

    s->remaining_ticks = ticks << 32;
    mulu64(&low, &high, ticks, clock_get(s->peri));
    s->deadline = int128_add(s->deadline, int128_make128(low, high));
    spi_arm(s);
}

static void spi_clock_changed(void *opaque, ClockEvent event)
{
    RP2350SPI *s = opaque;
    Int128 now = int128_lshift(int128_make64(
                        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)), 32);
    uint64_t period = clock_get(s->peri);

    if (event == ClockPreUpdate) {
        rp2350_spi_observe(DEVICE(s));
    }
    if (!s->active) {
        if (event == ClockUpdate) {
            spi_start(s);
        }
        return;
    }
    /* Startup is a bus-clock event; slaves are externally clocked. */
    if ((s->cr1 & 4) || s->phase == SPI_BEGIN) {
        return;
    }
    if (event == ClockPreUpdate) {
        if (period) {
            Int128 remaining = int128_max(int128_sub(s->deadline, now),
                                         int128_zero());
            /*
             * Account old-rate elapsed work BEFORE replacing the period.
             * Fractional input ticks survive stop/resume and rate changes.
             * This is emulator conservation policy, not silicon phase truth.
             */
            s->remaining_ticks = int128_get64(int128_divu(
                int128_lshift(remaining, 32), int128_make64(period)));
        }
        timer_del(s->timer);
    } else {
        uint64_t low, high;

        mulu64(&low, &high, s->remaining_ticks, period);
        s->deadline = int128_add(now,
                         int128_urshift(int128_make128(low, high), 32));
        spi_arm(s);
    }
}

static void spi_timeout(void *opaque)
{
    RP2350SPI *s = opaque;

    if (s->rx_len && !s->active) {
        s->sticky |= 2;
        spi_update(s);
    }
}

static bool spi_pending(RP2350SPI *s)
{
    return (s->cr1 & 2) && s->tx_len;
}

static void spi_pop(RP2350SPI *s)
{
    s->shift_tx = s->tx[(s->tx_head - s->tx_len) & 7];
    s->tx_len--;
    s->shift_rx = 0;
    s->edge = 0;
    spi_update(s);
}

static void spi_launch(RP2350SPI *s, unsigned bit)
{
    s->tx_pin = (s->shift_tx >> (s->width - 1 - bit)) & 1;
    qemu_set_irq(s->output[RP2350_SPI_TX], s->tx_pin);
}

static void spi_sample(RP2350SPI *s, unsigned bit)
{
    s->shift_rx = (s->shift_rx << 1) |
                  ((s->cr1 & 1) ? s->tx_pin : s->rx_pin);
    if (bit == s->width - 1) {
        if (s->bulk_running) {
            /* The admitted endpoint is write-only; no routed RX source. */
            ssi_transfer(s->byte_bus, s->shift_tx);
        }
        /*
         * A completed incoming frame clears receive-idle timeout, even if
         * overrun discards it. Partial-read/rearm details remain unqualified.
         */
        s->sticky &= ~2;
        if (s->rx_len < 8) {
            s->rx[s->rx_head] = s->shift_rx;
            s->rx_head = (s->rx_head + 1) & 7;
            s->rx_len++;
        } else {
            /* RX saturation never backpressures the serial transmitter. */
            s->sticky |= 1;
        }
        spi_update(s);
    }
}

/*
 * One call per serial half-step: data, then clock, then sample. The idea comes
 * from the RP2040 SPI model for Renode; the code and the CPOL/CPHA and frame
 * schedules are independent of it. Both transports use these steps.
 */
static void spi_step(RP2350SPI *s)
{
    bool cpha = s->cr0 & 0x80;
    bool cpol = s->cr0 & 0x40;
    bool ti = (s->cr0 & 0x30) == 0x10;
    bool mw = (s->cr0 & 0x30) == 0x20;

    switch (s->phase) {
    case SPI_BEGIN:
        s->deadline = int128_lshift(int128_make64(
                          qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)), 32);
        spi_pop(s);
        qemu_set_irq(s->output[RP2350_SPI_TX_OE], 1);
        qemu_set_irq(s->output[RP2350_SPI_FSS], ti);
        if (ti) {
            qemu_set_irq(s->output[RP2350_SPI_SCK], 1);
            s->phase = SPI_TI_SYNC;
        } else if (mw) {
            s->phase = SPI_MW_EDGE;
        } else {
            s->phase = cpha ? SPI_EDGE : SPI_SETUP;
        }
        spi_schedule(s, 1);
        return;
    case SPI_SETUP:
        spi_launch(s, 0);
        s->phase = SPI_EDGE;
        spi_schedule(s, 1);
        return;
    case SPI_GAP:
        qemu_set_irq(s->output[RP2350_SPI_FSS], 0);
        spi_pop(s);
        s->phase = SPI_SETUP;
        spi_schedule(s, 1);
        return;
    case SPI_END:
        qemu_set_irq(s->output[RP2350_SPI_FSS], !ti);
        if (spi_pending(s)) {
            s->phase = (ti || mw) ? SPI_BEGIN : SPI_GAP;
            spi_schedule(s, 1);
            return;
        }
        s->active = false;
        s->tx_pin = false;
        qemu_set_irq(s->output[RP2350_SPI_TX], 0);
        qemu_set_irq(s->output[RP2350_SPI_TX_OE], 0);
        qemu_set_irq(s->output[RP2350_SPI_BSY], 0);
        if (s->rx_len) {
            /*
             * Arm 3.4.4: nonempty RX after32 idle serial bit periods.
             * Frame-end is our idle anchor, not a silicon IRQ-cycle claim.
             */
            timer_mod_ns(s->timeout, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                         spi_duration(s, (uint64_t)s->half_ticks * 64));
        }
        spi_update(s);
        return;
    case SPI_TI_SYNC:
        /* The initial falling sync edge carries no payload sample. */
        qemu_set_irq(s->output[RP2350_SPI_SCK], 0);
        s->phase = SPI_TI_EDGE;
        spi_schedule(s, 1);
        return;
    case SPI_TI_EDGE:
        if (!(s->edge & 1)) {
            unsigned bit = s->edge / 2;
            spi_launch(s, bit);
            /*
             * The next positive sync pulse overlaps this word's LSB. Data
             * arriving after this decision starts a new isolated sync later.
             */
            s->ti_chain = bit == s->width - 1 && spi_pending(s);
            qemu_set_irq(s->output[RP2350_SPI_FSS], s->ti_chain);
            qemu_set_irq(s->output[RP2350_SPI_SCK], 1);
        } else {
            qemu_set_irq(s->output[RP2350_SPI_SCK], 0);
            spi_sample(s, s->edge / 2);
        }
        s->edge++;
        if (s->edge == 2 * s->width) {
            if (s->ti_chain && spi_pending(s)) {
                spi_pop(s);
            } else {
                s->phase = SPI_END;
            }
        }
        spi_schedule(s, 1);
        return;
    case SPI_MW_EDGE:
        /*
         * Even half-steps prepare the following rising capture: eight
         * command bits, one wait slot, then width response bits. The first
         * prepare at H does not toggle SCK; its first rise is at one period.
         */
        if (!(s->edge & 1)) {
            qemu_set_irq(s->output[RP2350_SPI_SCK], 0);
            if (s->edge == 2 * (9 + s->width)) {
                if (spi_pending(s)) {
                    /* This same falling edge launches the next command. */
                    spi_pop(s);
                } else {
                    s->phase = SPI_END;
                    spi_schedule(s, 1);
                    return;
                }
            }
            if (s->edge < 16) {
                s->tx_pin = (s->shift_tx >> (7 - s->edge / 2)) & 1;
                qemu_set_irq(s->output[RP2350_SPI_TX], s->tx_pin);
                qemu_set_irq(s->output[RP2350_SPI_TX_OE], 1);
            } else {
                /* Intrinsic SSP convention, not a resolved RP pad mapping. */
                s->tx_pin = false;
                qemu_set_irq(s->output[RP2350_SPI_TX], 0);
                qemu_set_irq(s->output[RP2350_SPI_TX_OE], 0);
            }
        } else {
            qemu_set_irq(s->output[RP2350_SPI_SCK], 1);
            if (s->edge >= 19) {
                spi_sample(s, s->edge / 2 - 9);
            }
        }
        s->edge++;
        spi_schedule(s, 1);
        return;
    case SPI_EDGE:
        /* edge is zero-based: even is leading, odd trailing. Publish data
         * before the edge so a pin peer observes setup rather than old TX.
         */
        if (cpha == !(s->edge & 1)) {
            unsigned bit = cpha ? s->edge / 2 : s->edge / 2 + 1;
            if (bit < s->width) {
                spi_launch(s, bit);
            }
        }
        qemu_set_irq(s->output[RP2350_SPI_SCK],
                     cpol ^ !(s->edge & 1));
        if (cpha == !!(s->edge & 1)) {
            spi_sample(s, s->edge / 2);
        }
        s->edge++;
        if (s->edge == 2 * s->width) {
            if (cpha && spi_pending(s)) {
                spi_pop(s);
            } else {
                s->phase = SPI_END;
                spi_schedule(s, cpha ? 2 : 1);
                return;
            }
        }
        spi_schedule(s, 1);
        return;
    }
}

static void spi_tick(void *opaque)
{
    RP2350SPI *s = opaque;

    if (s->quick_mode && !s->quick_running) {
        /* Retain admission and the original phase/sample/FIFO machinery,
         * but run master wire work before returning to the guest. Slave
         * transfers never enter this timer path. Bound callback-driven
         * refills too: eight queued maximum-width Microwire frames need
         * fewer than512 steps. A positive-time yield prevents an unbounded
         * zero-time event loop if an attached consumer keeps refilling TX.
         */
        unsigned budget = 512;

        timer_del(s->timer);
        s->quick_running = true;
        while (s->active && clock_get(s->peri) && clock_get(s->sys) &&
               budget--) {
            spi_tick(s);
        }
        s->quick_running = false;
        if (s->active && clock_get(s->peri) && clock_get(s->sys)) {
            timer_mod_ns(s->timer,
                         qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1);
        }
        return;
    }
    if (s->bulk) {
        rp2350_spi_observe(DEVICE(s));
        return;
    }
    if (s->phase == SPI_EDGE && !s->edge && s->width == 8 &&
        (s->cr0 & 0xff) == 0xc7 && s->cr1 == 2 && !s->rx_pin &&
        s->admit && s->admit(s->endpoint)) {
        uint64_t low, high;

        if (s->quick_running) {
            s->bulk_running = true;
            for (unsigned i = 0; i < 16; i++) {
                spi_step(s);
            }
            s->bulk_running = false;
            for (unsigned n = 0; n < RP2350_SPI_OUTPUTS; n++) {
                qemu_set_irq(s->serial[n], s->levels[n]);
            }
            return;
        }
        /* Mode3 samples at half-edges2,4,...16. Keep the existing start,
         * FIFO-pop and end/gap events; defer only the unobserved wire work.
         */
        mulu64(&low, &high, (uint64_t)s->half_ticks * 15,
               clock_get(s->peri));
        s->bulk_end = int128_add(s->deadline, int128_make128(low, high));
        s->bulk = true;
        spi_arm(s);
        return;
    }
    spi_step(s);
}

static void spi_start(RP2350SPI *s)
{
    bool master = (s->cr1 & 6) == 2;
    bool ti = (s->cr0 & 0x30) == 0x10;
    bool mw = (s->cr0 & 0x30) == 0x20;

    if (device_is_in_reset(DEVICE(s))) {
        return;
    }
    spi_update(s);
    if (!s->active) {
        qemu_set_irq(s->output[RP2350_SPI_SCK], !ti && !mw && (s->cr0 & 0x40));
        qemu_set_irq(s->output[RP2350_SPI_FSS], !ti);
        /* nSSPCTLOE follows master/slave selection, not SSE. */
        qemu_set_irq(s->output[RP2350_SPI_SCK_OE], !(s->cr1 & 4));
        qemu_set_irq(s->output[RP2350_SPI_FSS_OE], !(s->cr1 & 4));
        qemu_set_irq(s->output[RP2350_SPI_TX_OE],
                     (s->cr1 & 6) == 6 && !(s->cr1 & 8) &&
                     (ti ? s->slave_ti_sync && s->tx_len : !s->fss_in));
    }
    if (!s->active && master && s->tx_len) {
        if ((s->cr0 & 0x30) > 0x20 || (s->cr0 & 15) < 3) {
            qemu_log_mask(LOG_UNIMP, "rp2350-spi: unsupported frame format\n");
            return;
        }
        if (s->cpsr < 2 || (s->cpsr & 1) || !clock_get_hz(s->peri) ||
            !clock_get_hz(s->sys)) {
            return;
        }
        s->half_ticks = s->cpsr * (1 + (s->cr0 >> 8)) / 2;
        if (!clock_ticks_to_ns(s->peri, s->half_ticks)) {
            return;
        }
        s->width = (s->cr0 & 15) + 1;
        s->active = true;
        timer_del(s->timeout);
        qemu_set_irq(s->output[RP2350_SPI_BSY], 1);
        s->phase = SPI_BEGIN;
        /* A deterministic bus-to-serial startup convention, not a silicon
         * synchronization-latency claim. Pin checks anchor to actual FSS.
         */
        if (s->quick_mode) {
            spi_tick(s);
        } else {
            timer_mod_ns(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                         clock_ticks_to_ns(s->sys, 1));
        }
    }
}

static uint32_t spi_reg_read(RP2350SPI *s, hwaddr addr)
{
    static const uint8_t id[] = {0x22, 0x10, 0x34, 0, 0xd, 0xf0, 5, 0xb1};
    unsigned v;

    if (addr >= 0xfe0 && addr < 0x1000) {
        return id[(addr - 0xfe0) >> 2];
    }
    switch (addr) {
    case 0: return s->cr0;
    case 4: return s->cr1;
    case 8:
        if (!s->rx_len) {
            return 0;
        }
        v = s->rx[(s->rx_head - s->rx_len) & 7];
        s->rx_len--;
        if (!s->rx_len) {
            s->sticky &= ~2;
            timer_del(s->timeout);
        }
        spi_start(s);
        return v;
    case 0xc:
        return (!s->tx_len ? 1 : 0) | (s->tx_len < 8 ? 2 : 0) |
               (s->rx_len ? 4 : 0) | (s->rx_len == 8 ? 8 : 0) |
               (s->tx_len || s->active ? 16 : 0);
    case 0x10: return s->cpsr;
    case 0x14: return s->imsc;
    case 0x18: return spi_ris(s);
    case 0x1c: return spi_ris(s) & s->imsc;
    case 0x24: return s->dmacr;
    default: return 0;
    }
}

static void spi_reg_write(RP2350SPI *s, hwaddr addr, uint32_t v)
{
    if (s->active && (addr == 0 || addr == 4 || addr == 0x10)) {
        /*
         * Reconfiguration during a transfer is not modeled: drop the write.
         */
        qemu_log_mask(LOG_UNIMP, "rp2350-spi: live control change not implemented\n");
        return;
    }
    switch (addr) {
    case 0: s->cr0 = v & 0xffff; break;
    case 4: s->cr1 = v & 15; break;
    case 8:
        if (s->tx_len < 8) {
            s->tx[s->tx_head] = v;
            s->tx_head = (s->tx_head + 1) & 7;
            s->tx_len++;
        }
        break;
    case 0x10:
        s->cpsr = v & 0xfe;
        break;
    case 0x14: s->imsc = v & 15; break;
    case 0x20: s->sticky &= ~(v & 3); break;
    case 0x24: s->dmacr = v & 3; break;
    default: break;
    }
    spi_start(s);
}

static uint64_t spi_read(void *opaque, hwaddr addr, unsigned size)
{
    uint32_t value = spi_reg_read(opaque, addr & 0xffc);

    /* All eight windows read the same register; a narrow DR read pops once. */
    return (value >> ((addr & 3) * 8)) & ((1ULL << (size * 8)) - 1);
}

static void spi_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    RP2350SPI *s = opaque;
    unsigned operation = (addr >> 12) & 3;
    hwaddr reg = addr & 0xffc;
    uint32_t operand;

    /* Held-access model policy: ignore writes before any alias/RMW effects. */
    if (device_is_in_reset(DEVICE(s))) {
        return;
    }
    /* Bit 14 zeroes unused lanes, rather than preserving register bytes. */
    if (addr & 0x4000) {
        operand = v << ((addr & 3) * 8);
    } else if (size == 1) {
        operand = v * 0x01010101;
    } else if (size == 2) {
        operand = v * 0x00010001;
    } else {
        operand = v;
    }
    if (operation) {
        uint32_t old;

        if (reg == 0x20) {
            /* SPI-specific WC readback is not established by the sources. */
            qemu_log_mask(LOG_UNIMP, "rp2350-spi: ICR aliases unqualified\n");
            return;
        }
        /* SPI's bus interposer performs downstream RMW, including DR pop. */
        old = spi_reg_read(s, reg);
        switch (operation) {
        case 1:
            operand = old ^ operand;
            break;
        case 2:
            operand = old | operand;
            break;
        case 3:
            operand = old & ~operand;
            break;
        }
    }
    spi_reg_write(s, reg, operand);
}

static const MemoryRegionOps spi_ops = {
    .read = spi_read, .write = spi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void spi_input(void *opaque, int n, int level)
{
    RP2350SPI *s = opaque;
    if (s->rx_pin != (level != 0)) {
        rp2350_spi_observe(DEVICE(s));
    }
    s->rx_pin = level != 0;
}

static void spi_dma_clear(void *opaque, int n, int level)
{
    RP2350SPI *s = opaque;
    s->dma_clear[n] = level != 0;
    spi_update(s);
}

static bool spi_slave_enabled(RP2350SPI *s)
{
    return !device_is_in_reset(DEVICE(s)) &&
           (s->cr1 & 6) == 6 && (s->cr0 & 0x30) <= 0x10 &&
           (s->cr0 & 15) >= 3;
}

static void spi_slave_begin(RP2350SPI *s)
{
    s->width = (s->cr0 & 15) + 1;
    if (s->tx_len) {
        spi_pop(s);
    } else {
        /* Underflow data is a bounded emulator convention, not qualified. */
        s->shift_tx = s->shift_rx = s->edge = 0;
    }
    s->active = true;
    timer_del(s->timeout);
    qemu_set_irq(s->output[RP2350_SPI_BSY], 1);
    if (!(s->cr0 & 0x30) && !(s->cr0 & 0x80)) {
        spi_launch(s, 0);
    }
}

static void spi_ti_slave_edge(RP2350SPI *s, bool rising)
{
    if (rising) {
        bool sync = s->slave_ti_sync;

        /*
         * Positive sync precedes the next MSB by one whole input period.
         * At a queued boundary it overlaps the current word's LSB instead
         * of deselecting or inserting an extra payload clock.
         */
        s->slave_ti_sync = s->fss_in;
        if (!s->active && sync) {
            spi_slave_begin(s);
            qemu_set_irq(s->output[RP2350_SPI_TX_OE], !(s->cr1 & 8));
        }
        if (s->active) {
            spi_launch(s, s->edge / 2);
            s->edge++;
        }
    } else if (s->active) {
        spi_sample(s, s->edge / 2);
        s->edge++;
        if (s->edge == 2 * s->width) {
            s->active = false;
            qemu_set_irq(s->output[RP2350_SPI_BSY], 0);
            qemu_set_irq(s->output[RP2350_SPI_TX_OE],
                         s->slave_ti_sync && !(s->cr1 & 8));
            spi_update(s);
        }
    }
}

static void spi_sck_input(void *opaque, int n, int level)
{
    RP2350SPI *s = opaque;
    bool changed = s->sck_in != (level != 0);
    bool cpha = s->cr0 & 0x80;
    bool leading = (level != 0) != !!(s->cr0 & 0x40);

    s->sck_in = level != 0;
    if (!changed || !spi_slave_enabled(s)) {
        return;
    }
    if ((s->cr0 & 0x30) == 0x10) {
        /*
         * Functional edge delivery, not a three-clock input synchronizer
         * or physical FSS/RX-path propagation model.
         */
        spi_ti_slave_edge(s, level != 0);
        return;
    }
    if (s->fss_in || s->slave_wait_fss) {
        return;
    }
    if (!s->active) {
        spi_slave_begin(s);
    }
    /* External callbacks are the functional edge convention here. A physical
     * synchronizer/propagation latency is not modeled.
     */
    if (cpha == leading) {
        unsigned bit = cpha ? s->edge / 2 : s->edge / 2 + 1;
        if (bit < s->width) {
            spi_launch(s, bit);
        }
    } else {
        spi_sample(s, s->edge / 2);
    }
    s->edge++;
    if (s->edge == 2 * s->width) {
        s->active = false;
        s->slave_wait_fss = !cpha;
        qemu_set_irq(s->output[RP2350_SPI_BSY], 0);
        spi_update(s);
    }
}

static void spi_fss_input(void *opaque, int n, int level)
{
    RP2350SPI *s = opaque;
    bool changed = s->fss_in != (level != 0);

    s->fss_in = level != 0;
    if (!changed || !spi_slave_enabled(s) || (s->cr0 & 0x30) == 0x10) {
        return;
    }
    qemu_set_irq(s->output[RP2350_SPI_TX_OE], !level && !(s->cr1 & 8));
    if (level) {
        /* Incomplete deselection drops the shifter; recovery is unqualified. */
        s->active = false;
        qemu_set_irq(s->output[RP2350_SPI_BSY], 0);
    } else {
        s->slave_wait_fss = false;
        spi_slave_begin(s);
    }
    spi_update(s);
}

static void spi_reset(DeviceState *dev)
{
    RP2350SPI *s = RP2350_SPI(dev);
    rp2350_spi_invalidate(dev);
    timer_del(s->timer);
    timer_del(s->timeout);
    s->active = false;
    s->tx_pin = false;
    s->slave_wait_fss = false;
    s->slave_ti_sync = false;
    /* Input levels belong to the external peer, not the reset domain. */
    s->cr0 = s->cr1 = s->cpsr = s->imsc = s->sticky = s->dmacr = 0;
    s->tx_len = s->rx_len = s->tx_head = s->rx_head = 0;
    s->dma_pending = 0;
    for (unsigned i = 0; i < RP2350_SPI_OUTPUTS; i++) {
        qemu_set_irq(s->output[i], i == RP2350_SPI_FSS ||
                     i == RP2350_SPI_SCK_OE || i == RP2350_SPI_FSS_OE);
    }
    for (unsigned i = 0; i < RP2350_SPI_DMA_OUTPUTS; i++) {
        qemu_set_irq(s->dma_request[i], 0);
    }
    spi_update(s);
}

static void spi_reset_input(void *opaque, int n, int level)
{
    RP2350SPI *s = opaque;
    bool asserted = level != 0;

    if (s->reset_line == asserted) {
        return;
    }
    s->reset_line = asserted;
    if (asserted) {
        resettable_assert_reset(OBJECT(s), RESET_TYPE_COLD);
    } else {
        resettable_release_reset(OBJECT(s), RESET_TYPE_COLD);
    }
}

static void spi_init(Object *obj)
{
    RP2350SPI *s = RP2350_SPI(obj);
    DeviceState *dev = DEVICE(obj);
    s->fss_in = true;
    memory_region_init_io(&s->mmio, obj, &spi_ops, s, "rp2350-spi", 0x8000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_out_named(dev, s->serial, "serial", RP2350_SPI_OUTPUTS);
    s->wire_set = rp2350_spi_watch_gpio(dev, "serial", RP2350_SPI_OUTPUTS,
                                       spi_wire_set);
    s->output = qemu_allocate_irqs(spi_publish, s, RP2350_SPI_OUTPUTS);
    s->byte_bus = ssi_create_bus(dev, "panel-byte");
    qdev_init_gpio_in_named(dev, spi_input, "rx", 1);
    qdev_init_gpio_in_named(dev, spi_sck_input, "sck", 1);
    qdev_init_gpio_in_named(dev, spi_fss_input, "fss", 1);
    qdev_init_gpio_in_named(dev, spi_reset_input, "reset", 1);
    qdev_init_gpio_out_named(dev, s->dma_request, "dma-request",
                            RP2350_SPI_DMA_OUTPUTS);
    qdev_init_gpio_in_named(dev, spi_dma_clear, "dma-clear",
                           RP2350_SPI_DMA_INPUTS);
    s->peri = qdev_init_clock_in(dev, "clk_peri", spi_clock_changed, s,
                                ClockPreUpdate | ClockUpdate);
    s->sys = qdev_init_clock_in(dev, "clk_sys", NULL, NULL, 0);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, spi_tick, s);
    s->timeout = timer_new_ns(QEMU_CLOCK_VIRTUAL, spi_timeout, s);
}

static void spi_finalize(Object *obj)
{
    timer_free(RP2350_SPI(obj)->timer);
    timer_free(RP2350_SPI(obj)->timeout);
    qemu_free_irqs(RP2350_SPI(obj)->output, RP2350_SPI_OUTPUTS);
}

static void spi_class_init(ObjectClass *oc, const void *data)
{
    static const Property properties[] = {
        DEFINE_PROP_BOOL("quick-mode", RP2350SPI, quick_mode, false),
    };
    DeviceClass *dc = DEVICE_CLASS(oc);
    device_class_set_props(dc, properties);
    device_class_set_legacy_reset(dc, spi_reset);
    dc->user_creatable = false;
    /* Migration is intentionally not promised by this incremental model. */
}

static const TypeInfo spi_type = {
    .name = TYPE_RP2350_SPI, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350SPI),
    .instance_init = spi_init, .class_init = spi_class_init,
    .instance_finalize = spi_finalize,
};

static void spi_register(void)
{
    type_register_static(&spi_type);
}
type_init(spi_register)
