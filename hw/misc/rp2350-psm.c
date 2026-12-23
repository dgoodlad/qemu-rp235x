/*
 * RP2350 finite PROC1 force-off and watchdog reset stage selection.
 * Contract: datasheet 7.4/psm.h. The board routes the selected stage to
 * POWMAN or the downstream reset domains. Processors are parallel outputs.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "qemu/host-utils.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/misc/rp2350-reset.h"

#define TYPE_RP2350_PSM "rp2350-psm"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350PSM, RP2350_PSM)

struct RP2350PSM {
    SysBusDevice parent;
    MemoryRegion mmio;
    uint32_t wdsel, force_off;
    bool proc1_ready;
    qemu_irq processor_reset[2];
    qemu_irq stage_reset[PSM_PROC0];
    qemu_irq proc1_hold;
};

static void psm_proc1_ready(void *opaque, int n, int level)
{
    RP2350PSM *s = opaque;

    s->proc1_ready = level && !s->force_off;
}

static void psm_watchdog(void *opaque, int n, int level)
{
    RP2350PSM *s = opaque;
    unsigned first = ctz32(s->wdsel);

    if (!level || !s->wdsel) {
        return;
    }
    if (first <= PSM_ACCESSCTRL) {
        /* A2 measurement: SIO-only WDSEL also reset both cores. */
        qemu_irq_pulse(s->stage_reset[first]);
        return;
    }
    for (unsigned i = 0; i < 2; i++) {
        if (s->wdsel & (1u << (PSM_PROC0 + i))) {
            qemu_irq_pulse(s->processor_reset[i]);
        }
    }
}

static MemTxResult psm_read(void *opaque, hwaddr offset, uint64_t *data,
                           unsigned size, MemTxAttrs attrs)
{
    RP2350PSM *s = opaque;

    if ((offset & 0xfff) == 8) {
        *data = s->wdsel;
        return MEMTX_OK;
    }
    if ((offset & 0xfff) <= 4) {
        *data = (offset & 4) ? s->force_off : 0;
        return MEMTX_OK;
    }
    if ((offset & 0xfff) == 0xc) {
        /* A2 measurement: 0x1ffffff up, 0x0ffffff with PROC1 held. Only
         * PROC1 can be forced off here, so the other stages always read done;
         * PROC1 done is board reset completion, not ROM mailbox arrival. */
        *data = 0x00ffffff |
                (s->proc1_ready && !s->force_off ? 0x01000000 : 0);
        return MEMTX_OK;
    }
    return MEMTX_DECODE_ERROR;
}

static MemTxResult psm_write(void *opaque, hwaddr offset, uint64_t data,
                            unsigned size, MemTxAttrs attrs)
{
    RP2350PSM *s = opaque;
    unsigned alias = offset >> 12;

    if (!(offset & 0xfff)) {
        return MEMTX_OK; /* Section7.4.2: FRCE_ON does nothing in production. */
    }
    if ((offset & 0xfff) == 8) {
        uint32_t next;

        data &= 0x01ffffff;
        next = alias == 0 ? data : alias == 1 ? s->wdsel ^ data :
               alias == 2 ? s->wdsel | data : s->wdsel & ~data;
        s->wdsel = next; /* Table564: every stage bit is RW. */
        return MEMTX_OK;
    }
    if ((offset & 0xfff) == 4) {
        uint32_t next;

        data &= 0x01ffffff;
        next = alias == 0 ? data : alias == 1 ? s->force_off ^ data :
               alias == 2 ? s->force_off | data : s->force_off & ~data;
        if (next & ~0x01000000u) {
            return MEMTX_DECODE_ERROR; /* PROC1 only, not a full sequencer. */
        }
        if (next != s->force_off) {
            s->force_off = next;
            s->proc1_ready = false;
            qemu_set_irq(s->proc1_hold, !!next);
        }
        return MEMTX_OK;
    }
    qemu_log_mask(LOG_UNIMP, "rp2350-psm: unsupported write at 0x%"
                  HWADDR_PRIx "\n", offset);
    return MEMTX_DECODE_ERROR;
}

static const MemoryRegionOps psm_ops = {
    .read_with_attrs = psm_read,
    .write_with_attrs = psm_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void psm_reset(DeviceState *dev)
{
    RP2350PSM *s = RP2350_PSM(dev);

    s->wdsel = s->force_off = 0;
    /* The board's initial powered-on fixture is ready at reset completion.
     * Subsequent PROC1 force release needs the board's completion callback. */
    s->proc1_ready = true;
    qemu_set_irq(s->proc1_hold, 0);
}

static void psm_class_init(ObjectClass *klass, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(klass), psm_reset);
}

static void psm_init(Object *obj)
{
    RP2350PSM *s = RP2350_PSM(obj);

    memory_region_init_io(&s->mmio, obj, &psm_ops, s, TYPE_RP2350_PSM, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    qdev_init_gpio_in_named(DEVICE(obj), psm_watchdog, "watchdog", 1);
    qdev_init_gpio_in_named(DEVICE(obj), psm_proc1_ready, "proc1-ready", 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->proc1_hold, "proc1-hold", 1);
    qdev_init_gpio_out_named(DEVICE(obj), s->processor_reset, "processor-reset", 2);
    qdev_init_gpio_out_named(DEVICE(obj), s->stage_reset, "stage-reset",
                             ARRAY_SIZE(s->stage_reset));
}

static const TypeInfo psm_info = {
    .name = TYPE_RP2350_PSM,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350PSM),
    .instance_init = psm_init,
    .class_init = psm_class_init,
};

static void psm_register_types(void)
{
    type_register_static(&psm_info);
}

type_init(psm_register_types)
