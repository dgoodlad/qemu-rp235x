/* Host-only scarce-credit API fixture, NOT PIO or silicon behavior.
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/dma/rp2350-dma.h"
#include "system/qtest.h"

#define TYPE_DREQ_FIXTURE "rp2350-dreq-fixture"
OBJECT_DECLARE_SIMPLE_TYPE(DREQFixture, DREQ_FIXTURE)

struct DREQFixture {
    SysBusDevice parent;
    MemoryRegion mmio;
    DeviceState *dma;
    uint64_t generation, token;
    uint32_t words[4], count, offered, issues, accesses, ends, binds, clears;
    MemTxAttrs attrs;
    bool active, consumed, tx, deny;
};

static void fixture_bind(void *opaque, int channel, uint64_t generation)
{
    DREQFixture *s = opaque;
    s->generation = generation;
    s->binds++;
    /* Even prefilled data must not create credits during binding. */
    g_assert(!rp2350_dma_request_offer(s->dma, s->tx ? 0 : 4, generation));
}

static bool fixture_issue(void *opaque, uint64_t generation, uint64_t token,
                          MemTxAttrs attrs)
{
    DREQFixture *s = opaque;
    g_assert(generation == s->generation && !s->active && s->offered);
    s->offered--;
    s->active = true;
    s->consumed = false;
    s->token = token;
    s->attrs = attrs;
    s->issues++;
    return true;
}

static void fixture_end(void *opaque, uint64_t generation, uint64_t token)
{
    DREQFixture *s = opaque;
    g_assert(generation == s->generation && token == s->token);
    s->active = false;
    s->ends++;
}

static bool fixture_reconcile(void *opaque, uint64_t generation, unsigned issued)
{
    DREQFixture *s = opaque;
    g_assert(generation == s->generation && !issued && !s->active);
    s->offered = 0;
    s->clears++;
    return true;
}

static void fixture_reset(void *opaque, uint64_t generation, bool outstanding)
{
    DREQFixture *s = opaque;
    /* Retain data/ledger: no invented independent-reset recovery. */
    g_assert(generation == s->generation);
}

static const RP2350DMARequestOps fixture_ops = {
    .bind = fixture_bind, .issue = fixture_issue, .end_issue = fixture_end,
    .reconcile = fixture_reconcile, .reset = fixture_reset,
};

static bool fixture_reserved(DREQFixture *s, MemTxAttrs attrs)
{
    return s->active && !s->consumed && !attrs.unspecified &&
           attrs.requester_id == 2 && attrs.secure == s->attrs.secure &&
           attrs.user == s->attrs.user;
}

static void fixture_access(DREQFixture *s, MemTxAttrs attrs)
{
    g_assert(rp2350_dma_request_access(s->dma, s->tx ? 0 : 4,
                                      s->generation, s->token, attrs));
    s->consumed = true;
    s->accesses++;
}

static MemTxResult fixture_read(void *opaque, hwaddr addr, uint64_t *data,
                                unsigned size, MemTxAttrs attrs)
{
    DREQFixture *s = opaque;
    switch (addr) {
    case 0:
        if (s->deny || s->tx || !s->count || !fixture_reserved(s, attrs)) {
            return MEMTX_ACCESS_ERROR;
        }
        *data = s->words[0];
        memmove(s->words, s->words + 1, --s->count * sizeof(uint32_t));
        fixture_access(s, attrs);
        return MEMTX_OK;
    case 4: *data = s->count; break;
    case 8: *data = s->offered; break;
    case 12: *data = s->issues; break;
    case 16: *data = s->accesses; break;
    case 20: *data = s->ends; break;
    case 24: *data = s->binds; break;
    case 28: *data = s->clears; break;
    case 32: *data = s->words[0]; break;
    default: return MEMTX_DECODE_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult fixture_write(void *opaque, hwaddr addr, uint64_t value,
                                 unsigned size, MemTxAttrs attrs)
{
    DREQFixture *s = opaque;
    if (addr == 0) {
        if (s->deny || !s->tx || s->count == 4 || !fixture_reserved(s, attrs)) {
            return MEMTX_ACCESS_ERROR;
        }
        s->words[s->count++] = value;
        fixture_access(s, attrs);
    } else if (addr == 4 && attrs.requester_id == 3) {
        /* Explicit host stimulus, never a guest or producer-ready level. */
        if (s->count == 4 || s->tx) {
            return MEMTX_ACCESS_ERROR;
        }
        s->words[s->count++] = value;
    } else if (addr == 8 && attrs.requester_id == 3) {
        unsigned available = s->tx ? 4 - s->count : s->count;
        if (s->offered + s->active >= available ||
            !rp2350_dma_request_offer(s->dma, s->tx ? 0 : 4, s->generation)) {
            return MEMTX_ACCESS_ERROR;
        }
        s->offered++;
    } else if (addr == 12 && attrs.requester_id == 3) {
        rp2350_dma_request_invalidated(s->dma, s->tx ? 0 : 4, s->generation);
    } else if (addr == 16 && attrs.requester_id == 3) {
        s->deny = value;
    } else if (addr == 20 && attrs.requester_id == 3) {
        rp2350_dma_request_set_access(s->dma, s->tx ? 0 : 4, value);
    } else {
        return MEMTX_DECODE_ERROR;
    }
    return MEMTX_OK;
}

static const MemoryRegionOps fixture_mmio = {
    .read_with_attrs = fixture_read, .write_with_attrs = fixture_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void fixture_realize(DeviceState *dev, Error **errp)
{
    DREQFixture *s = DREQ_FIXTURE(dev);
    if (!qtest_enabled() || !s->dma ||
        !rp2350_dma_register_request(s->dma, s->tx ? 0 : 4,
                                     s->tx ? 0x5f001000 : 0x5f000000,
                                     s->tx, &fixture_ops, s)) {
        error_setg(errp, "DREQ fixture requires qtest and exclusive DMA link");
        return;
    }
    rp2350_dma_request_set_access(s->dma, s->tx ? 0 : 4, 0xff);
}

static void fixture_init(Object *obj)
{
    DREQFixture *s = DREQ_FIXTURE(obj);
    memory_region_init_io(&s->mmio, obj, &fixture_mmio, s, TYPE_DREQ_FIXTURE, 64);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
}

static const Property fixture_props[] = {
    DEFINE_PROP_LINK("dma", DREQFixture, dma, TYPE_DEVICE, DeviceState *),
    DEFINE_PROP_BOOL("tx", DREQFixture, tx, false),
};

static void fixture_class(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    dc->realize = fixture_realize;
    dc->user_creatable = false;
    device_class_set_props(dc, fixture_props);
}

static const TypeInfo fixture_type = {
    .name = TYPE_DREQ_FIXTURE, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(DREQFixture), .instance_init = fixture_init,
    .class_init = fixture_class,
};
static void fixture_register(void)
{
    type_register_static(&fixture_type);
}
type_init(fixture_register)
