/*
 * RP2350 functional internal clock tree, datasheet 8.1 and pinned clocks.h.
 * Internal sources with average-period dividers. Analog/glitch/edge phase,
 * GPOUT supports only disabled CTRL reset readback/idempotent writes; GPOUT
 * waveforms, GPIN, sleep gates and resuscitation are deliberately not modeled.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "qemu/host-utils.h"
#include "hw/core/sysbus.h"
#include "hw/core/resettable.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"

#define TYPE_RP2350_CLOCKS "rp2350-clocks"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350Clocks, RP2350_CLOCKS)

struct RP2350Clocks {
    SysBusDevice parent;
    MemoryRegion mmio;
    Clock *rosc, *xosc, *pll_sys, *pll_usb;
    Clock *out[6]; /* REF, SYS, PERI, HSTX, USB, ADC */
    Clock *sys_dma, *sys_sha, *sys_trng, *sys_timer0, *sys_xip, *sys_pwm;
    Clock *sys_syscfg;
    Clock *sys_i2c[2];
    Clock *sys_pio[3];
    Clock *ref_ticks;
    uint32_t ctrl[6], div[6];
    uint32_t resus, wake0, wake1;
    unsigned selected[2];
    bool a2_reset;
};

static const char *const clock_names[] = {
    "ref", "sys", "peri", "hstx", "usb", "adc",
};

static uint64_t clocks_source(RP2350Clocks *s, unsigned n, unsigned src)
{
    unsigned aux = (s->ctrl[n] >> 5) & 7;

    if (n == 0) {
        return src == 0 ? clock_get(s->rosc) : src == 2 ? clock_get(s->xosc) :
               src == 1 && aux == 0 ? clock_get(s->pll_usb) : 0;
    }
    if (n == 1 && !src) {
        return clock_get(s->out[0]);
    }
    if (n == 1) {
        return aux == 0 ? clock_get(s->pll_sys) :
               aux == 1 ? clock_get(s->pll_usb) :
               aux == 2 ? clock_get(s->rosc) : clock_get(s->xosc);
    }
    if (n == 2 || n == 3) {
        return aux == 0 ? clock_get(s->out[1]) :
               aux == 1 ? clock_get(s->pll_sys) :
               aux == 2 ? clock_get(s->pll_usb) :
               aux == 3 ? clock_get(s->rosc) : clock_get(s->xosc);
    }
    return aux == 0 ? clock_get(s->pll_usb) :
           aux == 1 ? clock_get(s->pll_sys) :
           aux == 2 ? clock_get(s->rosc) : clock_get(s->xosc);
}

static void clocks_update(void *opaque, ClockEvent event)
{
    RP2350Clocks *s = opaque;

    for (unsigned n = 0; n < 6; n++) {
        unsigned src = s->ctrl[n] & (n == 0 ? 3 : 1);
        unsigned divisor = s->div[n] >> 16;
        uint64_t period, fraction;

        if (n < 2) {
            if (clocks_source(s, n, src)) {
                s->selected[n] = src;
            }
            src = s->selected[n];
        }
        period = clocks_source(s, n, src);
        if (n >= 2 && (!(s->ctrl[n] & 0x800) || (s->ctrl[n] & 0x400))) {
            period = 0;
        }
        if (!divisor) {
            divisor = n == 0 ? 256 : n == 1 ? 65536 : n < 4 ? 4 : 16;
        }
        /* SYS alone has a 16-bit fractional part (datasheet table 592). */
        fraction = n == 1 ? muldiv64(period, s->div[n] & 0xffff, 65536) : 0;
        /* Saturate unrepresentable Q32-ns periods, including on source changes. */
        if (umul64_overflow(period, divisor, &period) ||
            uadd64_overflow(period, fraction, &period)) {
            period = UINT64_MAX;
        }
        if (clock_set(s->out[n], period)) {
            clock_propagate(s->out[n]);
        }
    }
    /* Section6.5.1/Table619: an endpoint gate does not stop the generator
     * or reset its consumer. Sleep-mask selection remains unimplemented. */
    if (clock_set(s->sys_dma, s->wake0 & 0x80 ? clock_get(s->out[1]) : 0)) {
        clock_propagate(s->sys_dma);
    }
    for (unsigned i = 0; i < 2; i++) {
        if (clock_set(s->sys_i2c[i], s->wake0 & (1u << (11 + i)) ?
                                   clock_get(s->out[1]) : 0)) {
            clock_propagate(s->sys_i2c[i]);
        }
    }
    if (clock_set(s->sys_sha, s->wake0 & 0x40000000 ? clock_get(s->out[1]) : 0)) {
        clock_propagate(s->sys_sha);
    }
    if (clock_set(s->sys_trng, s->wake1 & 0x200000 ? clock_get(s->out[1]) : 0)) {
        clock_propagate(s->sys_trng);
    }
    if (clock_set(s->sys_syscfg, s->wake1 & (1u << 14) ?
                                 clock_get(s->out[1]) : 0)) {
        clock_propagate(s->sys_syscfg);
    }
    if (clock_set(s->sys_timer0, s->wake1 & 0x80000 ? clock_get(s->out[1]) : 0)) {
        clock_propagate(s->sys_timer0);
    }
    if (clock_set(s->sys_xip, s->wake1 & 0x20000000 ? clock_get(s->out[1]) : 0)) {
        clock_propagate(s->sys_xip);
    }
    if (clock_set(s->sys_pwm, s->wake0 & (1u << 25) ? clock_get(s->out[1]) : 0)) {
        clock_propagate(s->sys_pwm);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(s->sys_pio); i++) {
        if (clock_set(s->sys_pio[i], s->wake0 & (1u << (18 + i)) ?
                                    clock_get(s->out[1]) : 0)) {
            clock_propagate(s->sys_pio[i]);
        }
    }
    /* §8.5.1/Table620: generator reference, not TICKS' SYS register clock. */
    if (clock_set(s->ref_ticks, s->wake1 & 0x20000 ? clock_get(s->out[0]) : 0)) {
        clock_propagate(s->ref_ticks);
    }
}

static uint32_t wake_mask(hwaddr offset)
{
    return offset == 0xac ? UINT32_MAX : 0x7fffffff;
}

static MemTxResult clocks_read(void *opaque, hwaddr offset, uint64_t *data,
                              unsigned size, MemTxAttrs attrs)
{
    RP2350Clocks *s = opaque;
    unsigned reg = offset & 0xfff;

    if (reg <= 0x24 && reg % 12 == 0) {
        /* Tables576/579/582/585: all GPOUT CTRL fields reset to zero. */
        *data = 0;
        return MEMTX_OK;
    }
    if (reg >= 0x30 && reg <= 0x74) {
        unsigned n = (reg - 0x30) / 12;

        switch ((reg - 0x30) % 12) {
        case 0:
            *data = s->ctrl[n] | (n >= 2 && clock_get(s->out[n]) ? 1u << 28 : 0);
            break;
        case 4: *data = s->div[n]; break;
        default: *data = n < 2 ? 1u << s->selected[n] : 1; break;
        }
        return MEMTX_OK;
    }
    if (reg == 0x84) {
        *data = s->resus;
        return MEMTX_OK;
    }
    if (reg == 0xac || reg == 0xb0) {
        *data = reg == 0xac ? s->wake0 : s->wake1;
        return MEMTX_OK;
    }
    if (reg == 0xb4 || reg == 0xb8) {
        /*
         * RP2350 §8.1.7: SLEEP_EN0/1 retain their reset values. Reject
         * writes until the model can apply these gates during sleep.
         */
        *data = reg == 0xb4 ? UINT32_MAX : 0x7fffffff;
        return MEMTX_OK;
    }
    qemu_log_mask(LOG_UNIMP, "rp2350-clocks: unsupported read at 0x%"
                  HWADDR_PRIx "\n", offset);
    return MEMTX_DECODE_ERROR;
}

static MemTxResult clocks_write(void *opaque, hwaddr offset, uint64_t data,
                               unsigned size, MemTxAttrs attrs)
{
    RP2350Clocks *s = opaque;
    unsigned reg = offset & 0xfff;

    if (reg <= 0x24 && reg % 12 == 0) {
        /*
         * Fixed disabled profile, not a functional GPOUT generator. Ignore
         * reserved/RO fields; refuse every effective change before mutation.
         * CLR is idempotent for any operand because writable state is zero.
         */
        if (offset < 0x3000 && (data & 0x00131de0)) {
            goto unsupported;
        }
        return MEMTX_OK;
    }
    if (reg >= 0x30 && reg <= 0x70 && (reg - 0x30) % 12 != 8) {
        unsigned n = (reg - 0x30) / 12;
        bool divider = (reg - 0x30) % 12 == 4;
        uint32_t mask = divider ? n == 0 ? 0xff0000 : n == 1 ? UINT32_MAX :
                                 n < 4 ? 0x30000 : 0xf0000 :
                                 n == 0 ? 0x63 : n == 1 ? 0xe1 :
                                 n == 2 ? 0x10000ce0 : 0x10130ce0;
        uint32_t *value = divider ? &s->div[n] : &s->ctrl[n];
        uint32_t next;

        data &= divider ? mask : mask & ~(1u << 28); /* ENABLED is RO. */
        next = offset < 0x1000 ? data : offset < 0x2000 ? *value ^ data :
               offset < 0x3000 ? *value | data : *value & ~data;
        if (!divider && (
            n == 0 ? ((next & 3) == 3 || ((next >> 5) & 3)) :
            n == 1 ? ((next >> 5) & 7) > 3 :
            (next & ~0xce0) || ((next >> 5) & 7) >
                              (n == 2 ? 4 : n == 3 ? 2 : 3))) {
            goto unsupported;
        }
        *value = next;
        clocks_update(s, ClockUpdate);
        return MEMTX_OK;
    }
    if (reg == 0x84) {
        uint32_t next;

        data &= 0x111ff;
        next = offset < 0x1000 ? data : offset < 0x2000 ? s->resus ^ data :
               offset < 0x3000 ? s->resus | data : s->resus & ~data;
        if (next & ~0xffu) {
            goto unsupported; /* Do not acknowledge functional resuscitation. */
        }
        s->resus = next;
        return MEMTX_OK;
    }
    if (reg == 0xac || reg == 0xb0) {
        uint32_t *value = reg == 0xac ? &s->wake0 : &s->wake1;
        uint32_t supported = reg == 0xac ? 0x421c1880u : 0x202a4000u;
        uint32_t next;

        data &= wake_mask(reg);
        next = offset < 0x1000 ? data : offset < 0x2000 ? *value ^ data :
               offset < 0x3000 ? *value | data : *value & ~data;
        /* Only implemented consumer destinations have gates. Never
         * acknowledge changes to the still-unmodeled destination gates. */
        if ((next | supported) != wake_mask(reg)) {
            goto unsupported;
        }
        *value = next;
        clocks_update(s, ClockUpdate);
        return MEMTX_OK;
    }
unsupported:
    qemu_log_mask(LOG_UNIMP, "rp2350-clocks: unsupported write at 0x%"
                  HWADDR_PRIx " value 0x%08" PRIx64 "\n", offset, data);
    return MEMTX_DECODE_ERROR;
}

static const MemoryRegionOps clocks_ops = {
    .read_with_attrs = clocks_read,
    .write_with_attrs = clocks_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void clocks_reset(Object *obj, ResetType type)
{
    RP2350Clocks *s = RP2350_CLOCKS(obj);

    memset(s->ctrl, 0, sizeof(s->ctrl));
    /* Section8.1.1: A2 selects REF; only A3+ selects AUX/ROSC. */
    s->ctrl[1] = s->a2_reset ? 0 : 0x41;
    s->resus = 0xff;
    s->wake0 = UINT32_MAX;
    s->wake1 = 0x7fffffff;
    for (unsigned n = 0; n < 6; n++) {
        s->div[n] = 0x10000;
    }
    s->selected[0] = 0;
    s->selected[1] = s->a2_reset ? 0 : 1;
    clocks_update(s, ClockUpdate);
}

static void clocks_init(Object *obj)
{
    RP2350Clocks *s = RP2350_CLOCKS(obj);

    s->ctrl[1] = 0x41;
    s->resus = 0xff;
    s->selected[1] = 1;
    s->wake0 = UINT32_MAX;
    s->wake1 = 0x7fffffff;
    for (unsigned n = 0; n < 6; n++) {
        s->div[n] = 0x10000;
        s->out[n] = qdev_init_clock_out(DEVICE(s), clock_names[n]);
    }
    s->sys_dma = qdev_init_clock_out(DEVICE(s), "sys-dma");
    for (unsigned i = 0; i < 2; i++) {
        g_autofree char *name = g_strdup_printf("sys-i2c%u", i);

        s->sys_i2c[i] = qdev_init_clock_out(DEVICE(s), name);
    }
    s->sys_sha = qdev_init_clock_out(DEVICE(s), "sys-sha");
    s->sys_trng = qdev_init_clock_out(DEVICE(s), "sys-trng");
    s->sys_syscfg = qdev_init_clock_out(DEVICE(s), "sys-syscfg");
    s->sys_timer0 = qdev_init_clock_out(DEVICE(s), "sys-timer0");
    s->sys_xip = qdev_init_clock_out(DEVICE(s), "sys-xip");
    s->sys_pwm = qdev_init_clock_out(DEVICE(s), "sys-pwm");
    for (unsigned i = 0; i < ARRAY_SIZE(s->sys_pio); i++) {
        g_autofree char *name = g_strdup_printf("sys-pio%u", i);

        s->sys_pio[i] = qdev_init_clock_out(DEVICE(s), name);
    }
    s->ref_ticks = qdev_init_clock_out(DEVICE(s), "ref-ticks");
    s->rosc = qdev_init_clock_in(DEVICE(s), "rosc", clocks_update, s,
                                ClockUpdate);
    s->xosc = qdev_init_clock_in(DEVICE(s), "xosc", clocks_update, s,
                                ClockUpdate);
    s->pll_sys = qdev_init_clock_in(DEVICE(s), "pll-sys", clocks_update, s,
                                   ClockUpdate);
    s->pll_usb = qdev_init_clock_in(DEVICE(s), "pll-usb", clocks_update, s,
                                   ClockUpdate);
    memory_region_init_io(&s->mmio, obj, &clocks_ops, s,
                          TYPE_RP2350_CLOCKS, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static const Property clocks_properties[] = {
    DEFINE_PROP_BOOL("a2-reset", RP2350Clocks, a2_reset, false),
};

static void clocks_class_init(ObjectClass *oc, const void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    device_class_set_props(DEVICE_CLASS(oc), clocks_properties);
    rc->phases.hold = clocks_reset;
}

static const TypeInfo clocks_info = {
    .name = TYPE_RP2350_CLOCKS,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350Clocks),
    .instance_init = clocks_init,
    .class_init = clocks_class_init,
};

static void clocks_register_types(void)
{
    type_register_static(&clocks_info);
}

type_init(clocks_register_types)
