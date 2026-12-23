/*
 * Waveshare RP2350-Touch-LCD-2 and -3.5 ideal digital I2C peer buses.
 * 2-inch: touch bus (CST816D, QMI8658C) on GPIO12/13, camera SCCB on 22/23.
 * 3.5-inch (board35): one bus on GPIO34/35 with FT6336U, OV5640 SCCB,
 * QMI8658C and ES8311. The PCF85063 is absent (NACK), and so is the AXP2101
 * unless -device adds it (see hw/i2c/axp2101.c): answering at its address
 * changes the interrupts existing firmware runs see at boot.
 * Separate reset subtree: resetting the controller must not reset its peers.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "hw/core/sysbus.h"
#include "hw/i2c/bitbang_i2c.h"
#include "hw/i2c/cst816d.h"
#include "hw/i2c/ft6336u.h"
#include "hw/misc/rp2350-pads.h"
#include "qapi/error.h"

#define TYPE_RP2350_I2C_PEERS "rp2350-i2c-peers"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350I2CPeers, RP2350_I2C_PEERS)

struct RP2350I2CPeers {
    SysBusDevice parent;
    DeviceState *pads, *touch, *sensor;
    I2CBus *bus;
    bitbang_i2c_interface peer;
    bool resolving, dirty, ready;
    bool camera, board35;
    bool xclk_config, refreshing_xclk;
};

static unsigned peers_sda(RP2350I2CPeers *s)
{
    return s->board35 ? 34 : s->camera ? 22 : 12;
}

/* GPIO of pad-change input 2: touch reset (active low) or camera PWDN. */
static unsigned peers_control(RP2350I2CPeers *s)
{
    return s->board35 ? 24 : s->camera ? 21 : 20;
}

/*
 * Board pull-ups and ideal low-dominant resolution, not electrical physics.
 * The peer consumes the master's effective pad intentions, not its own SDA
 * feedback. Data settles before the sampling clock. Downstream pad callbacks
 * may synchronously change drive; drain them without recursive advancement.
 */
static void peers_resolve(RP2350I2CPeers *s)
{
    s->dirty = true;
    if (!s->ready || s->resolving) {
        return;
    }
    s->resolving = true;
    for (unsigned pass = 0; s->dirty; pass++) {
        unsigned first = peers_sda(s);
        uint32_t sda = rp2350_pad_snapshot(s->pads, first).state;
        uint32_t scl = rp2350_pad_snapshot(s->pads, first + 1).state;
        bool data = !(sda & 2) || (sda & 1);
        bool clock = !(scl & 2) || (scl & 1);
        bool resolved;

        if (pass == 32) {
            error_report("rp2350-i2c: native pad feedback did not settle");
            exit(EXIT_FAILURE);
        }
        s->dirty = false;
        bitbang_i2c_set(&s->peer, BITBANG_I2C_SDA, data);
        bitbang_i2c_set(&s->peer, BITBANG_I2C_SCL, clock);
        resolved = data && s->peer.device_out;
        /* ACK release follows falling SCL, not a STOP while SCL is high. */
        if (!clock && (!(scl & 8) || (scl & 4))) {
            qemu_set_irq(qdev_get_gpio_in_named(s->pads, "input-fixture",
                                                first + 1), 0);
        }
        if (!(sda & 8) || !!(sda & 4) != resolved) {
            qemu_set_irq(qdev_get_gpio_in_named(s->pads, "input-fixture",
                                                first), resolved);
        }
        /* Rising SCL samples the already settled data. */
        if (clock && (!(scl & 8) || !(scl & 4))) {
            qemu_set_irq(qdev_get_gpio_in_named(s->pads, "input-fixture",
                                                first + 1), 1);
        }
    }
    s->resolving = false;
}

static void peers_xclk(RP2350I2CPeers *s)
{
    uint32_t pin;
    bool valid;

    if (!s->ready || !s->sensor || s->refreshing_xclk) {
        return;
    }
    /* Pad queries can synchronously refresh PWM and publish another update. */
    s->refreshing_xclk = true;
    pin = rp2350_pad_snapshot(s->pads, 11).state;
    /* Control-only: selected PWM, effective drive, no ISO/OD or forced level.
     * Neither the sampled level nor this predicate establishes 25MHz/PLL. */
    valid = s->xclk_config && ((pin >> 16) & 31) == 4 &&
            (pin & 2) && !(pin & (64 | 128)) && ((pin >> 21) & 3) < 2;
    qemu_set_irq(qdev_get_gpio_in_named(s->sensor, "xclk-valid", 0), valid);
    s->refreshing_xclk = false;
}

static void peers_xclk_config(void *opaque, int n, int level)
{
    RP2350I2CPeers *s = opaque;

    s->xclk_config = !!level;
    peers_xclk(s);
}

static void peers_pad_changed(void *opaque, int n, int level)
{
    RP2350I2CPeers *s = opaque;

    if (n == 3) {
        peers_xclk(s);
    } else if (n == 4 || (n == 2 && s->camera)) {
        uint32_t pin = rp2350_pad_snapshot(s->pads, n == 4 ? 36 : 21).state;

        /* Ideal board pull-low when PWDN is undriven. No RESETB GPIO. */
        qemu_set_irq(qdev_get_gpio_in_named(s->sensor, "pwdn", 0),
                      (pin & 2) && (pin & 1));
    } else if (n == 2) {
        uint32_t pin = rp2350_pad_snapshot(s->pads, peers_control(s)).state;

        /* Board pull-up: only effective drive-low asserts reset. */
        qemu_set_irq(qdev_get_gpio_in_named(s->touch, "reset", 0),
                      !(pin & 2) || (pin & 1));
    } else {
        peers_resolve(s);
    }
}

static void peers_reset(DeviceState *dev)
{
    RP2350I2CPeers *s = RP2350_I2C_PEERS(dev);

    i2c_end_transfer(s->bus);
    memset(&s->peer, 0, sizeof(s->peer));
    bitbang_i2c_init(&s->peer, s->bus);
    s->peer.current_addr = -1;
    peers_resolve(s);
    peers_pad_changed(s, 2, 0);
    if (s->board35) {
        peers_pad_changed(s, 4, 0);
    }
    peers_xclk(s);
}

static void peers_realize(DeviceState *dev, Error **errp)
{
    RP2350I2CPeers *s = RP2350_I2C_PEERS(dev);

    if (!s->pads) {
        error_setg(errp, "rp2350-i2c-peers requires Bank0 pads");
        return;
    }
    if (s->camera && s->board35) {
        error_setg(errp, "rp2350-i2c-peers: camera and board35 are exclusive");
        return;
    }
    if (!s->camera) {
        I2CSlave *touch = i2c_slave_new(s->board35 ? TYPE_FT6336U : TYPE_CST816D,
                                        s->board35 ? 0x38 : 0x15);

        s->touch = DEVICE(touch);
        object_property_add_child(OBJECT(s), "touch", OBJECT(touch));
        /* INT: GPIO25 on the 3.5-inch board, GPIO29 on the 2-inch board. */
        qdev_connect_gpio_out(s->touch, 0,
            qdev_get_gpio_in_named(s->pads, "input-fixture",
                                   s->board35 ? 25 : 29));
        i2c_slave_realize_and_unref(touch, s->bus, &error_fatal);
        i2c_slave_create_simple(s->bus, "qmi8658c", 0x6b);
    }
    if (s->camera || s->board35) {
        I2CSlave *sensor = i2c_slave_new("rp2350-ov5640", 0x3c);

        s->sensor = DEVICE(sensor);
        object_property_add_child(OBJECT(s), "sensor", OBJECT(sensor));
        i2c_slave_realize_and_unref(sensor, s->bus, &error_fatal);
    }
    if (s->board35) {
        i2c_slave_create_simple(s->bus, "es8311", 0x18);
    }
    for (unsigned n = 0; n < 3; n++) {
        qdev_connect_gpio_out_named(s->pads, "drive-enable",
            n == 2 ? peers_control(s) : peers_sda(s) + n,
            qdev_get_gpio_in_named(dev, "pad-change", n));
    }
    if (s->sensor) {
        qdev_connect_gpio_out_named(s->pads, "drive-enable", 11,
            qdev_get_gpio_in_named(dev, "pad-change", 3));
    }
    if (s->board35) {
        qdev_connect_gpio_out_named(s->pads, "drive-enable", 36,
            qdev_get_gpio_in_named(dev, "pad-change", 4));
    }
    s->ready = true;
    peers_reset(dev);
}

static void peers_init(Object *obj)
{
    RP2350I2CPeers *s = RP2350_I2C_PEERS(obj);

    s->bus = i2c_init_bus(DEVICE(obj), "i2c");
    qdev_init_gpio_in_named(DEVICE(obj), peers_pad_changed, "pad-change", 5);
    qdev_init_gpio_in_named(DEVICE(obj), peers_xclk_config, "xclk-config-valid", 1);
}

static const Property peers_props[] = {
    DEFINE_PROP_BOOL("camera", RP2350I2CPeers, camera, false),
    DEFINE_PROP_BOOL("board35", RP2350I2CPeers, board35, false),
    DEFINE_PROP_LINK("pads", RP2350I2CPeers, pads,
                     "rp2350-pads", DeviceState *),
};

static void peers_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->user_creatable = false;
    dc->realize = peers_realize;
    device_class_set_legacy_reset(dc, peers_reset);
    device_class_set_props(dc, peers_props);
}

static const TypeInfo peers_info = {
    .name = TYPE_RP2350_I2C_PEERS,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350I2CPeers),
    .instance_init = peers_init,
    .class_init = peers_class_init,
};

static void peers_register_types(void)
{
    type_register_static(&peers_info);
}
type_init(peers_register_types)
