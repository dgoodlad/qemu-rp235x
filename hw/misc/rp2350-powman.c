/*
 * RP2350 POWMAN powered-on fixture and retained scratch, not a sequencer.
 * Contracts: datasheet release 8, sections 6.3/6.4, tables 510/511/513/521.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "hw/core/sysbus.h"
#include "hw/core/resettable.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/rp2350-reset.h"

#define TYPE_RP2350_POWMAN "rp2350-powman"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350Powman, RP2350_POWMAN)

struct RP2350Powman {
    SysBusDevice parent;
    MemoryRegion mmio;
    uint32_t chip_reset;
    uint32_t pending_cause;
    uint32_t wdsel;
    uint32_t scratch[12]; /* SCRATCH0..7 then BOOT0..3; retained by fixture reset. */
    bool badpasswd;
    bool a2_nsp_scratch;
};

static MemTxResult powman_read(void *opaque, hwaddr offset, uint64_t *data,
                              unsigned size, MemTxAttrs attrs)
{
    RP2350Powman *s = opaque;

    if ((offset & 0xfff) >= 0xb0 && (offset & 0xfff) <= 0xdc) {
        *data = s->scratch[((offset & 0xfff) - 0xb0) / 4];
        return MEMTX_OK;
    }
    switch (offset & 0xfff) {
    case 0x38: /* STATE: all four domains powered, no pending request. */
    case 0x88: /* TIMER: stopped, alarm and wake requests disabled. */
        *data = 0;
        return MEMTX_OK;
    case 0x8c:
    case 0x90:
    case 0x94:
    case 0x98:
        *data = 0x3f; /* PWRUP0..3: no GPIO selected, disabled. */
        return MEMTX_OK;
    }
    switch (offset) {
    case 0:
        *data = s->badpasswd;
        return MEMTX_OK;
    case 4:
        *data = 0x8050; /* VREG_CTRL: startup settings, locked interface. */
        return MEMTX_OK;
    case 0xc:
        /* VREG: default 1.10 V selection, not analog telemetry. */
        *data = 0xb0;
        return MEMTX_OK;
    case 0x2c:
        *data = s->chip_reset;
        return MEMTX_OK;
    case 0x30:
        *data = s->wdsel;
        return MEMTX_OK;
    case 0xa8:
        *data = 0; /* BOOTDIS, no core-power transitions supported. */
        return MEMTX_OK;
    default:
        qemu_log_mask(LOG_UNIMP, "rp2350-powman: read at 0x%" HWADDR_PRIx
                      "\n", offset);
        return MEMTX_DECODE_ERROR;
    }
}

static MemTxResult powman_write(void *opaque, hwaddr offset, uint64_t data,
                               unsigned size, MemTxAttrs attrs)
{
    RP2350Powman *s = opaque;

    /* Hardwired restriction, independent of ACCESSCTRL; timer delegation off. */
    if (!attrs.secure && !attrs.unspecified) {
        /* Bounded A2 contract: CPU NSP SCRATCH0/BOOT3 and word aliases.
         * Deny modification without a bus error, independent of payload.
         * Other registers, NSU and DMA retain the existing control response.
         */
        if (s->a2_nsp_scratch && !attrs.user && attrs.requester_id < 2 &&
            ((offset & 0xfff) == 0xb0 || (offset & 0xfff) == 0xdc)) {
            return MEMTX_OK;
        }
        return MEMTX_ACCESS_ERROR;
    }
    if ((offset & 0xfff) >= 0xb0 && (offset & 0xfff) <= 0xdc) {
        uint32_t *word = &s->scratch[((offset & 0xfff) - 0xb0) / 4];

        /* Offsets above 0xac have no password, preserving all 32 data bits. */
        switch (offset >> 12) {
        case 0:
            *word = data;
            break;
        case 1:
            *word ^= data;
            break;
        case 2:
            *word |= data;
            break;
        case 3:
            *word &= ~data;
            break;
        }
        return MEMTX_OK;
    }
    if (offset == 4 || offset == 0xc) {
        uint32_t initial = offset == 4 ? 0x8050 : 0xb0;
        uint32_t mask = offset == 4 ? 0xb170 : 0x1f2;

        if (data >> 16 != 0x5afe) {
            s->badpasswd = true;
            return MEMTX_OK;
        }
        /*
         * Fixed powered-on profile only, not a voltage/regulator sequencer.
         * Ignore reserved/RO bits; refuse changes, including UNLOCK, before
         * any mutation, not as a model of silicon locked-write disposition.
         */
        return (data & mask) == initial ? MEMTX_OK : MEMTX_DECODE_ERROR;
    }
    if ((offset & 0xfff) == 0x38 || (offset & 0xfff) == 0x88 ||
        ((offset & 0xfff) >= 0x8c && (offset & 0xfff) <= 0x98)) {
        unsigned reg = offset & 0xfff;
        uint32_t initial = reg >= 0x8c ? 0x3f : 0;
        uint32_t mask = reg == 0x38 ? 0xf0 :
                        reg == 0x88 ? 0x2033 : 0x1ff;
        uint32_t next;

        if (data >> 16 != 0x5afe) {
            s->badpasswd = true;
            return MEMTX_OK;
        }
        /* Timer source/clear commands are outside the stopped fixture. */
        if (reg == 0x88 && (data & 0x704)) {
            return MEMTX_DECODE_ERROR;
        }
        switch (offset >> 12) {
        case 0:
            next = data & mask;
            break;
        case 1:
            next = initial ^ (data & mask);
            break;
        case 2:
            next = initial | (data & mask);
            break;
        default:
            next = initial & ~(data & mask);
            break;
        }
        /* No invented GPIO, alarm or power-domain transitions. */
        return next == initial ? MEMTX_OK : MEMTX_DECODE_ERROR;
    }
    if (offset != 0 && offset != 0x2c && offset != 0x30 && offset != 0xa8) {
        qemu_log_mask(LOG_UNIMP, "rp2350-powman: write at 0x%" HWADDR_PRIx
                      "\n", offset);
        return MEMTX_DECODE_ERROR;
    }
    if (data >> 16 != 0x5afe) {
        s->badpasswd = true;
        return MEMTX_OK;
    }
    if (offset == 0) {
        s->badpasswd &= !(data & 1);
    } else if (offset == 0x30) {
        s->wdsel = data & 0x1111;
    } else if (offset == 0xa8) {
        if (data & 2) {
            /* NEXT requires actual power-domain lifecycle, not just a latch. */
            return MEMTX_DECODE_ERROR;
        }
        /* Clearing an already-clear NOW is idempotent. */
    } else {
        /* Reset causes are RO; DOUBLE_TAP is RW and RESCUE_FLAG is WC. */
        s->chip_reset = (s->chip_reset & ~1u) | (data & 1);
        s->chip_reset &= ~(data & 0x10);
    }
    return MEMTX_OK;
}

static bool powman_accepts(void *opaque, hwaddr offset, unsigned size,
                           bool write, MemTxAttrs attrs)
{
    /*
     * Word-only, except the low byte of BOOTDIS, which the A4 ROM reads
     * before it takes a scratch boot vector
     * (sonly_varm_step_safe_crit_try_vector).
     */
    return size == 4 || (!write && size == 1 && offset == 0xa8);
}

static const MemoryRegionOps powman_ops = {
    .read_with_attrs = powman_read,
    .write_with_attrs = powman_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 4,
        .accepts = powman_accepts,
    },
};

/*
 * Tables 521-522. Sample WDSEL at the watchdog edge, not when QEMU
 * eventually runs the reset handlers. No documented multi-bit priority.
 */
uint32_t rp2350_powman_watchdog(DeviceState *dev, bool ref_running)
{
    RP2350Powman *s = RP2350_POWMAN(dev);

    switch (s->wdsel) {
    case 0:
        return 0;
    case 0x1000: /* RESET_PSM */
        return 1u << 28;
    case 0x100: /* RESET_SWCORE */
        return 1u << 24;
    case 0x10: /* RESET_POWMAN */
        if (!ref_running) {
            error_report("rp2350-powman: RESET_POWMAN without clk_ref "
                         "is not modelled");
            exit(EXIT_FAILURE);
        }
        return 1u << 23;
    case 1: /* RESET_POWMAN_ASYNC */
        return 1u << 22;
    default:
        error_report("rp2350-powman: simultaneous WDSEL requests 0x%x "
                     "are not modelled", s->wdsel);
        exit(EXIT_FAILURE);
    }
}

void rp2350_powman_chip_reset(DeviceState *dev, uint32_t cause)
{
    RP2350_POWMAN(dev)->pending_cause = cause;
}

static void powman_reset(Object *obj, ResetType type)
{
    RP2350Powman *s = RP2350_POWMAN(obj);
    uint32_t cause = s->pending_cause;

    s->pending_cause = 0;
    if (cause) {
        /*
         * Table 560: keep DOUBLE_TAP, RESCUE_FLAG and all AON words.
         * RESET_PSM and RESET_SWCORE leave POWMAN itself running.
         */
        s->chip_reset = cause | (s->chip_reset & 0x11);
        if (cause == (1u << 28) || cause == (1u << 24)) {
            return;
        }
    } else {
        s->chip_reset = 1u << 19; /* Existing debugger fixture recipe. */
    }
    s->wdsel = 0;
    s->badpasswd = false;
}

static void powman_init(Object *obj)
{
    RP2350Powman *s = RP2350_POWMAN(obj);

    memory_region_init_io(&s->mmio, obj, &powman_ops, s,
                          TYPE_RP2350_POWMAN, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static const Property powman_props[] = {
    DEFINE_PROP_BOOL("a2-nsp-scratch-response", RP2350Powman,
                     a2_nsp_scratch, false),
};

static void powman_class_init(ObjectClass *oc, const void *data)
{
    ResettableClass *rc = RESETTABLE_CLASS(oc);

    rc->phases.hold = powman_reset;
    device_class_set_props(DEVICE_CLASS(oc), powman_props);
}

static const TypeInfo powman_info = {
    .name = TYPE_RP2350_POWMAN,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350Powman),
    .instance_init = powman_init,
    .class_init = powman_class_init,
};

static void powman_register_types(void)
{
    type_register_static(&powman_info);
}

type_init(powman_register_types)
