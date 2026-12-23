/*
 * Passive Bank0 panel receiver for a four-wire serial panel:
 * Waveshare RP2350-Touch-LCD-3.5 (ST7796S, 320x480). SCK GPIO18 and MOSI
 * GPIO19 must both be SPI0 (FUNCSEL 1) or both PIO0 (FUNCSEL 6) when a
 * selected edge samples; firmware may switch between the two. DC GPIO20, CS
 * GPIO21 and RESX GPIO23 must be SIO outputs. The backlight, GPIO22, may be
 * an SIO or a PIO output (FUNCSEL 5, or 6 to 8 for PIO0 to PIO2). Each
 * committed pad level is forwarded synchronously to the shared ST7789T3-family
 * decoder; there is no SPI byte fast path and no pixel or pin injection
 * interface. Panel timing, gamma and the vendor command set are not modelled.
 *
 * Observation is the glass view: this panel scans GRAM columns in reverse
 * ("mirror-x", default on), which is why Waveshare's demo sets
 * MADCTL MX. A frame read therefore uses the coordinates the FT6336U reports.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/display/st7789t3.h"
#include "hw/misc/rp2350-io.h"
#include "hw/misc/rp2350-pads.h"
#include "hw/misc/rp2350-pio.h"
#include "hw/core/clock.h"
#include "qapi/visitor.h"
#include "hw/ssi/ssi.h"
#include "migration/vmstate.h"
#include "qemu/module.h"
#include "qemu/timer.h"

#define TYPE_RP2350_PIO_PANEL "rp2350-pio-panel-receiver"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350PIOPanel, RP2350_PIO_PANEL)

enum { CS, DC, RESX, BACKLIGHT, SDA, SCL, SIGNALS };
static const unsigned pins[SIGNALS] = { 21, 20, 23, 22, 19, 18 };
static const char *const signals[SIGNALS] = {
    "cs", "dc", "resx", "backlight", "sda", "scl"
};

struct RP2350PIOPanel {
    DeviceState parent;
    DeviceState *pads, *panel, *io;
    RP2350PIOFabric *pio;
    SSIBus *bus;
    qemu_irq *inputs, previous[SIGNALS];
    qemu_irq decoder_in[SIGNALS]; /* Cached: named lookup is per edge. */
    uint32_t columns, rows;
    bool mirror_x;
    uint64_t errors, callbacks, delivered, edges;
    bool levels[SIGNALS], available[SIGNALS], reset_seen;
    unsigned functions[SIGNALS];
    /*
     * Backlight observation, cumulative since the device was created, so any
     * window is the difference of two receipts: effective-level changes,
     * virtual time driven high, and virtual time driven at all. Steady on is
     * no edges and high == driven; off is high == 0; pulsing is edges and a
     * high/driven ratio between. PIO edges inside a quick-mode burst keep the
     * burst's time resolution.
     */
    uint64_t backlight_edges, backlight_high_ns, backlight_driven_ns;
    int64_t backlight_since;
};

static bool backlight_level(RP2350PIOPanel *s)
{
    return s->available[BACKLIGHT] && s->levels[BACKLIGHT];
}

/* Charge the time since the last change to the state it was spent in. */
static void backlight_account(RP2350PIOPanel *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (s->available[BACKLIGHT]) {
        s->backlight_driven_ns += now - s->backlight_since;
        if (s->levels[BACKLIGHT]) {
            s->backlight_high_ns += now - s->backlight_since;
        }
    }
    s->backlight_since = now;
}

/* One level change on an available-or-not signal, after availability. */
static void deliver_level(RP2350PIOPanel *s, unsigned n, bool level)
{
    bool rising = n == SCL && level && !s->levels[SCL];

    if (n == RESX && s->available[RESX] && !level) {
        s->reset_seen = true;
    }
    if (rising && s->reset_seen && s->available[CS] && !s->levels[CS] &&
        s->levels[RESX]) {
        /* A selected sampling edge needs driven SCK, DC and MOSI. */
        if (!s->available[SCL] || !s->available[DC] || !s->available[SDA] ||
            !s->available[RESX] || s->functions[SCL] != s->functions[SDA]) {
            s->errors |= 8;
        }
        s->edges++;
    }
    if (s->available[n]) {
        s->levels[n] = level;
        if (!s->errors) {
            qemu_set_irq(s->decoder_in[n], level);
            s->delivered++;
        }
    }
}

static void deliver(RP2350PIOPanel *s, unsigned n, RP2350PinSnapshot snapshot)
{
    unsigned function = (snapshot.state >> 16) & 31;
    bool driven = (snapshot.state & 2) && !(snapshot.state & 64);
    bool backlight_was = false;

    if (n == BACKLIGHT) {
        backlight_account(s);
        backlight_was = backlight_level(s);
    }
    /*
     * SPI0 (FUNCSEL 1) or PIO0 (6) for the serial pair; SIO is FUNCSEL 5, and
     * the backlight may also come from any PIO block (6 to 8).
     */
    s->available[n] = driven && (n >= SDA ? function == 1 || function == 6 :
                                 n == BACKLIGHT ? function == 5 ||
                                                  (function >= 6 && function <= 8) :
                                 function == 5);
    s->functions[n] = function;
    deliver_level(s, n, snapshot.state & 1);
    if (n == BACKLIGHT && backlight_level(s) != backlight_was) {
        s->backlight_edges++;
        if (backlight_was && !s->available[BACKLIGHT] && !s->errors) {
            /* Undriven or reassigned while high: deliver_level() skipped the
             * line, so the decoder must be told off, as the receipt is. */
            qemu_set_irq(s->decoder_in[BACKLIGHT], 0);
        }
    }
}

/*
 * Fast profile: the PIO serial fast-forward hands SCK/MOSI changes straight
 * here. It may only do so while nothing but this receiver can observe the
 * two pins: both driven by PIO0 with no IO override, interrupt or edge
 * demand, and no other observer intercepting their pad state.
 */
static bool serial_qualify(void *opaque)
{
    RP2350PIOPanel *s = opaque;

    return !s->errors && s->reset_seen &&
           s->available[SCL] && s->available[SDA] &&
           s->functions[SCL] == 6 && s->functions[SDA] == 6 &&
           !s->previous[SCL] && !s->previous[SDA] &&
           rp2350_io_pio_panel_route(s->io);
}

static void serial_pin(void *opaque, unsigned gpio, bool level)
{
    RP2350PIOPanel *s = opaque;

    deliver_level(s, gpio == pins[SCL] ? SCL : SDA, level);
}

static const RP2350PIOSerialSink serial_sink = {
    .qualify = serial_qualify,
    .pin = serial_pin,
};

static void observe(void *opaque, int n, int value)
{
    RP2350PIOPanel *s = opaque;
    RP2350PinSnapshot snapshot = rp2350_pad_snapshot(s->pads, pins[n]);

    s->callbacks++;
    if (snapshot.state != (uint32_t)value) {
        s->errors |= 1;
    }
    deliver(s, n, snapshot);
    qemu_set_irq(s->previous[n], value);
}

static char *receipt(Object *obj, Error **errp)
{
    RP2350PIOPanel *s = RP2350_PIO_PANEL(obj);

    backlight_account(s);
    return g_strdup_printf("errors=%" PRIu64 " callbacks=%" PRIu64
        " delivered=%" PRIu64 " edges=%" PRIu64 " high_water=0"
        " reset_seen=%u control=%x backlight=%u fast_bytes=0 route_checks=0"
        " fast_bits=%" PRIu64 " backlight_edges=%" PRIu64
        " backlight_high_ns=%" PRIu64 " backlight_driven_ns=%" PRIu64,
        s->errors, s->callbacks, s->delivered, s->edges, s->reset_seen,
        st7789t3_control_state(ST7789T3(s->panel)),
        backlight_level(s), s->pio->serial_bits, s->backlight_edges,
        s->backlight_high_ns, s->backlight_driven_ns);
}

static char *frame(Object *obj, Error **errp)
{
    RP2350PIOPanel *s = RP2350_PIO_PANEL(obj);
    static const char hex[] = "0123456789abcdef";
    char *result, *p;

    if (s->errors || !s->reset_seen) {
        error_setg(errp, "Panel observation incomplete or invalid");
        return NULL;
    }
    result = p = g_malloc(s->columns * s->rows * 4 + 1);
    for (unsigned y = 0; y < s->rows; y++) {
        for (unsigned x = 0; x < s->columns; x++) {
            unsigned gx = s->mirror_x ? s->columns - 1 - x : x;
            uint16_t pixel = st7789t3_pixel(ST7789T3(s->panel), gx, y, false);
            for (int shift = 12; shift >= 0; shift -= 4) {
                *p++ = hex[(pixel >> shift) & 15];
            }
        }
    }
    *p = 0;
    return result;
}

/*
 * Host observation: the configured PIO0 SM1 clock, clk_sys * 256 / CLKDIV
 * (integer 0 means 65536). The serial bit rate follows from the guest's
 * program, so the runner, not this device, turns it into SCK. Reads the
 * guest's settings only; virtual edge timing is not measured.
 */
static void get_sm1_hz(Object *obj, Visitor *v, const char *name,
                       void *opaque, Error **errp)
{
    RP2350PIOPanel *s = RP2350_PIO_PANEL(obj);
    uint32_t clkdiv = s->pio->pio[0].sm[1].clkdiv;
    uint64_t integer = clkdiv >> 16 ?: 65536;
    uint64_t divisor = integer * 256 + extract32(clkdiv, 8, 8);
    uint64_t hz = (uint64_t)clock_get_hz(s->pio->clk_sys) * 256 / divisor;

    visit_type_uint64(v, name, &hz, errp);
}

static void realize(DeviceState *dev, Error **errp)
{
    RP2350PIOPanel *s = RP2350_PIO_PANEL(dev);

    if (!s->pads || !object_dynamic_cast(OBJECT(s->pads), "rp2350-pads") ||
        OBJECT(s->pads) != object_resolve_path("/machine/pads0", NULL)) {
        error_setg(errp, "pads must link to native Bank0 rp2350-pads");
        return;
    }
    s->pio = RP2350_PIO_FABRIC(object_resolve_path("/machine/pio", NULL));
    s->io = DEVICE(object_resolve_path("/machine/io0", NULL));
    if (!s->pio || !s->io) {
        error_setg(errp, "native PIO and IO Bank0 required");
        return;
    }
    s->bus = ssi_create_bus(dev, "decoder-bus");
    s->panel = qdev_new(TYPE_ST7789T3);
    qdev_prop_set_uint32(s->panel, "columns", s->columns);
    qdev_prop_set_uint32(s->panel, "rows", s->rows);
    object_property_add_child(OBJECT(s), "decoder", OBJECT(s->panel));
    if (!ssi_realize_and_unref(s->panel, s->bus, errp)) {
        return;
    }
    for (unsigned i = 0; i < SIGNALS; i++) {
        s->decoder_in[i] = qdev_get_gpio_in_named(s->panel, signals[i], 0);
    }
    s->inputs = qemu_allocate_irqs(observe, s, SIGNALS);
    for (unsigned i = 0; i < SIGNALS; i++) {
        s->previous[i] = qdev_intercept_gpio_out(s->pads, s->inputs[i],
                                                 "digital-state", pins[i]);
        deliver(s, i, rp2350_pad_snapshot(s->pads, pins[i]));
    }
    rp2350_pio_set_serial_sink(s->pio, pins[SCL], pins[SDA], &serial_sink, s);
}

static const VMStateDescription vmstate = {
    .name = TYPE_RP2350_PIO_PANEL, .unmigratable = true,
};
static const Property properties[] = {
    DEFINE_PROP_LINK("pads", RP2350PIOPanel, pads, TYPE_DEVICE, DeviceState *),
    DEFINE_PROP_UINT32("columns", RP2350PIOPanel, columns, 320),
    DEFINE_PROP_UINT32("rows", RP2350PIOPanel, rows, 480),
    DEFINE_PROP_BOOL("mirror-x", RP2350PIOPanel, mirror_x, true),
};
static void class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    dc->realize = realize;
    dc->hotpluggable = false;
    dc->vmsd = &vmstate;
    device_class_set_props(dc, properties);
}

static void instance_init(Object *obj)
{
    object_property_add_uint64_ptr(obj, "callback-count",
        &RP2350_PIO_PANEL(obj)->callbacks, OBJ_PROP_FLAG_READ);
    object_property_add_str(obj, "gram-rgb565be", frame, NULL);
    object_property_add_str(obj, "receipt", receipt, NULL);
    object_property_add(obj, "pio0-sm1-clock-hz", "uint64", get_sm1_hz,
                        NULL, NULL, NULL);
    object_property_add_uint64_ptr(obj, "errors",
        &RP2350_PIO_PANEL(obj)->errors, OBJ_PROP_FLAG_READ);
}

static const TypeInfo type = {
    .name = TYPE_RP2350_PIO_PANEL, .parent = TYPE_DEVICE,
    .instance_size = sizeof(RP2350PIOPanel), .instance_init = instance_init,
    .class_init = class_init,
};
static void register_types(void)
{
    type_register_static(&type);
}
type_init(register_types)
