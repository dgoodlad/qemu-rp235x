/*
 * RP2350 reset domains. Unmodeled peripherals remain unmapped: a completed
 * reset release is not a claim that their functional MMIO is implemented.
 * Contract: datasheet release 8, section 7.5; SDK resets.h.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "hw/core/sysbus.h"
#include "hw/core/resettable.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-clock.h"

#define TYPE_RP2350_RESETS "rp2350-resets"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350Resets, RP2350_RESETS)

#define RESET_MASK 0x1fffffff

struct RP2350Resets {
    SysBusDevice parent;
    MemoryRegion mmio;
    uint32_t request, wdsel;
    bool watchdog;
    qemu_irq reset[22]; /* I2C0=17, PWM=18, I2C1=19, SYSCFG=20, UART0=21. */
    /* Bits whose peripheral is Non-secure-accessible (ACCESSCTRL). */
    uint32_t nonsecure;
    Clock *pio[3];
    Clock *i2c[2];
    Clock *sys, *peri, *usb, *adc, *hstx, *pwm, *syscfg;
};

static void resets_update(RP2350Resets *s)
{
    uint32_t active = s->request | (s->watchdog ? s->wdsel : 0);

    qemu_set_irq(s->reset[0], !!(active & 0x02000000));
    qemu_set_irq(s->reset[1], !!(active & 0x00020000));
    qemu_set_irq(s->reset[2], !!(active & 0x00200000));
    qemu_set_irq(s->reset[3], !!(active & 0x00000200));
    qemu_set_irq(s->reset[4], !!(active & 0x00000400));
    qemu_set_irq(s->reset[5], !!(active & 0x00800000));
    qemu_set_irq(s->reset[6], !!(active & 0x00000040));
    qemu_set_irq(s->reset[7], !!(active & 0x00000080));
    qemu_set_irq(s->reset[8], !!(active & 0x10000000));
    qemu_set_irq(s->reset[9], !!(active & 0x00000004));
    qemu_set_irq(s->reset[10], !!(active & 0x00004000));
    qemu_set_irq(s->reset[11], !!(active & 0x00008000));
    qemu_set_irq(s->reset[18], !!(active & 0x00010000));
    for (unsigned i = 0; i < 3; i++) {
        qemu_set_irq(s->reset[12 + i], !!(active & (1u << (11 + i))));
    }
    for (unsigned i = 0; i < 2; i++) {
        qemu_set_irq(s->reset[15 + i], !!(active & (1u << (18 + i))));
    }
    qemu_set_irq(s->reset[17], !!(active & (1u << 4)));
    qemu_set_irq(s->reset[19], !!(active & (1u << 5)));
    qemu_set_irq(s->reset[20], !!(active & (1u << 20)));
    qemu_set_irq(s->reset[21], !!(active & (1u << 26)));
}

static void resets_watchdog(void *opaque, int n, int level)
{
    RP2350Resets *s = opaque;

    s->watchdog = level;
    resets_update(s);
}

/*
 * Datasheet 10.6.2.2: a peripheral's reset control is Non-secure-accessible
 * if and only if the peripheral is. The machine drives one line per bit from
 * the peripheral's ACCESSCTRL word.
 */
static void resets_nonsecure(void *opaque, int n, int level)
{
    RP2350Resets *s = opaque;

    s->nonsecure = (s->nonsecure & ~(1u << n)) | (level ? 1u << n : 0);
}

static MemTxResult resets_read(void *opaque, hwaddr offset, uint64_t *data,
                              unsigned size, MemTxAttrs attrs)
{
    RP2350Resets *s = opaque;
    uint32_t visible = attrs.secure ? RESET_MASK : s->nonsecure;

    if ((offset & 0xfff) == 0) {
        *data = s->request & visible;
        return MEMTX_OK;
    }
    if ((offset & 0xfff) == 4) {
        *data = s->wdsel & visible;
        return MEMTX_OK;
    }
    if ((offset & 0xfff) == 8) {
        uint32_t ready = clock_get(s->sys) ? RESET_MASK : 0;

        /* Release handshakes need the component's running destination clock. */
        if (!clock_get(s->adc)) {
            ready &= ~1u;
        }
        if (!clock_get(s->hstx)) {
            ready &= ~8u;
        }
        if (!clock_get(s->peri)) {
            ready &= ~0x0c0c0000u; /* SPI0/1, UART0/1 */
        }
        if (!clock_get(s->usb)) {
            ready &= ~0x10000000u;
        }
        for (unsigned i = 0; i < 2; i++) {
            if (!clock_get(s->i2c[i])) {
                ready &= ~(1u << (4 + i));
            }
        }
        if (!clock_get(s->pwm)) {
            ready &= ~0x10000u;
        }
        if (!clock_get(s->syscfg)) {
            ready &= ~(1u << 20);
        }
        for (unsigned i = 0; i < 3; i++) {
            if (!clock_get(s->pio[i])) {
                ready &= ~(1u << (11 + i));
            }
        }
        *data = ~(s->request | (s->watchdog ? s->wdsel : 0)) & ready & visible;
        return MEMTX_OK;
    }
    qemu_log_mask(LOG_UNIMP, "rp2350-resets: unsupported read at 0x%"
                  HWADDR_PRIx "\n", offset);
    return MEMTX_DECODE_ERROR;
}

static MemTxResult resets_write(void *opaque, hwaddr offset, uint64_t data,
                               unsigned size, MemTxAttrs attrs)
{
    RP2350Resets *s = opaque;
    uint32_t next;
    uint32_t *word;

    if ((offset & 0xfff) != 0 && (offset & 0xfff) != 4) {
        goto unsupported;
    }
    word = (offset & 0xfff) ? &s->wdsel : &s->request;
    data &= RESET_MASK;
    switch (offset >> 12) {
    case 0:
        next = data;
        break;
    case 1:
        next = *word ^ data;
        break;
    case 2:
        next = *word | data;
        break;
    case 3:
        next = *word & ~data;
        break;
    default:
        g_assert_not_reached();
    }
    if (!attrs.secure) {
        /* Assignment masking is emulator policy, after RESETS admission. */
        uint32_t hidden = RESET_MASK & ~s->nonsecure;

        next = (next & ~hidden) | (*word & hidden);
    }
    *word = next;
    resets_update(s);
    return MEMTX_OK;

unsupported:
    qemu_log_mask(LOG_UNIMP, "rp2350-resets: unsupported write at 0x%"
                  HWADDR_PRIx " value 0x%08" PRIx64 "\n", offset, data);
    return MEMTX_DECODE_ERROR;
}

static const MemoryRegionOps resets_ops = {
    .read_with_attrs = resets_read,
    .write_with_attrs = resets_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void resets_reset(Object *obj, ResetType type)
{
    RP2350Resets *s = RP2350_RESETS(obj);

    s->request = RESET_MASK;
    s->wdsel = 0;
    s->watchdog = false;
    resets_update(s);
}

static void resets_init(Object *obj)
{
    RP2350Resets *s = RP2350_RESETS(obj);

    qdev_init_gpio_in_named(DEVICE(s), resets_watchdog, "watchdog", 1);
    qdev_init_gpio_in_named(DEVICE(s), resets_nonsecure, "nonsecure", 29);
    qdev_init_gpio_out_named(DEVICE(s), s->reset, "reset", 22);
    for (unsigned i = 0; i < 2; i++) {
        g_autofree char *name = g_strdup_printf("i2c%u", i);

        s->i2c[i] = qdev_init_clock_in(DEVICE(s), name, NULL, NULL, 0);
    }
    for (unsigned i = 0; i < 3; i++) {
        g_autofree char *name = g_strdup_printf("pio%u", i);

        s->pio[i] = qdev_init_clock_in(DEVICE(s), name, NULL, NULL, 0);
    }
    s->sys = qdev_init_clock_in(DEVICE(s), "sys", NULL, NULL, 0);
    s->peri = qdev_init_clock_in(DEVICE(s), "peri", NULL, NULL, 0);
    s->usb = qdev_init_clock_in(DEVICE(s), "usb", NULL, NULL, 0);
    s->adc = qdev_init_clock_in(DEVICE(s), "adc", NULL, NULL, 0);
    s->hstx = qdev_init_clock_in(DEVICE(s), "hstx", NULL, NULL, 0);
    s->pwm = qdev_init_clock_in(DEVICE(s), "pwm", NULL, NULL, 0);
    s->syscfg = qdev_init_clock_in(DEVICE(s), "syscfg", NULL, NULL, 0);
    memory_region_init_io(&s->mmio, obj, &resets_ops, s,
                          TYPE_RP2350_RESETS, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void resets_class_init(ObjectClass *oc, const void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    rc->phases.hold = resets_reset;
}

static const TypeInfo resets_info = {
    .name = TYPE_RP2350_RESETS,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350Resets),
    .instance_init = resets_init,
    .class_init = resets_class_init,
};

static void resets_register_types(void)
{
    type_register_static(&resets_info);
}

type_init(resets_register_types)
