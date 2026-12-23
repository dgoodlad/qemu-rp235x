/*
 * RP2350 PWM slices: virtual-clock digital transitions, not electrical timing.
 * Contract: RP2350 datasheet section 12.5; docs/specs/rp2350-pwm.rst.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/irq.h"
#include "hw/misc/rp2350-pwm.h"
#include "qapi/visitor.h"

#define TYPE_RP2350_PWM "rp2350-pwm"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350PWM, RP2350_PWM)

typedef struct RP2350PWMSlice {
    RP2350PWM *owner;
    QEMUTimer *timer;
    unsigned index;
    uint32_t csr, div, ctr, cc, top, active_cc, active_top;
    unsigned accumulator;
    bool down, input, previous_input;
    bool published, out[2], oe[2], config_valid[2];
    bool edge_demand[2], wrap_demand, synchronizing;
    uint64_t period;
    int64_t epoch_ns;
    uint32_t fraction;
} RP2350PWMSlice;

struct RP2350PWM {
    SysBusDevice parent;
    MemoryRegion mmio;
    Clock *sys;
    RP2350PWMSlice slice[12];
    uint32_t intr, inte[2], intf[2];
    bool held_reset;
    qemu_irq out[24], oe[24], irq[2], dreq[12], config_valid[24];
    uint64_t callbacks;
};

static void pwm_irqs(RP2350PWM *s)
{
    for (unsigned i = 0; i < 2; i++) {
        qemu_set_irq(s->irq[i], !!((s->intr & s->inte[i]) | s->intf[i]));
    }
}

static bool pwm_configuration_valid(RP2350PWMSlice *p, unsigned channel,
                                   uint32_t cc, uint32_t top)
{
    unsigned compare = (cc >> (16 * channel)) & 0xffff;

    return !p->owner->held_reset && (p->csr & 1) && p->period &&
           !(p->csr & 0x30) && compare && compare <= top;
}

static void pwm_publish(RP2350PWMSlice *p)
{
    for (unsigned channel = 0; channel < 2; channel++) {
        unsigned threshold = (p->active_cc >> (16 * channel)) & 0xffff;
        bool out = (p->ctr < threshold) ^ !!(p->csr & (4u << channel));
        bool oe = !channel || !(p->csr & 0x30);
        bool valid = pwm_configuration_valid(p, channel, p->active_cc,
                                             p->active_top);
        unsigned n = 2 * p->index + channel;

        if (!p->published || p->out[channel] != out) {
            p->out[channel] = out;
            qemu_set_irq(p->owner->out[n], out);
        }
        if (!p->published || p->oe[channel] != oe) {
            p->oe[channel] = oe;
            qemu_set_irq(p->owner->oe[n], oe);
        }
        if (!p->published || p->config_valid[channel] != valid) {
            p->config_valid[channel] = valid;
            qemu_set_irq(p->owner->config_valid[n], valid);
        }
    }
    p->published = true;
}

static uint64_t pwm_until_wrap(RP2350PWMSlice *p)
{
    if (!(p->csr & 2)) {
        return (p->ctr > p->active_top ? 65536 : p->active_top + 1) - p->ctr;
    }
    if (p->down) {
        return p->ctr + 1;
    }
    return 2 * (p->active_top + 1) - p->ctr +
           (p->ctr > p->active_top ? 65536 : 0);
}

static void pwm_schedule(RP2350PWMSlice *p)
{
    RP2350PWM *s = p->owner;
    unsigned mode = (p->csr >> 4) & 3;
    unsigned divisor = p->div ? p->div : 4096;
    uint64_t counts = UINT64_MAX, ticks;
    bool edges = p->edge_demand[0] || p->edge_demand[1];
    bool wrap = p->wrap_demand ||
        (((s->inte[0] | s->inte[1]) & ~s->intr) & (1u << p->index));
    bool latch = false;

    for (unsigned ch = 0; ch < 2; ch++) {
        latch |= pwm_configuration_valid(p, ch, p->active_cc, p->active_top) !=
                 pwm_configuration_valid(p, ch, p->cc, p->top);
    }

    timer_del(p->timer);
    if (s->held_reset || !(p->csr & 1) || !p->period ||
        (!edges && !wrap && !latch)) {
        return;
    }
    if (wrap || latch ||
        (edges && (p->cc != p->active_cc || p->top != p->active_top))) {
        counts = pwm_until_wrap(p);
    }
    for (unsigned ch = 0; ch < 2; ch++) {
        unsigned cc = (p->active_cc >> (16 * ch)) & 0xffff;
        uint64_t period = (p->active_top + 1) * ((p->csr & 2) ? 2 : 1);
        uint64_t pos = (p->csr & 2) && p->down ? period - 1 - p->ctr : p->ctr;

        if (!p->edge_demand[ch] || (ch && mode) || !cc) {
            continue;
        }
        if (p->ctr > p->active_top) {
            counts = 1; /* Explicit out-of-period CTR write: settle to normal. */
            continue;
        }
        if (cc > p->active_top) {
            continue;
        }
        uint64_t targets[] = { cc, p->csr & 2 ? period - cc : 0 };

        for (unsigned i = 0; i < 2; i++) {
            uint64_t distance = (targets[i] + period - pos) % period;

            counts = MIN(counts, distance ? distance : period);
        }
    }
    if (counts == UINT64_MAX) {
        return;
    }
    if (latch && !edges && !wrap) {
        /* Only the latch is observed: service phase requests at its deadline. */
        bool advance = (p->csr & 0x80) && divisor > 16;
        uint64_t pulses = counts + !!(p->csr & 0x40) - advance;

        ticks = pulses ? (pulses * divisor - p->accumulator + 15) / 16 : 0;
        if (advance) {
            /* First unused slot after any consecutive ordinary count pulses. */
            ticks = MAX(ticks, p->accumulator / (divisor - 16) + 1);
            /* The ordinary wrap may precede that unused slot. */
            ticks = MIN(ticks, (counts * divisor - p->accumulator + 15) / 16);
        }
    } else if ((p->csr & 0x80) && divisor > 16) {
        ticks = 1;
    } else if (!mode || (mode == 1 && p->input)) {
        uint64_t pulses = p->csr & 0x40 ? 1 : counts;

        ticks = (pulses * divisor - p->accumulator + 15) / 16;
    } else if (mode >= 2 && p->input != p->previous_input &&
               (mode == 2 ? p->input : !p->input) &&
               p->accumulator + 16 >= divisor &&
               (counts == 1 || (p->csr & 0x40))) {
        ticks = 1;
    } else {
        return;
    }
    __uint128_t delay = (__uint128_t)p->period * ticks + p->fraction;

    timer_mod(p->timer, p->epoch_ns + (delay >> 32) + !!(uint32_t)delay);
}

static void pwm_reanchor(RP2350PWMSlice *p)
{
    p->epoch_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    p->fraction = 0;
    pwm_schedule(p);
}

static void pwm_wrapped(RP2350PWMSlice *p, uint64_t wraps)
{
    p->owner->intr |= 1u << p->index;
    pwm_irqs(p->owner);
    if (p->wrap_demand) {
        while (wraps--) {
            qemu_set_irq(p->owner->dreq[p->index], 1);
            qemu_set_irq(p->owner->dreq[p->index], 0);
        }
    }
}

static void pwm_count(RP2350PWMSlice *p)
{
    bool wrap = false;

    if (p->csr & 2) {
        if (p->down) {
            if (!p->ctr) {
                p->down = false;
                wrap = true;
            } else {
                p->ctr--;
            }
        } else if (p->ctr == p->active_top) {
            p->down = true;
        } else {
            p->ctr = (p->ctr + 1) & 0xffff;
        }
    } else if (p->ctr == p->active_top || p->ctr == 0xffff) {
        p->ctr = 0;
        wrap = true;
    } else {
        p->ctr++;
    }
    if (wrap) {
        p->active_cc = p->cc;
        p->active_top = p->top;
        pwm_wrapped(p, 1);
    }
}

static void pwm_cycle(RP2350PWMSlice *p)
{
    unsigned mode = (p->csr >> 4) & 3;
    unsigned divisor = p->div ? p->div : 4096;
    bool trigger = !mode || (mode == 1 ? p->input :
        mode == 2 ? p->input && !p->previous_input :
                    !p->input && p->previous_input);
    bool pulse = false;

    p->previous_input = p->input;
    if (trigger) {
        p->accumulator += 16;
        if (p->accumulator >= divisor) {
            p->accumulator -= divisor;
            pulse = true;
        }
    }
    if (!pulse && divisor > 16 && (p->csr & 0x80)) {
        p->csr &= ~0x80u;
        pulse = true;
    } else if (pulse && (p->csr & 0x40)) {
        p->csr &= ~0x40u;
        pulse = false;
    }
    if (pulse) {
        pwm_count(p);
    }
}

static void pwm_counts(RP2350PWMSlice *p, uint64_t counts)
{
    uint64_t first = pwm_until_wrap(p), wraps = 0;

    if (counts >= first) {
        counts -= first;
        p->active_cc = p->cc;
        p->active_top = p->top;
        p->ctr = 0;
        if (p->csr & 2) {
            p->down = false;
        }
        unsigned period = (p->active_top + 1) * ((p->csr & 2) ? 2 : 1);

        wraps = 1 + counts / period;
        counts %= period;
    }
    if (!(p->csr & 2)) {
        p->ctr = (p->ctr + counts) & 0xffff;
    } else {
        if (!p->down && p->ctr > p->active_top) {
            uint64_t zero = 65536 - p->ctr;

            if (counts < zero) {
                p->ctr += counts;
                return;
            }
            counts -= zero;
            p->ctr = 0;
        }
        if (!p->down) {
            unsigned turn = p->active_top + 1 - p->ctr;

            if (counts < turn) {
                p->ctr += counts;
            } else {
                p->ctr = p->active_top - (counts - turn);
                p->down = true;
            }
        } else {
            p->ctr -= counts;
        }
    }
    if (wraps) {
        pwm_wrapped(p, wraps);
    }
}

static void pwm_sync(RP2350PWMSlice *p)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    unsigned mode = (p->csr >> 4) & 3;

    if (p->synchronizing || p->owner->held_reset || !(p->csr & 1) || !p->period) {
        return;
    }
    p->synchronizing = true;
    __uint128_t elapsed = ((__uint128_t)(now - p->epoch_ns) << 32) - p->fraction;
    uint64_t ticks = elapsed / p->period;
    __uint128_t advance = (__uint128_t)ticks * p->period + p->fraction;

    p->epoch_ns += advance >> 32;
    p->fraction = advance;
    if (ticks && mode >= 2) {
        pwm_cycle(p);
        ticks--;
    }
    while (ticks && (p->csr & 0xc0)) {
        if ((p->csr & 0xc0) == 0x80 && p->div == 16) {
            break; /* ADV has no unused slot at full speed; retain it. */
        }
        if ((p->csr & 0x40) && ((mode == 1 && !p->input) || mode >= 2)) {
            break; /* No further eligible B events in this settled interval. */
        }
        pwm_cycle(p);
        ticks--;
    }
    if (!mode || (mode == 1 && p->input)) {
        unsigned divisor = p->div ? p->div : 4096;
        __uint128_t sum = (__uint128_t)ticks * 16 + p->accumulator;

        p->accumulator = sum % divisor;
        pwm_counts(p, sum / divisor);
    }
    if (ticks) {
        p->previous_input = p->input;
    }
    pwm_publish(p);
    p->synchronizing = false;
}

void rp2350_pwm_refresh(DeviceState *dev, unsigned channel)
{
    RP2350PWMSlice *p = &RP2350_PWM(dev)->slice[channel / 2];

    assert(channel < 24);
    pwm_sync(p);
    pwm_schedule(p);
}

bool rp2350_pwm_config_valid(DeviceState *dev, unsigned channel)
{
    rp2350_pwm_refresh(dev, channel);
    RP2350PWMSlice *p = &RP2350_PWM(dev)->slice[channel / 2];

    return pwm_configuration_valid(p, channel % 2, p->active_cc, p->active_top);
}

static void pwm_tick(void *opaque)
{
    RP2350PWMSlice *p = opaque;

    p->owner->callbacks++;
    pwm_sync(p);
    pwm_schedule(p);
}

static uint32_t pwm_alias(uint32_t old, uint32_t value, unsigned alias)
{
    switch (alias) {
    case 0: return value;
    case 1: return old ^ value;
    case 2: return old | value;
    default: return old & ~value;
    }
}

static MemTxResult pwm_read(void *opaque, hwaddr offset, uint64_t *data,
                           unsigned size, MemTxAttrs attrs)
{
    RP2350PWM *s = opaque;
    unsigned reg = offset & 0xfff;

    if (s->held_reset || reg > 0x10c) {
        return MEMTX_DECODE_ERROR;
    }
    for (unsigned i = 0; i < 12; i++) {
        pwm_sync(&s->slice[i]);
    }
    if (reg < 0xf0) {
        RP2350PWMSlice *p = &s->slice[reg / 20];

        switch (reg % 20) {
        case 0: *data = p->csr; break;
        case 4: *data = p->div; break;
        case 8: *data = p->ctr; break;
        case 12: *data = p->cc; break;
        case 16: *data = p->top; break;
        }
    } else if (reg == 0xf0) {
        *data = 0;
        for (unsigned i = 0; i < 12; i++) {
            *data |= (s->slice[i].csr & 1) << i;
        }
    } else if (reg == 0xf4) {
        *data = s->intr;
    } else {
        unsigned irq = (reg - 0xf8) / 12;

        switch ((reg - 0xf8) % 12) {
        case 0: *data = s->inte[irq]; break;
        case 4: *data = s->intf[irq]; break;
        case 8: *data = (s->intr & s->inte[irq]) | s->intf[irq]; break;
        }
    }
    return MEMTX_OK;
}

static MemTxResult pwm_write(void *opaque, hwaddr offset, uint64_t data,
                            unsigned size, MemTxAttrs attrs)
{
    RP2350PWM *s = opaque;
    unsigned reg = offset & 0xfff, alias = offset >> 12;

    if (s->held_reset || reg > 0x10c) {
        return MEMTX_DECODE_ERROR;
    }
    for (unsigned i = 0; i < 12; i++) {
        pwm_sync(&s->slice[i]);
    }
    if (reg < 0xf0) {
        RP2350PWMSlice *p = &s->slice[reg / 20];
        uint64_t old;
        uint32_t next;

        pwm_read(s, reg, &old, size, attrs);
        next = pwm_alias(old, data, alias);
        switch (reg % 20) {
        case 0:
            /* SC writes of zero do not cancel an outstanding request. */
            next = (next | (old & 0xc0)) & 0xff;
            if ((next & 0xc0) == 0xc0 ||
                ((next & 0x80) && p->div == 16)) {
                return MEMTX_DECODE_ERROR;
            }
            p->csr = next;
            if ((old ^ next) & 0x30) {
                p->previous_input = p->input;
            }
            if ((old ^ next) & 1) {
                if (!(next & 1)) {
                    p->active_cc = p->cc;
                    p->active_top = p->top;
                }
                pwm_reanchor(p);
            }
            break;
        case 4:
            next &= 0xfff;
            if (next && next < 16) {
                return MEMTX_DECODE_ERROR;
            }
            p->div = next;
            p->accumulator = 0;
            break;
        case 8:
            p->ctr = next & 0xffff;
            break;
        case 12:
            p->cc = next;
            if (!(p->csr & 1)) {
                p->active_cc = next;
            }
            break;
        case 16:
            p->top = next & 0xffff;
            if (!(p->csr & 1)) {
                p->active_top = p->top;
            }
            break;
        }
        pwm_publish(p);
    } else if (reg == 0xf0) {
        uint64_t old;
        uint32_t next;

        pwm_read(s, reg, &old, size, attrs);
        next = pwm_alias(old, data, alias) & 0xfff;
        for (unsigned i = 0; i < 12; i++) {
            RP2350PWMSlice *p = &s->slice[i];

            if (((old ^ next) >> i) & 1) {
                p->csr = (p->csr & ~1u) | ((next >> i) & 1);
                if (!(p->csr & 1)) {
                    p->active_cc = p->cc;
                    p->active_top = p->top;
                }
                pwm_reanchor(p);
                pwm_publish(p);
            }
        }
    } else if (reg == 0xf4) {
        s->intr &= ~(data & 0xfff);
    } else {
        unsigned irq = (reg - 0xf8) / 12;
        unsigned field = (reg - 0xf8) % 12;

        if (field != 8) {
            uint32_t *value = field == 0 ? &s->inte[irq] : &s->intf[irq];

            *value = pwm_alias(*value, data, alias) & 0xfff;
        }
    }
    pwm_irqs(s);
    for (unsigned i = 0; i < 12; i++) {
        pwm_schedule(&s->slice[i]);
    }
    return MEMTX_OK;
}

static const MemoryRegionOps pwm_ops = {
    .read_with_attrs = pwm_read,
    .write_with_attrs = pwm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void pwm_input(void *opaque, int n, int level)
{
    /*
     * IO publishes every B input on each pin change; this is a hot path.
     * The opaque is always this device (qdev_init_gpio_in_named below), so
     * skip the checked QOM cast and its tracepoint call.
     */
    RP2350PWMSlice *p = &((RP2350PWM *)opaque)->slice[n];

    if (p->input != !!level) {
        pwm_sync(p);
        p->input = level;
        pwm_schedule(p);
    }
}

static void pwm_edge_demand(void *opaque, int n, int level)
{
    RP2350PWMSlice *p = &RP2350_PWM(opaque)->slice[n / 2];

    pwm_sync(p);
    p->edge_demand[n % 2] = level;
    pwm_schedule(p);
}

static void pwm_wrap_demand(void *opaque, int n, int level)
{
    RP2350PWMSlice *p = &RP2350_PWM(opaque)->slice[n];

    pwm_sync(p);
    p->wrap_demand = level;
    pwm_schedule(p);
}

static void pwm_reset_input(void *opaque, int n, int level)
{
    RP2350PWM *s = opaque;

    if (s->held_reset == !!level) {
        return;
    }
    s->held_reset = level;
    if (level) {
        s->intr = s->inte[0] = s->inte[1] = s->intf[0] = s->intf[1] = 0;
        for (unsigned i = 0; i < 12; i++) {
            RP2350PWMSlice *p = &s->slice[i];

            timer_del(p->timer);
            p->csr = p->ctr = p->cc = p->active_cc = p->accumulator = 0;
            p->div = 16;
            p->top = p->active_top = 65535;
            p->down = false;
            p->previous_input = p->input;
            p->published = false;
            pwm_publish(p);
        }
        pwm_irqs(s);
    }
}

static void pwm_clock(void *opaque, ClockEvent event)
{
    RP2350PWM *s = opaque;

    for (unsigned i = 0; i < 12; i++) {
        pwm_sync(&s->slice[i]);
        s->slice[i].period = clock_get(s->sys);
        pwm_reanchor(&s->slice[i]);
        pwm_publish(&s->slice[i]);
    }
}

static void pwm_get_callbacks(Object *obj, Visitor *v, const char *name,
                              void *opaque, Error **errp)
{
    uint64_t value = RP2350_PWM(obj)->callbacks;

    visit_type_uint64(v, name, &value, errp);
}

static void pwm_init(Object *obj)
{
    RP2350PWM *s = RP2350_PWM(obj);

    for (unsigned i = 0; i < 12; i++) {
        s->slice[i].owner = s;
        s->slice[i].index = i;
        s->slice[i].timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, pwm_tick,
                                       &s->slice[i]);
        s->slice[i].div = 16;
        s->slice[i].top = s->slice[i].active_top = 65535;
    }
    s->sys = qdev_init_clock_in(DEVICE(s), "sys", pwm_clock, s, ClockUpdate);
    qdev_init_gpio_in_named(DEVICE(s), pwm_reset_input, "reset", 1);
    qdev_init_gpio_in_named(DEVICE(s), pwm_input, "b-input", 12);
    qdev_init_gpio_in_named(DEVICE(s), pwm_edge_demand, "edge-demand", 24);
    qdev_init_gpio_in_named(DEVICE(s), pwm_wrap_demand, "wrap-demand", 12);
    qdev_init_gpio_out_named(DEVICE(s), s->out, "out", 24);
    qdev_init_gpio_out_named(DEVICE(s), s->oe, "oe", 24);
    qdev_init_gpio_out_named(DEVICE(s), s->dreq, "dreq", 12);
    qdev_init_gpio_out_named(DEVICE(s), s->config_valid, "config-valid", 24);
    object_property_add(obj, "timer-callbacks", "uint64", pwm_get_callbacks,
                        NULL, NULL, NULL);
    for (unsigned i = 0; i < 2; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq[i]);
    }
    memory_region_init_io(&s->mmio, obj, &pwm_ops, s, TYPE_RP2350_PWM, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
}

static void pwm_finalize(Object *obj)
{
    RP2350PWM *s = RP2350_PWM(obj);

    for (unsigned i = 0; i < 12; i++) {
        timer_free(s->slice[i].timer);
    }
}

static const TypeInfo pwm_info = {
    .name = TYPE_RP2350_PWM,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350PWM),
    .instance_init = pwm_init,
    .instance_finalize = pwm_finalize,
};

static void pwm_register_types(void)
{
    type_register_static(&pwm_info);
}

type_init(pwm_register_types)
