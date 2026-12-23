/*
 * CPU-free test composition of the production PIO device. No PIO semantics.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/arm/machines-qom.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/resettable.h"
#include "hw/misc/rp2350-pio.h"
#include "system/address-spaces.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "rp2350-pio-dreq-fixture.h"

#define TYPE_PIO_FIXTURE MACHINE_TYPE_NAME("rp2350-pio-fixture")
OBJECT_DECLARE_SIMPLE_TYPE(PIOFixture, PIO_FIXTURE)
#define TRACE_CAPACITY 65536

typedef struct PinRecord {
    int64_t ns;
    uint64_t pins, oe;
    uint64_t peer_low, resolved, active_high;
} PinRecord;

struct PIOFixture {
    MachineState parent_obj;
    DeviceState *pio[3];
    DeviceState *dreq_peer;
    uint32_t pio_count, observe_pio, pin_count;
    uint32_t input_pio_mask;
    uint32_t pio_nonsecure_mask;
    uint64_t gpio_nonsecure_mask;
    Clock *clock;
    MemoryRegion controls;
    uint64_t input, pins, oe;
    uint64_t external_input, peer_low, active_high;
    uint64_t open_drain_mask, oe_invert_mask;
    uint32_t count, selector, overflow, irq_outputs;
    uint32_t hstx_source;
    QEMUTimer *queued_clock;
    uint64_t queued_deadline, armed_deadline;
    uint32_t queued_hz, armed_hz;
    int64_t fired_ns;
    uint32_t count_before, count_after;
    bool queued_fired, queued_rejected;
    QEMUTimer *queued_input;
    uint64_t input_deadline, armed_input_deadline;
    uint32_t input_vector, armed_input_vector;
    int64_t input_fired_ns;
    bool input_fired, input_rejected;
    PinRecord records[TRACE_CAPACITY];
};

static void fixture_record(PIOFixture *s);

static void fixture_publish_levels(PIOFixture *s, unsigned base, unsigned width)
{
    uint32_t mask = s->input_pio_mask ? s->input_pio_mask :
                    1u << s->observe_pio;
    unsigned i, n;

    assert(bql_locked());
    /* GPIO callbacks only store levels; no PIO evaluation between bits. */
    for (n = 0; n < s->pio_count; n++) {
        if (mask & (1u << n)) {
            for (i = base; i < base + width; i++) {
                qemu_set_irq(qdev_get_gpio_in_named(s->pio[n], "gpio-in", i),
                             (s->input >> i) & 1);
            }
        }
    }
}

/* Digital test-bench pullups and OEOVER; never replaces raw PIO intent. */
static void fixture_settle(PIOFixture *s)
{
    uint64_t enabled = (s->oe ^ s->oe_invert_mask) & s->open_drain_mask;
    uint64_t old = s->input;

    assert(bql_locked());
    s->active_high = enabled & s->pins;
    s->input = (s->external_input & ~s->open_drain_mask) |
               (s->open_drain_mask & ~((enabled & ~s->pins) | s->peer_low));
    fixture_publish_levels(s, 0, s->pin_count);
    if (old != s->input) {
        fixture_record(s);
    }
}

static void fixture_publish_input(PIOFixture *s, unsigned base,
                                  unsigned width, uint32_t value)
{
    s->external_input = deposit64(s->external_input, base, width, value);
    if (s->open_drain_mask) {
        fixture_settle(s);
    } else {
        /* Keep the original mask-zero publication and recorder behavior. */
        s->input = deposit64(s->input, base, width, value);
        fixture_publish_levels(s, base, width);
    }
}

/*
 * TESTONLY queued-input controls: 80/84 staged deadline lo/hi RW, 88 vector
 * RW, 8c command WO (1 ARM, 2 CANCEL), 90 status RO (pending/fired/rejected),
 * 94/98 fired time lo/hi RO, 9c actual pre-T order audit RO (same as clock).
 * Only 32-pin mode is supported; staged fields latch on successful ARM.
 * Queued clock/input events cannot overlap. CANCEL/reset preserve history.
 * One BQL callback publishes all bits before fired; no source work settlement
 * or source timer manipulation. Coincident sampling follows actual callback
 * order, not a silicon timing rule or equivalent-order requirement.
 */
static void fixture_queued_input(void *opaque)
{
    PIOFixture *s = opaque;

    assert(bql_locked());
    s->input_fired_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    fixture_publish_input(s, 0, 32, s->armed_input_vector);
    s->input_fired = true;
}

static void fixture_input_command(PIOFixture *s, uint32_t command)
{
    assert(bql_locked());
    if (command == 2) {
        timer_del(s->queued_input);
        return;
    }
    if (command != 1 || timer_pending(s->queued_input) ||
        timer_pending(s->queued_clock) || s->pin_count != 32 ||
        s->input_deadline > INT64_MAX ||
        s->input_deadline <= qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL)) {
        s->input_rejected = true;
        return;
    }
    s->armed_input_deadline = s->input_deadline;
    s->armed_input_vector = s->input_vector;
    s->input_fired = s->input_rejected = false;
    s->input_fired_ns = 0;
    timer_mod_ns(s->queued_input, s->armed_input_deadline);
}

/*
 * TESTONLY queued-clock controls, all 32-bit accesses:
 * 58/5c staged deadline ns lo/hi RW; 60 staged Hz RW; 64 command WO
 * (1 ARM, 2 CANCEL); 68 status RO (pending/fired/rejected bits 0/1/2);
 * 6c/70 fired ns lo/hi RO; 74/78 recorder counts before/after update RO;
 * 7c queue audit RO (0 inconclusive, 1 queued first, 2 source first).
 * Only successful ARM clears fired snapshots and the rejection flag.
 * CANCEL and PIO-only reset do not clear history or restore a clock rate.
 * Counts are coalesced recorder entries, not logical work or edge counts.
 * QOM zero-initializes all staged/status/fired/count fields; timer starts idle.
 * A valid run permits staging/reads, but no reset, other clock write or
 * timer-affecting configuration change between ARM and firing. Reach T without
 * overshoot and require fired_ns == T as a fixture guard, not a PIO assertion.
 * Audit 1/2 applies only at the pre-T read, with no later cancel/rearm
 * stimulus; audit 0 is inconclusive. Same-rate ARM proves nothing.
 */
static void fixture_queued_clock(void *opaque)
{
    PIOFixture *s = opaque;

    assert(bql_locked());
    s->fired_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->count_before = s->count;
    /* Production owns old-rate settlement; no direct PIO callback dispatch. */
    clock_update_hz(s->clock, s->armed_hz);
    s->count_after = s->count;
    s->queued_fired = true;
}

static void fixture_queue_command(PIOFixture *s, uint32_t command)
{
    uint64_t current_period = clock_get(s->clock);
    uint64_t target_period = CLOCK_PERIOD_FROM_HZ(s->queued_hz);

    assert(bql_locked());
    if (command == 2) {
        timer_del(s->queued_clock);
        return;
    }
    if (command != 1 || timer_pending(s->queued_clock) ||
        timer_pending(s->queued_input) ||
        s->queued_deadline > INT64_MAX ||
        s->queued_deadline <= qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) ||
        !current_period || (uint32_t)current_period ||
        !target_period || (uint32_t)target_period) {
        s->queued_rejected = true;
        return;
    }
    /* Validate before touching the live timer or its latched configuration. */
    s->armed_deadline = s->queued_deadline;
    s->armed_hz = s->queued_hz;
    s->queued_fired = s->queued_rejected = false;
    s->fired_ns = 0;
    s->count_before = s->count_after = 0;
    timer_mod_ns(s->queued_clock, s->armed_deadline);
}

static uint32_t fixture_queue_audit(PIOFixture *s, QEMUTimer *queued,
                                    uint64_t deadline)
{
    RP2350PIO *pio = RP2350_PIO(s->pio[0]);
    QEMUTimer *source = pio->fabric ? pio->fabric->timer : pio->timer;

    /*
     * Pinned scheduler diagnostics only, serialized by the existing I/O lock.
     * Read before dispatch: a firing timer has already left the real list.
     * Never infer insertion order from arm requests or callback observations.
     */
    assert(bql_locked());
    if (!timer_pending(queued) || !timer_pending(source) ||
        queued->timer_list != source->timer_list ||
        timer_expire_time_ns(queued) != deadline ||
        timer_expire_time_ns(source) != deadline) {
        return 0;
    }
    if (queued->next == source) {
        return 1;
    }
    if (source->next == queued) {
        return 2;
    }
    return 0;
}

static void fixture_record(PIOFixture *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    PinRecord *r;

    if (s->count && s->records[s->count - 1].ns == now) {
        r = &s->records[s->count - 1];
    } else if (s->count < TRACE_CAPACITY) {
        r = &s->records[s->count++];
    } else {
        s->overflow = 1;
        return;
    }
    *r = (PinRecord) {
        .ns = now, .pins = s->pins, .oe = s->oe,
        .peer_low = s->peer_low, .resolved = s->input,
        .active_high = s->active_high,
    };
}

static void fixture_output(void *opaque, int n, int level)
{
    PIOFixture *s = opaque;
    uint64_t *word = n < s->pin_count ? &s->pins : &s->oe;
    uint64_t old = *word;

    *word = deposit64(*word, n % s->pin_count, 1, !!level);
    if (old != *word) {
        if (s->open_drain_mask) {
            fixture_settle(s);
        }
        fixture_record(s);
    }
}

static void fixture_irq(void *opaque, int n, int level)
{
    PIOFixture *s = opaque;

    s->irq_outputs = deposit32(s->irq_outputs, n, 1, !!level);
    if (s->dreq_peer) {
        rp2350_pio_dreq_fixture_irq(s->dreq_peer);
    }
}

static void fixture_hstx_source(void *opaque, int n, int level)
{
    PIOFixture *s = opaque;

    s->hstx_source = deposit32(s->hstx_source, n, 1, !!level);
}

static uint64_t fixture_read(void *opaque, hwaddr offset, unsigned size)
{
    PIOFixture *s = opaque;
    PinRecord zero = { 0 };
    PinRecord *r = s->selector < s->count ? &s->records[s->selector] : &zero;

    switch (offset) {
    case 0: return (uint32_t)s->input;
    case 4: return (uint32_t)s->pins;
    case 8: return (uint32_t)s->oe;
    case 12: return clock_get_hz(s->clock);
    case 20: return s->count;
    case 24: return s->selector;
    case 28: return (uint32_t)r->ns;
    case 32: return (uint64_t)r->ns >> 32;
    case 36: return (uint32_t)r->pins;
    case 40: return (uint32_t)r->oe;
    case 44: return s->overflow;
    case 48: return s->input >> 32;
    case 52: return s->pins >> 32;
    case 56: return s->oe >> 32;
    case 60: return r->pins >> 32;
    case 64: return r->oe >> 32;
    case 68: return s->irq_outputs;
    case 72: return s->hstx_source;
    case 76: return s->pio_nonsecure_mask;
    case 80: return (uint32_t)s->gpio_nonsecure_mask;
    case 84: return s->gpio_nonsecure_mask >> 32;
    case 0x58: return (uint32_t)s->queued_deadline;
    case 0x5c: return s->queued_deadline >> 32;
    case 0x60: return s->queued_hz;
    case 0x64: return 0;
    case 0x68:
        return timer_pending(s->queued_clock) | (s->queued_fired << 1) |
               (s->queued_rejected << 2);
    case 0x6c: return (uint32_t)s->fired_ns;
    case 0x70: return (uint64_t)s->fired_ns >> 32;
    case 0x74: return s->count_before;
    case 0x78: return s->count_after;
    case 0x7c:
        return fixture_queue_audit(s, s->queued_clock, s->armed_deadline);
    case 0x80: return (uint32_t)s->input_deadline;
    case 0x84: return s->input_deadline >> 32;
    case 0x88: return s->input_vector;
    case 0x8c: return 0;
    case 0x90:
        return timer_pending(s->queued_input) | (s->input_fired << 1) |
               (s->input_rejected << 2);
    case 0x94: return (uint32_t)s->input_fired_ns;
    case 0x98: return (uint64_t)s->input_fired_ns >> 32;
    case 0x9c:
        return fixture_queue_audit(s, s->queued_input, s->armed_input_deadline);
    case 0xa0: return (uint32_t)s->peer_low;
    case 0xa4: return s->peer_low >> 32;
    case 0xa8: return (uint32_t)s->input;
    case 0xac: return s->input >> 32;
    case 0xb0: return (uint32_t)s->active_high;
    case 0xb4: return s->active_high >> 32;
    case 0xb8: return (uint32_t)r->peer_low;
    case 0xbc: return r->peer_low >> 32;
    case 0xc0: return (uint32_t)r->resolved;
    case 0xc4: return r->resolved >> 32;
    case 0xc8: return (uint32_t)r->active_high;
    case 0xcc: return r->active_high >> 32;
    default: return 0;
    }
}

static void fixture_write(void *opaque, hwaddr offset, uint64_t value,
                          unsigned size)
{
    PIOFixture *s = opaque;
    unsigned i;

    switch (offset) {
    case 0:
    case 48: {
        unsigned base = offset ? 32 : 0;
        unsigned width = offset ? 16 : 32;

        if (base && s->pin_count != 48) {
            break;
        }
        fixture_publish_input(s, base, width, value);
        break;
    }
    case 12:
        clock_update_hz(s->clock, value);
        break;
    case 16:
        for (i = 0; i < s->pio_count; i++) {
            device_cold_reset(s->pio[i]);
        }
        break;
    case 24:
        s->selector = value;
        break;
    case 0x58:
        s->queued_deadline = deposit64(s->queued_deadline, 0, 32, value);
        break;
    case 0x5c:
        s->queued_deadline = deposit64(s->queued_deadline, 32, 32, value);
        break;
    case 0x60:
        s->queued_hz = value;
        break;
    case 0x64:
        fixture_queue_command(s, value);
        break;
    case 0x80:
        s->input_deadline = deposit64(s->input_deadline, 0, 32, value);
        break;
    case 0x84:
        s->input_deadline = deposit64(s->input_deadline, 32, 32, value);
        break;
    case 0x88:
        s->input_vector = value;
        break;
    case 0x8c:
        fixture_input_command(s, value);
        break;
    case 0xa0:
    case 0xa4: {
        uint64_t old = s->peer_low;

        s->peer_low = deposit64(old, offset == 0xa0 ? 0 : 32, 32, value) &
                      s->open_drain_mask;
        if (old != s->peer_low) {
            fixture_settle(s);
            fixture_record(s);
        }
        break;
    }
    }
}

static const MemoryRegionOps fixture_ops = {
    .read = fixture_read,
    .write = fixture_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void fixture_init(MachineState *machine)
{
    PIOFixture *s = PIO_FIXTURE(machine);
    qemu_irq *outputs = qemu_allocate_irqs(fixture_output, s, 2 * s->pin_count);
    qemu_irq *interrupts = qemu_allocate_irqs(fixture_irq, s, 2);
    qemu_irq *hstx = qemu_allocate_irqs(fixture_hstx_source, s, 8);
    unsigned i;

    if (s->observe_pio >= s->pio_count) {
        error_setg(&error_fatal, "observe-pio must be less than pio-count");
    }
    if (s->input_pio_mask >> s->pio_count) {
        error_setg(&error_fatal, "input-pio-mask references absent PIO blocks");
    }
    if ((s->open_drain_mask >> s->pin_count) ||
        (s->oe_invert_mask & ~s->open_drain_mask)) {
        error_setg(&error_fatal,
                   "open-drain-mask must fit pin-count; oe-invert-mask must be a subset");
    }
    s->clock = clock_new(OBJECT(machine), "clk_sys");
    clock_set_hz(s->clock, 100000000);
    if (s->pio_count == 1) {
        s->pio[0] = qdev_new(TYPE_RP2350_PIO);
        object_property_add_child(OBJECT(machine), "pio", OBJECT(s->pio[0]));
        qdev_connect_clock_in(s->pio[0], "clk_sys", s->clock);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(s->pio[0]), &error_fatal);
    } else {
        DeviceState *dev = qdev_new(TYPE_RP2350_PIO_FABRIC);
        RP2350PIOFabric *fabric = RP2350_PIO_FABRIC(dev);

        object_property_add_child(OBJECT(machine), "fabric", OBJECT(dev));
        qdev_connect_clock_in(dev, "clk_sys", s->clock);
        qdev_realize_and_unref(dev, NULL, &error_fatal);
        for (i = 0; i < s->pio_count; i++) {
            s->pio[i] = DEVICE(&fabric->pio[i]);
        }
    }
    for (i = 0; i < s->pio_count; i++) {
        RP2350PIO *pio = RP2350_PIO(s->pio[i]);

        /* Static external policy, installed before the first clock/MMIO event. */
        pio->nonsecure = !!(s->pio_nonsecure_mask & (1u << i));
        pio->gpio_nonsecure_mask = s->gpio_nonsecure_mask;
        sysbus_mmio_map(SYS_BUS_DEVICE(s->pio[i]), 0,
                        0x50200000 + i * 0x100000);
    }
    s->dreq_peer = rp2350_pio_dreq_fixture_init(OBJECT(machine), s->pio,
                                               s->pio_count);
    for (i = 0; i < s->pin_count; i++) {
        qdev_connect_gpio_out_named(s->pio[s->observe_pio], "pins", i,
                                    outputs[i]);
        qdev_connect_gpio_out_named(s->pio[s->observe_pio], "oe", i,
                                    outputs[i + s->pin_count]);
    }
    /* GPIO connections and their QOM parent now hold the IRQ references. */
    qemu_free_irqs(outputs, 2 * s->pin_count);
    for (i = 0; i < 2; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(s->pio[s->observe_pio]), i,
                           interrupts[i]);
    }
    qemu_free_irqs(interrupts, 2);
    for (i = 0; i < 8; i++) {
        qdev_connect_gpio_out_named(s->pio[s->observe_pio], "hstx-source", i,
                                    hstx[i]);
    }
    qemu_free_irqs(hstx, 8);
    memory_region_init_io(&s->controls, OBJECT(machine), &fixture_ops, s,
                          "pio-fixture-controls", 0x1000);
    memory_region_add_subregion(get_system_memory(), 0x10000000, &s->controls);
    s->queued_clock = timer_new_ns(QEMU_CLOCK_VIRTUAL, fixture_queued_clock, s);
    s->queued_input = timer_new_ns(QEMU_CLOCK_VIRTUAL, fixture_queued_input, s);
    if (s->open_drain_mask) {
        fixture_settle(s);
    }
    fixture_record(s);
}

static void fixture_instance_finalize(Object *obj)
{
    PIOFixture *s = PIO_FIXTURE(obj);

    if (s->queued_clock) {
        timer_free(s->queued_clock);
    }
    if (s->queued_input) {
        timer_free(s->queued_input);
    }
}

static void fixture_instance_init(Object *obj)
{
    PIO_FIXTURE(obj)->pio_count = 1;
    PIO_FIXTURE(obj)->pin_count = 32;
}

static void fixture_get_property(Object *obj, Visitor *v, const char *name,
                                  void *opaque, Error **errp)
{
    PIOFixture *s = PIO_FIXTURE(obj);
    uint32_t value = !strcmp(name, "pio-count") ? s->pio_count :
                     !strcmp(name, "input-pio-mask") ? s->input_pio_mask :
                     !strcmp(name, "pin-count") ? s->pin_count : s->observe_pio;

    visit_type_uint32(v, name, &value, errp);
}

static void fixture_set_property(Object *obj, Visitor *v, const char *name,
                                  void *opaque, Error **errp)
{
    PIOFixture *s = PIO_FIXTURE(obj);
    uint32_t value;

    if (s->clock) {
        error_setg(errp, "%s cannot change after fixture initialization", name);
        return;
    }
    if (!visit_type_uint32(v, name, &value, errp)) {
        return;
    }
    if (!strcmp(name, "pio-count")) {
        if (value != 1 && value != 3) {
            error_setg(errp, "pio-count must be 1 or 3");
            return;
        }
        s->pio_count = value;
    } else if (!strcmp(name, "input-pio-mask")) {
        if (value & ~7u) {
            error_setg(errp, "input-pio-mask must fit bits2:0");
            return;
        }
        s->input_pio_mask = value;
    } else if (!strcmp(name, "pin-count")) {
        if (value != 32 && value != 48) {
            error_setg(errp, "pin-count must be 32 or 48");
            return;
        }
        s->pin_count = value;
    } else {
        if (value > 2) {
            error_setg(errp, "observe-pio must be 0, 1 or 2");
            return;
        }
        s->observe_pio = value;
    }
}

static void fixture_get_policy(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    PIOFixture *s = PIO_FIXTURE(obj);

    if (!strcmp(name, "pio-nonsecure-mask")) {
        visit_type_uint32(v, name, &s->pio_nonsecure_mask, errp);
    } else if (!strcmp(name, "open-drain-mask")) {
        visit_type_uint64(v, name, &s->open_drain_mask, errp);
    } else if (!strcmp(name, "oe-invert-mask")) {
        visit_type_uint64(v, name, &s->oe_invert_mask, errp);
    } else {
        visit_type_uint64(v, name, &s->gpio_nonsecure_mask, errp);
    }
}

static void fixture_set_policy(Object *obj, Visitor *v, const char *name,
                               void *opaque, Error **errp)
{
    PIOFixture *s = PIO_FIXTURE(obj);
    uint64_t value;

    if (s->clock) {
        error_setg(errp, "%s cannot change after fixture initialization", name);
        return;
    }
    if (!strcmp(name, "pio-nonsecure-mask")) {
        uint32_t mask;

        if (!visit_type_uint32(v, name, &mask, errp)) {
            return;
        }
        if (mask & ~7u) {
            error_setg(errp, "%s must fit bits2:0", name);
            return;
        }
        s->pio_nonsecure_mask = mask;
    } else {
        if (!visit_type_uint64(v, name, &value, errp)) {
            return;
        }
        if (value >> 48) {
            error_setg(errp, "%s must fit bits47:0", name);
            return;
        }
        if (!strcmp(name, "open-drain-mask")) {
            s->open_drain_mask = value;
        } else if (!strcmp(name, "oe-invert-mask")) {
            s->oe_invert_mask = value;
        } else {
            s->gpio_nonsecure_mask = value;
        }
    }
}

static void fixture_class_init(ObjectClass *klass, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);

    mc->desc = "CPU-free RP2350 PIO production-device test fixture";
    mc->init = fixture_init;
    mc->max_cpus = 1;
    mc->default_ram_size = 0;
    mc->no_serial = mc->no_parallel = mc->no_floppy = mc->no_cdrom = true;
    object_class_property_add(klass, "pio-count", "uint32",
                              fixture_get_property, fixture_set_property,
                              NULL, NULL);
    object_class_property_add(klass, "observe-pio", "uint32",
                              fixture_get_property, fixture_set_property,
                              NULL, NULL);
    object_class_property_add(klass, "input-pio-mask", "uint32",
                              fixture_get_property, fixture_set_property,
                              NULL, NULL);
    object_class_property_add(klass, "pin-count", "uint32",
                              fixture_get_property, fixture_set_property,
                              NULL, NULL);
    object_class_property_add(klass, "pio-nonsecure-mask", "uint32",
                              fixture_get_policy, fixture_set_policy,
                              NULL, NULL);
    object_class_property_add(klass, "gpio-nonsecure-mask", "uint64",
                              fixture_get_policy, fixture_set_policy,
                              NULL, NULL);
    object_class_property_add(klass, "open-drain-mask", "uint64",
                              fixture_get_policy, fixture_set_policy,
                              NULL, NULL);
    object_class_property_add(klass, "oe-invert-mask", "uint64",
                              fixture_get_policy, fixture_set_policy,
                              NULL, NULL);
}

static const TypeInfo fixture_info = {
    .name = TYPE_PIO_FIXTURE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(PIOFixture),
    .instance_init = fixture_instance_init,
    .instance_finalize = fixture_instance_finalize,
    .class_init = fixture_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { TYPE_TARGET_ARM_MACHINE },
        { }
    },
};

static void fixture_register_types(void)
{
    type_register_static(&fixture_info);
}
type_init(fixture_register_types)
