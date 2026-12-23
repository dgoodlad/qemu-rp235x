/* Passive Bank0 ABI-v1 panel receiver; no pixel or pin injection interface.
 * It samples the pads and defers delivery to a bottom half.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/display/st7789t3.h"
#include "hw/misc/rp2350-pads.h"
#include "hw/misc/rp2350-io.h"
#include "hw/misc/rp2350-pio.h"
#include "hw/ssi/rp2350-spi.h"
#include "migration/vmstate.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"

#define TYPE_RP2350_PANEL "rp2350-panel-receiver"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350Panel, RP2350_PANEL)
#define CAPACITY 16384

/* Initial controls and data precede clock; queries are not publications. */
static const unsigned pins[] = { 17, 16, 20, 15, 19, 18 };
static const char *const signals[] = {
    "cs", "dc", "resx", "backlight", "sda", "scl"
};
typedef struct Record {
    RP2350PinSnapshot snapshot;
    unsigned index;
} Record;

struct RP2350Panel {
    DeviceState parent;
    DeviceState *pads, *panel, *spi, *io;
    RP2350PIOFabric *pio;
    bool edge_level;
    qemu_irq *inputs, previous[6];
    qemu_irq decoder_in[6]; /* Cached: named lookup is per edge. */
    QEMUBH *bh;
    Record queue[CAPACITY];
    unsigned head, count;
    uint64_t errors, callbacks, delivered, edges, high_water;
    bool levels[6], available[6], reset_seen, cs_seen;
    bool route_valid;
    uint64_t route_epoch, route_checks;
};

static void enqueue(RP2350Panel *s, unsigned n, RP2350PinSnapshot snapshot)
{
    if (s->count == CAPACITY) {
        s->errors |= 2;
        return;
    }
    s->queue[(s->head + s->count++) % CAPACITY] = (Record) { snapshot, n };
    s->high_water = MAX(s->high_water, s->count);
    qemu_bh_schedule(s->bh);
}

static void observe(void *opaque, int n, int value)
{
    RP2350Panel *s = opaque;
    RP2350PinSnapshot snapshot = rp2350_pad_snapshot(s->pads, pins[n]);

    s->callbacks++;
    if (snapshot.state != (uint32_t)value) {
        s->errors |= 1;
    }
    enqueue(s, n, snapshot);
    /* Copy the committed snapshot before forwarding to another ABI observer. */
    qemu_set_irq(s->previous[n], value);
}

static void drain(void *opaque)
{
    RP2350Panel *s = opaque;

    while (s->count) {
        Record r = s->queue[s->head];
        unsigned n = r.index, function = (r.snapshot.state >> 16) & 31;
        bool level = r.snapshot.state & 1;
        bool driven = (r.snapshot.state & 2) && !(r.snapshot.state & 64);
        bool rising = n == 5 && level && !s->levels[5];

        s->head = (s->head + 1) % CAPACITY;
        s->count--;
        s->available[n] = driven && function == (n >= 4 ? 1 : 5);
        /* Ignore boot high-Z, not inferred Boolean levels. Require an actual
         * driven hardware reset before claiming decoded production traffic.
         */
        if (n == 2 && s->available[2] && !level) {
            s->reset_seen = true;
        }
        if (n == 0 && s->available[0]) {
            s->cs_seen = true;
        }
        /* Shared touch reset can precede software-CS configuration. Until
         * the first qualified CS publication the decoder stays deselected;
         * no startup clock can claim a selected sample. Once seen, loss of
         * CS availability is an error, not another startup exemption.
         */
        if (rising && s->reset_seen && s->cs_seen && s->levels[2]) {
            if (!s->available[0] || !s->available[2] || !s->available[5]) {
                s->errors |= 4;
            } else if (!s->levels[0]) {
                if (!s->available[1] || !s->available[4]) {
                    s->errors |= 8;
                }
                s->edges++;
            }
        }
        /* Preserve duplicates, all intermediate changes and equal-time order.
         * An unavailable SDA causes no guessed data delivery; selected rising
         * edges require the latest preceding driven SDA record above.
         * Forward qualified clocks even before reset so decoder and adapter
         * never disagree about SCL. The required driven reset clears any
         * pre-reset parsing before a frame can be claimed.
         */
        if (s->available[n]) {
            s->levels[n] = level;
            if (!s->errors) {
                qemu_set_irq(s->decoder_in[n], level);
                s->delivered++;
            }
        }
    }
}

/* Conservative, read-only program proof. Dynamic EXEC is not qualified.
 * GPIOBASE and IN/JMP mappings follow the existing RP-local PIO engine.
 * No PIO engine or scheduling changes are made here.
 */
static bool pio_unobserved(RP2350Panel *s)
{
    for (unsigned block = 0; block < 3; block++) {
        RP2350PIO *p = &s->pio->pio[block];
        for (unsigned i = 0; i < 4; i++) {
            RP2350PIOSM *sm = &p->sm[i];
            unsigned in_base = (sm->pinctrl >> 15) & 31;
            unsigned in_count = (sm->shiftctrl & 31) ?: 32;
            unsigned jmp_pin = (sm->execctrl >> 24) & 31;

            if (sm->forced_active || sm->exec_active || sm->exec_pending) {
                return false;
            }
            if (!(p->ctrl & (1u << i))) {
                continue;
            }
            for (unsigned pc = 0; pc < 33; pc++) {
                unsigned ins = pc == 32 ? sm->instruction : p->instr[pc];
                unsigned op = ins >> 13, arg = (ins >> 5) & 7;
                unsigned index = ins & 31;
                uint32_t inputs = 0;

                if ((op == 3 && arg == 7) || (op == 5 && arg == 4)) {
                    return false;
                }
                if (op == 0 && arg == 6) {
                    inputs = 1u << jmp_pin;
                } else if (op == 1) {
                    switch (arg & 3) {
                    case 0: inputs = 1u << index; break;
                    case 1:
                        if (index < in_count) {
                            inputs = 1u << ((in_base + index) & 31);
                        }
                        break;
                    case 3:
                        if (index < 4) {
                            inputs = 1u << ((jmp_pin + index) & 31);
                        }
                        break;
                    }
                } else if ((op == 2 && arg == 0) ||
                           (op == 5 && (ins & 7) == 0)) {
                    unsigned count = op == 2 ? MIN(index ?: 32, in_count) :
                                               in_count;
                    for (unsigned bit = 0; bit < count; bit++) {
                        inputs |= 1u << ((in_base + bit) & 31);
                    }
                }
                if (((uint64_t)inputs << p->gpiobase) &
                    ((UINT64_C(1) << 18) | (UINT64_C(1) << 19))) {
                    return false;
                }
            }
        }
    }
    return true;
}

static bool qualify_route(RP2350Panel *s)
{
    s->route_checks++;
    if (!rp2350_io_panel_route(s->io) || !pio_unobserved(s)) {
        return false;
    }
    for (unsigned n = 0; n < 6; n++) {
        if (qdev_get_gpio_out_connector(s->spi, "serial", n) !=
                qdev_get_gpio_in_named(s->io, "from-spi", n)) {
            return false;
        }
        if (n >= 4 && (s->previous[n] ||
            qdev_get_gpio_out_connector(s->io, "digital-state", pins[n]) !=
                qdev_get_gpio_in_named(s->pads, "from-io-state", pins[n]) ||
            qdev_get_gpio_out_connector(s->io, "oe-to-pad", pins[n]) !=
                qdev_get_gpio_in_named(s->pads, "oe-from-io", pins[n]) ||
            qdev_get_gpio_out_connector(s->io, "out-to-pad", pins[n]) ||
            qdev_get_gpio_out_connector(s->pads, "digital-state", pins[n]) !=
                s->inputs[n] ||
            qdev_get_gpio_out_connector(s->pads, "drive-enable", pins[n]) ||
            qdev_get_gpio_out_connector(s->pads, "pull", pins[n]) ||
            qdev_get_gpio_out_connector(s->pads, "pull", 48 + pins[n]))) {
            return false;
        }
    }
    return true;
}

static bool byte_admit(void *opaque)
{
    RP2350Panel *s = opaque;
    BusChild *child = QTAILQ_FIRST(&BUS(rp2350_spi_byte_bus(s->spi))->children);
    uint64_t epoch = rp2350_spi_route_epoch(s->spi);

    drain(s);
    /* Live serial/parser state is not configuration and is never cached. */
    if (!child || child->child != s->panel || QTAILQ_NEXT(child, sibling) ||
        s->edge_level || s->errors || !s->reset_seen || !s->cs_seen ||
        !st7789t3_byte_ready(ST7789T3(s->panel))) {
        return false;
    }
    for (unsigned n = 0; n < 6; n++) {
        if (!s->available[n] ||
            (n >= 4 && (rp2350_pad_snapshot(s->pads, pins[n]).state & 8))) {
            return false;
        }
    }
    if (!s->route_valid || s->route_epoch != epoch) {
        /* A rejection can clear through autonomous PIO execution. */
        s->route_valid = qualify_route(s);
        s->route_epoch = epoch;
    }
    return s->route_valid;
}

/* Recover a prefix when an observer/control arrives before byte completion.
 * The decoder receives only elapsed half-edges, then ordinary GPIO delivery
 * resumes from this exact clock/data state, without replay to new observers.
 */
static void byte_partial(void *opaque, uint8_t word, unsigned edges)
{
    RP2350Panel *s = opaque;

    drain(s);
    for (unsigned edge = 0; edge < edges; edge++) {
        if (!(edge & 1)) {
            s->levels[4] = (word >> (7 - edge / 2)) & 1;
            qemu_set_irq(s->decoder_in[4],
                         s->levels[4]);
        }
        s->levels[5] = edge & 1;
        qemu_set_irq(s->decoder_in[5], s->levels[5]);
        s->edges += edge & 1;
    }
}

static char *receipt(Object *obj, Error **errp)
{
    RP2350Panel *s = RP2350_PANEL(obj);
    rp2350_spi_observe(s->spi);
    drain(s);
    return g_strdup_printf("errors=%" PRIu64 " callbacks=%" PRIu64
        " delivered=%" PRIu64 " edges=%" PRIu64 " high_water=%" PRIu64
        " reset_seen=%u control=%x backlight=%u fast_bytes=%" PRIu64
        " route_checks=%" PRIu64,
        s->errors, s->callbacks, s->delivered, s->edges, s->high_water,
        s->reset_seen, st7789t3_control_state(ST7789T3(s->panel)),
        s->available[3] && s->levels[3],
        st7789t3_byte_transfers(ST7789T3(s->panel)), s->route_checks);
}

static char *frame(Object *obj, Error **errp)
{
    RP2350Panel *s = RP2350_PANEL(obj);
    static const char hex[] = "0123456789abcdef";
    char *result, *p;

    rp2350_spi_observe(s->spi);
    drain(s);
    if (s->errors || !s->reset_seen) {
        error_setg(errp, "Panel observation incomplete or invalid");
        return NULL;
    }
    result = p = g_malloc(ST7789T3_WIDTH * ST7789T3_HEIGHT * 4 + 1);
    for (unsigned y = 0; y < ST7789T3_HEIGHT; y++) {
        for (unsigned x = 0; x < ST7789T3_WIDTH; x++) {
            uint16_t pixel = st7789t3_pixel(ST7789T3(s->panel), x, y, false);
            for (int shift = 12; shift >= 0; shift -= 4) {
                *p++ = hex[(pixel >> shift) & 15];
            }
        }
    }
    *p = 0;
    return result;
}

static void realize(DeviceState *dev, Error **errp)
{
    RP2350Panel *s = RP2350_PANEL(dev);

    if (!s->pads || !object_dynamic_cast(OBJECT(s->pads), "rp2350-pads") ||
        OBJECT(s->pads) != object_resolve_path("/machine/pads0", NULL)) {
        error_setg(errp, "pads must link to native Bank0 rp2350-pads");
        return;
    }
    s->spi = DEVICE(object_resolve_path("/machine/spi0", NULL));
    s->io = DEVICE(object_resolve_path("/machine/io0", NULL));
    s->pio = RP2350_PIO_FABRIC(object_resolve_path("/machine/pio", NULL));
    if (!s->spi || !s->io || !s->pio) {
        error_setg(errp, "native SPI0, IO Bank0 and PIO required");
        return;
    }
    s->panel = qdev_new(TYPE_ST7789T3);
    object_property_add_child(OBJECT(s), "decoder", OBJECT(s->panel));
    ssi_realize_and_unref(s->panel, rp2350_spi_byte_bus(s->spi), &error_abort);
    for (unsigned i = 0; i < ARRAY_SIZE(s->decoder_in); i++) {
        s->decoder_in[i] = qdev_get_gpio_in_named(s->panel, signals[i], 0);
    }
    s->bh = qemu_bh_new(drain, s);
    s->inputs = qemu_allocate_irqs(observe, s, ARRAY_SIZE(pins));
    for (unsigned i = 0; i < ARRAY_SIZE(pins); i++) {
        s->previous[i] = qdev_intercept_gpio_out(s->pads, s->inputs[i],
                                               "digital-state", pins[i]);
        RP2350PinSnapshot initial = rp2350_pad_snapshot(s->pads, pins[i]);
        enqueue(s, i, initial);
    }
    drain(s);
    rp2350_spi_byte_endpoint(s->spi, s, byte_admit, byte_partial);
}

static void unrealize(DeviceState *dev)
{
    RP2350Panel *s = RP2350_PANEL(dev);
    rp2350_spi_byte_endpoint(s->spi, NULL, NULL, NULL);
    qemu_bh_delete(s->bh);
    for (unsigned i = 0; i < ARRAY_SIZE(pins); i++) {
        qdev_connect_gpio_out_named(s->pads, "digital-state", pins[i], s->previous[i]);
    }
    qemu_free_irqs(s->inputs, ARRAY_SIZE(pins));
    qdev_unrealize(s->panel);
}

static const VMStateDescription vmstate = {
    .name = TYPE_RP2350_PANEL, .unmigratable = true,
};
static const Property properties[] = {
    DEFINE_PROP_LINK("pads", RP2350Panel, pads, TYPE_DEVICE, DeviceState *),
    DEFINE_PROP_BOOL("edge-level", RP2350Panel, edge_level, false),
};
static void class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    dc->realize = realize;
    dc->unrealize = unrealize;
    dc->hotpluggable = false;
    dc->vmsd = &vmstate;
    device_class_set_props(dc, properties);
}

static void instance_init(Object *obj)
{
    object_property_add_uint64_ptr(obj, "callback-count",
        &RP2350_PANEL(obj)->callbacks, OBJ_PROP_FLAG_READ);
    object_property_add_str(obj, "gram-rgb565be", frame, NULL);
    object_property_add_str(obj, "receipt", receipt, NULL);
    object_property_add_uint64_ptr(obj, "errors",
        &RP2350_PANEL(obj)->errors, OBJ_PROP_FLAG_READ);
}

static const TypeInfo type = {
    .name = TYPE_RP2350_PANEL, .parent = TYPE_DEVICE,
    .instance_size = sizeof(RP2350Panel), .instance_init = instance_init,
    .class_init = class_init,
};
static void register_types(void)
{
    type_register_static(&type);
}
type_init(register_types)
