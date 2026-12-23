/*
 * RP2350 QMI address translation and reset-format uncached serial reads.
 * Contract: release 8 sections 4.4 and 12.14; pinned SDK qmi.h.
 * No cache or writable external memory; optional lane-aware direct transport.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/sysbus.h"
#include "hw/core/resettable.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/irq.h"
#include "hw/misc/rp2350-clock-phase.h"
#include "hw/misc/rp2350-xip-image.h"
#include "hw/ssi/ssi.h"

#define TYPE_RP2350_QMI "rp2350-qmi"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350QMI, RP2350_QMI)

struct RP2350QMI {
    SysBusDevice parent;
    MemoryRegion mmio, xip;
    SSIBus *spi[2];
    uint32_t atrans[8];
    qemu_irq out[6], oe[6], image_changed;
    Clock *clk;
    QEMUTimer *timer;
    uint32_t csr, tx[4], current;
    uint16_t rx[4];
    unsigned ntx, nrx;
    bool active;
    uint32_t memory[2][3], next_address;
    QEMUTimer *cooldown;
    unsigned memory_cs;
    bool memory_selected;
    RP2350ClockPhase transfer_phase, cooldown_phase, select_limit;
};

unsigned rp2350_qmi_image(DeviceState *dev, unsigned pane, uint8_t *destination)
{
    RP2350QMI *s = RP2350_QMI(dev);
    unsigned cs = pane >> 2;
    DeviceState *flash = ssi_get_cs(s->spi[cs], 0);
    unsigned length = MIN(s->atrans[pane] >> 16, 1024) * 4096;

    if (!length || (s->csr & 0x0d) || s->active || s->ntx ||
        !clock_is_enabled(s->clk) || !flash ||
        BUS(s->spi[cs])->num_children != 1 ||
        !rp2350_flash_image(flash, (s->atrans[pane] & 0xfff) << 12,
                             destination, length)) {
        return 0;
    }
    return length;
}

static void qmi_image_changed(RP2350QMI *s)
{
    qemu_irq_pulse(s->image_changed);
}

static bool qmi_busy(RP2350QMI *s)
{
    return s->active || ((s->csr & 1) && s->ntx);
}

static void qmi_select(RP2350QMI *s)
{
    unsigned cs;

    for (cs = 0; cs < 2; cs++) {
        DeviceState *flash = ssi_get_cs(s->spi[cs], 0);
        bool select = (s->csr & (4 << cs)) ||
                      (qmi_busy(s) && (s->csr & (0x40 << cs))) ||
                      (s->memory_selected && s->memory_cs == cs);

        if (flash) {
            qemu_set_irq(qdev_get_gpio_in_named(flash, SSI_GPIO_CS, 0), !select);
        }
        if (!cs) {
            qemu_set_irq(s->out[1], !select);
        }
    }
}

static void qmi_memory_end(void *opaque)
{
    RP2350QMI *s = opaque;

    timer_del(s->cooldown);
    s->cooldown_phase.remaining = s->select_limit.remaining = 0;
    s->memory_selected = false;
    qmi_select(s);
}

static bool qmi_cycles_supported(RP2350QMI *s)
{
    bool present = false;

    for (unsigned cs = 0; cs < 2; cs++) {
        DeviceState *flash = ssi_get_cs(s->spi[cs], 0);

        if (flash) {
            if (BUS(s->spi[cs])->num_children != 1 ||
                !SSI_PERIPHERAL(flash)->spc->transfer_cycle) {
                return false;
            }
            present = true;
        }
    }
    return present;
}

static void qmi_kick(RP2350QMI *s)
{
    unsigned divisor = (s->csr >> 22) & 255;
    unsigned bits;

    if (s->active || !(s->csr & 1) || !s->ntx || s->nrx == 4 ||
        !clock_is_enabled(s->clk)) {
        qmi_select(s);
        return;
    }
    s->current = s->tx[0];
    memmove(s->tx, s->tx + 1, --s->ntx * sizeof(s->tx[0]));
    s->active = true;
    bits = s->current & 0x40000 ? 16 : 8;
    bits >>= (s->current >> 16) & 3; /* One/two/four bits per SCK. */
    /* Functional frame scheduler, including a half-SCK deselect guard. */
    rp2350_phase_start(&s->transfer_phase,
                      ((bits * 2 + 1) * (divisor ? divisor : 256) + 1) / 2);
    rp2350_phase_schedule(&s->transfer_phase, s->timer, s->clk);
    qmi_select(s);
}

static uint8_t qmi_bits(RP2350QMI *s, unsigned cs, uint8_t data, unsigned bits,
                       unsigned width, bool drive, bool final)
{
    DeviceState *flash = cs < 2 ? ssi_get_cs(s->spi[cs], 0) : NULL;
    bool cycles = flash && SSI_PERIPHERAL(flash)->spc->transfer_cycle;
    unsigned mask = (1 << width) - 1;
    unsigned oe = width == 1 ? 1 : drive ? mask : 0;
    uint8_t received = 0;
    unsigned bit, pin;

    /* Untimed digital output sequence, not a clock/pad/electrical model. */
    for (pin = 0; pin < 4; pin++) {
        qemu_set_irq(s->oe[2 + pin], (oe >> pin) & 1);
    }
    for (bit = bits; bit; bit -= width) {
        unsigned levels = (data >> (bit - width)) & mask;

        for (pin = 0; pin < 4; pin++) {
            qemu_set_irq(s->out[2 + pin], (levels >> pin) & 1);
        }
        /* Unchained reads suppress the final SCK pulse (section12.14.2). */
        if (!final || bit != width) {
            qemu_set_irq(s->out[0], 1);
            qemu_set_irq(s->out[0], 0);
        }
        if (cycles) {
            uint8_t device_oe;
            uint8_t sample = ssi_transfer_cycle(s->spi[cs], levels, oe,
                                                &device_oe);

            received = (received << width) |
                       (width == 1 ? (sample >> 1) & 1 : sample & mask);
        }
    }
    if (!cycles && cs < 2) {
        assert(width == 1 && bits == 8); /* No legacy lane conversion. */
        return ssi_transfer(s->spi[cs], data);
    }
    return received;
}

static void qmi_complete(void *opaque)
{
    RP2350QMI *s = opaque;
    unsigned selected = (s->csr >> 2) & 3;
    unsigned bytes = s->current & 0x40000 ? 2 : 1;
    unsigned width = 1 << ((s->current >> 16) & 3);
    uint16_t received = 0;
    unsigned i;

    s->transfer_phase.remaining = 0;
    selected |= (s->csr >> 6) & 3;
    for (i = 0; i < bytes; i++) {
        received |= (uint16_t)qmi_bits(s,
                     selected == 1 ? 0 : selected == 2 ? 1 : 2,
                     s->current >> (8 * i), 8, width,
                     s->current & 0x80000, false) << (8 * i);
    }
    if (!(s->current & 0x100000)) {
        s->rx[s->nrx++] = received;
    }
    s->active = false;
    qmi_kick(s);
    qmi_image_changed(s);
}

static void qmi_clock(void *opaque, ClockEvent event)
{
    RP2350QMI *s = opaque;

    if (event == ClockPreUpdate) {
        rp2350_phase_sync(&s->select_limit, s->clk);
        rp2350_phase_sync(&s->cooldown_phase, s->clk);
        if (s->memory_selected && !s->cooldown_phase.remaining) {
            qmi_memory_end(s);
        }
        rp2350_phase_sync(&s->transfer_phase, s->clk);
        if (s->active && !s->transfer_phase.remaining) {
            timer_del(s->timer);
            qmi_complete(s);
        }
        timer_del(s->timer);
        timer_del(s->cooldown);
    } else {
        rp2350_phase_schedule(&s->transfer_phase, s->timer, s->clk);
        rp2350_phase_schedule(&s->cooldown_phase, s->cooldown, s->clk);
        /* Keep the untimed MAX_SELECT budget's epoch aligned as well. */
        s->select_limit.epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        qmi_kick(s);
        qmi_image_changed(s);
    }
}

static MemTxResult qmi_read(void *opaque, hwaddr offset, uint64_t *data,
                           unsigned size, MemTxAttrs attrs)
{
    RP2350QMI *s = opaque;
    unsigned reg = offset & 0xfff;

    if (reg == 0) {
        *data = s->csr | (qmi_busy(s) << 1) | ((s->ntx == 4) << 10) |
                ((!s->ntx) << 11) | (s->ntx << 12) |
                ((!s->nrx) << 16) | ((s->nrx == 4) << 17) | (s->nrx << 18);
        return MEMTX_OK;
    }
    if (offset == 8) {
        /* Empty-FIFO data is undefined; this fixture returns zero. */
        *data = s->nrx ? s->rx[0] : 0;
        if (s->nrx) {
            memmove(s->rx, s->rx + 1, --s->nrx * sizeof(s->rx[0]));
            qmi_kick(s);
        }
        return MEMTX_OK;
    }
    if (reg >= 0xc && reg <= 0x28 && (reg - 0xc) % 20 <= 8) {
        *data = s->memory[(reg - 0xc) / 20][((reg - 0xc) % 20) / 4];
        return MEMTX_OK;
    }
    if (reg < 0x34 || reg > 0x50) {
        return MEMTX_DECODE_ERROR;
    }
    *data = s->atrans[(reg - 0x34) / 4];
    return MEMTX_OK;
}

static MemTxResult qmi_write(void *opaque, hwaddr offset, uint64_t data,
                            unsigned size, MemTxAttrs attrs)
{
    RP2350QMI *s = opaque;
    unsigned reg = offset & 0xfff;
    uint32_t *value;
    uint32_t next;

    if (reg == 0) {
        data &= 0xffc000cd;
        next = offset < 0x1000 ? data : offset < 0x2000 ? s->csr ^ data :
               offset < 0x3000 ? s->csr | data : s->csr & ~data;
        /* RX sample delay, simultaneous selects and in-flight reconfiguration
         * need a richer transport/timing model. Reject before mutation. */
        if ((next & 0xc0000000) ||
            ((((next >> 2) | (next >> 6)) & 3) == 3) ||
            (s->active && next != s->csr)) {
            return MEMTX_DECODE_ERROR;
        }
        for (unsigned cs = 0; cs < 2; cs++) {
            if ((next & ((4 | 0x40) << cs)) &&
                (!ssi_get_cs(s->spi[cs], 0) ||
                 BUS(s->spi[cs])->num_children != 1)) {
                return MEMTX_DECODE_ERROR;
            }
        }
        qmi_memory_end(s);
        s->csr = next;
        qmi_kick(s);
        qmi_image_changed(s);
        return MEMTX_OK;
    }
    if (offset == 4) {
        if (s->ntx == 4) {
            return MEMTX_OK; /* Hardware ignores writes to a full TX FIFO. */
        }
        if (((data & 0x30000) == 0x30000) ||
            ((data & 0x30000) && !qmi_cycles_supported(s))) {
            return MEMTX_DECODE_ERROR; /* No reinterpretation on legacy SSI. */
        }
        s->tx[s->ntx++] = data & 0x1fffff;
        qmi_kick(s);
        qmi_image_changed(s);
        return MEMTX_OK;
    }

    if (reg >= 0xc && reg <= 0x28 && (reg - 0xc) % 20 <= 8) {
        static const uint32_t masks[] = {0xf3fff7ff, 0x1007d3ff, 0xffff};
        unsigned n = ((reg - 0xc) % 20) / 4;

        value = &s->memory[(reg - 0xc) / 20][n];
        data &= masks[n];
    } else if (reg >= 0x34 && reg <= 0x50) {
        value = &s->atrans[(reg - 0x34) / 4];
        data &= 0x07ff0fff;
    } else {
        return MEMTX_DECODE_ERROR;
    }
    switch (offset >> 12) {
    case 0:
        next = data;
        break;
    case 1:
        next = *value ^ data;
        break;
    case 2:
        next = *value | data;
        break;
    default:
        next = *value & ~data;
        break;
    }
    if (reg == 0x10 || reg == 0x24) {
        if ((next & 0x10000000) || !(next & 0x1000) ||
            ((next & 0xc000) != 0 && (next & 0xc000) != 0x8000)) {
            return MEMTX_DECODE_ERROR; /* SDR, explicit opcode, 0/8 suffix. */
        }
        for (unsigned shift = 0; shift <= 8; shift += 2) {
            if (((next >> shift) & 3) == 3) {
                return MEMTX_DECODE_ERROR;
            }
        }
        if (!qmi_cycles_supported(s) && (next & 0x103ff)) {
            return MEMTX_DECODE_ERROR; /* Preserve legacy byte-only contract. */
        }
    }
    if ((reg == 0x14 || reg == 0x28) && (next & 255) != 3) {
        unsigned command = next & 255;

        if (!qmi_cycles_supported(s) ||
            (command != 0x0b && command != 0x3b && command != 0x6b &&
             command != 0xbb && command != 0xeb)) {
            return MEMTX_DECODE_ERROR;
        }
    }
    qmi_memory_end(s);
    *value = next;
    qmi_image_changed(s);
    return MEMTX_OK;
}

static MemTxResult qmi_xip_read(void *opaque, hwaddr offset, uint64_t *data,
                               unsigned size, MemTxAttrs attrs)
{
    RP2350QMI *s = opaque;
    unsigned cs = (offset >> 24) & 1;
    unsigned window = offset >> 26;
    unsigned pane = (offset >> 22) & 7;
    uint32_t address = offset & 0xffffff;
    DeviceState *flash = ssi_get_cs(s->spi[cs], 0);
    uint32_t timing = s->memory[cs][0], format = s->memory[cs][1];
    unsigned dummy = (format >> 16) & 7;
    unsigned pagebreak = (timing >> 28) & 3;
    unsigned divisor = timing & 255;
    unsigned cool = timing >> 30;
    unsigned max_select = (timing >> 17) & 63;
    bool chain;
    unsigned i;

    /* Only 32 MiB of each 64 MiB XIP view reaches QMI (section 4.4.1). */
    if ((s->csr & 0x0d) ||
        (window != 1 && window != 3) || (offset & 0x2000000) ||
        !flash || BUS(s->spi[cs])->num_children != 1) {
        return MEMTX_DECODE_ERROR;
    }
    if (window == 1) {
        uint32_t mapping = s->atrans[pane];
        uint32_t within = address & 0x3fffff;

        /* SIZE counts valid 4 KiB pages; zero maps nothing. */
        if (((within + size - 1) >> 12) >= (mapping >> 16)) {
            return MEMTX_ACCESS_ERROR;
        }
        address = (((mapping & 0xfff) << 12) + within) & 0xffffff;
    }
    rp2350_phase_sync(&s->select_limit, s->clk);
    rp2350_phase_sync(&s->cooldown_phase, s->clk);
    if (!s->memory_selected || s->memory_cs != cs ||
        s->next_address != address || !s->cooldown_phase.remaining) {
        qmi_memory_end(s); /* Also terminates SSI's initially selected frame. */
        s->memory_cs = cs;
        s->memory_selected = true;
        rp2350_phase_start(&s->select_limit, max_select * 64);
        qmi_select(s);
        if (format & 0x1000) {
            qmi_bits(s, cs, s->memory[cs][2], 8,
                     1 << (format & 3), true, false);
        }
        qmi_bits(s, cs, address >> 16, 8, 1 << ((format >> 2) & 3), true, false);
        qmi_bits(s, cs, address >> 8, 8, 1 << ((format >> 2) & 3), true, false);
        qmi_bits(s, cs, address, 8, 1 << ((format >> 2) & 3), true, false);
        if (format & 0x8000) {
            qmi_bits(s, cs, s->memory[cs][2] >> 8, 8,
                     1 << ((format >> 4) & 3), true, false);
        }
        for (i = 0; i < dummy / 2; i++) {
            qmi_bits(s, cs, 0, 8, 1 << ((format >> 6) & 3), false, false);
        }
        if (dummy & 1) {
            qmi_bits(s, cs, 0, 4, 1 << ((format >> 6) & 3), false, false);
        }
    }
    s->next_address = (address + size) & 0xffffff;
    chain = cool && (!pagebreak ||
                    (s->next_address & ((1u << (6 + pagebreak * 2)) - 1)));
    rp2350_phase_start(&s->cooldown_phase,
                      cool * 64 + ((divisor ? divisor : 256) + 1) / 2);
    if (max_select) {
        s->cooldown_phase.remaining = MIN(s->cooldown_phase.remaining,
                                         s->select_limit.remaining);
    }
    chain &= s->cooldown_phase.remaining != 0;
    *data = 0;
    for (i = 0; i < size; i++) {
        *data |= (uint64_t)qmi_bits(s, cs, 0, 8,
                                          1 << ((format >> 8) & 3), false,
                                          !chain && i == size - 1) << (i * 8);
    }
    if (chain) {
        rp2350_phase_schedule(&s->cooldown_phase, s->cooldown, s->clk);
    } else {
        qmi_memory_end(s);
    }
    return MEMTX_OK;
}

static MemTxResult qmi_xip_write(void *opaque, hwaddr offset, uint64_t data,
                                unsigned size, MemTxAttrs attrs)
{
    return MEMTX_DECODE_ERROR;
}

static const MemoryRegionOps qmi_ops = {
    .read_with_attrs = qmi_read,
    .write_with_attrs = qmi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static const MemoryRegionOps qmi_xip_ops = {
    .read_with_attrs = qmi_xip_read,
    .write_with_attrs = qmi_xip_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void qmi_reset(Object *obj, ResetType type)
{
    RP2350QMI *s = RP2350_QMI(obj);
    unsigned i;

    timer_del(s->timer);
    s->transfer_phase.remaining = 0;
    qmi_memory_end(s);
    s->csr = 0x01800000;
    s->ntx = s->nrx = 0;
    s->active = false;
    qmi_select(s);
    for (i = 0; i < ARRAY_SIZE(s->atrans); i++) {
        s->atrans[i] = 0x04000000 | ((i & 3) << 10);
    }
    for (i = 0; i < ARRAY_SIZE(s->memory); i++) {
        s->memory[i][0] = 0x40000004;
        s->memory[i][1] = 0x1000;
        s->memory[i][2] = 0xa003;
    }
    for (i = 0; i < ARRAY_SIZE(s->out); i++) {
        /* Serial reset-format fixture: SCLK/SS/SD0 outputs; SD1..3 inputs. */
        qemu_set_irq(s->out[i], i == 1);
        qemu_set_irq(s->oe[i], i < 3);
    }
    qmi_image_changed(s);
}

static void qmi_init(Object *obj)
{
    RP2350QMI *s = RP2350_QMI(obj);

    s->spi[0] = ssi_create_bus(DEVICE(s), "qmi0");
    s->spi[1] = ssi_create_bus(DEVICE(s), "qmi1");
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, qmi_complete, s);
    s->cooldown = timer_new_ns(QEMU_CLOCK_VIRTUAL, qmi_memory_end, s);
    s->clk = qdev_init_clock_in(DEVICE(s), "clk", qmi_clock, s,
                               ClockPreUpdate | ClockUpdate);
    qdev_init_gpio_out_named(DEVICE(s), s->out, "out-to-io", 6);
    qdev_init_gpio_out_named(DEVICE(s), s->oe, "oe-to-io", 6);
    qdev_init_gpio_out_named(DEVICE(s), &s->image_changed, "image-changed", 1);
    memory_region_init_io(&s->mmio, obj, &qmi_ops, s, TYPE_RP2350_QMI,
                          0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    memory_region_init_io(&s->xip, obj, &qmi_xip_ops, s, "rp2350-xip-subset",
                          0x10000000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->xip);
}

static void qmi_class_init(ObjectClass *oc, const void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    rc->phases.hold = qmi_reset;
}

static const TypeInfo qmi_info = {
    .name = TYPE_RP2350_QMI,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350QMI),
    .instance_init = qmi_init,
    .class_init = qmi_class_init,
};

static void qmi_register_types(void)
{
    type_register_static(&qmi_info);
}

type_init(qmi_register_types)
