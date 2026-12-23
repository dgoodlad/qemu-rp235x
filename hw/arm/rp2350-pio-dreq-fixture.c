/* SPDX-License-Identifier: GPL-2.0-or-later */
/* CPU-free scripted request peer. Not the native DMA implementation.
 * Bank controls at 0x11000000 + source*0x100 never transfer data through the
 * producer callbacks: command3 uses the actual address-space FIFO aperture. */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/misc/rp2350-pio.h"
#include "system/address-spaces.h"
#include "qemu/module.h"
#include "rp2350-pio-dreq-fixture.h"

#define TYPE_DREQ_PEER "rp2350-pio-dreq-fixture"
OBJECT_DECLARE_SIMPLE_TYPE(DREQPeer, DREQ_PEER)

typedef struct PeerBank {
    RP2350PIODREQ *producer;
    uint32_t generation, channel, token, attr_bits, result, data;
    uint32_t credits, offers, accesses, invalidations, outstanding;
    uint32_t width, address_offset, attempts, reenter, nested_result;
    bool accept;
} PeerBank;

struct DREQPeer {
    DeviceState parent_obj;
    MemoryRegion controls;
    PeerBank banks[24];
};

static bool peer_offer(DeviceState *dev, unsigned source, uint64_t generation)
{
    PeerBank *b = &DREQ_PEER(dev)->banks[source];

    b->attempts++;
    if (!b->accept || generation != b->generation || b->credits == 63) {
        return false;
    }
    b->credits++;
    b->offers++;
    if (b->reenter == 1) {
        b->reenter = 0;
        b->nested_result = rp2350_pio_request_ops.reconcile(b->producer,
                                                          generation, 0);
    }
    return true;
}

static bool peer_access(DeviceState *dev, unsigned source, uint64_t generation,
                         uint64_t token, MemTxAttrs attrs)
{
    PeerBank *b = &DREQ_PEER(dev)->banks[source];

    if (generation != b->generation || token != b->token) {
        return false;
    }
    b->accesses++;
    return true;
}

static void peer_invalidated(DeviceState *dev, unsigned source,
                              uint64_t generation)
{
    DREQ_PEER(dev)->banks[source].invalidations++;
}

static const RP2350PIODREQSink peer_sink = {
    .offer = peer_offer,
    .access = peer_access,
    .invalidated = peer_invalidated,
};

static unsigned peer_available(RP2350PIODREQ *r)
{
    RP2350PIOSM *sm = &r->pio->sm[r->sm];
    unsigned capacity = sm->shiftctrl & BIT(31) ? 0 :
                        sm->shiftctrl & BIT(30) ? 8 : 4;

    return r->tx ? capacity - sm->tx_count : sm->rx_count;
}

static uint64_t peer_read(void *opaque, hwaddr offset, unsigned size)
{
    PeerBank *b = &DREQ_PEER(opaque)->banks[offset / 0x100];
    RP2350PIODREQ *r = b->producer;
    RP2350PIOSM *sm;
    unsigned reg = offset & 0xff;

    if (!r) {
        return 0;
    }
    sm = &r->pio->sm[r->sm];
    if (reg >= 0x60 && reg < 0x80) {
        unsigned index = (reg - 0x60) / 4;
        unsigned count = r->tx ? sm->tx_count : sm->rx_count;

        return index >= count ? 0 : r->tx ?
            sm->tx[(sm->tx_head + index) & 7] :
            sm->rx[(sm->rx_head + index) & 7];
    }
    switch (reg) {
    case 0: return b->generation;
    case 4: return b->channel;
    case 8: return b->token;
    case 12: return b->attr_bits;
    case 0x14: return b->result;
    case 0x18: return b->data;
    case 0x1c: return b->accept;
    case 0x20: return b->credits;
    case 0x24: return b->offers;
    case 0x28: return b->accesses;
    case 0x2c: return b->invalidations;
    case 0x30: return r->offered;
    case 0x34: return r->issued && !r->accessed;
    case 0x38: return r->bound | r->blocked << 1;
    case 0x3c: return peer_available(r);
    case 0x40: return r->generation;
    case 0x44: return r->issued && !r->accessed ? r->token : 0;
    case 0x48: return r->tx ? sm->tx_count : sm->rx_count;
    case 0x4c: return b->outstanding;
    case 0x50: return b->width;
    case 0x54: return b->address_offset;
    case 0x80: return b->attempts;
    case 0x84: return r->source + 1;
    case 0x88: return b->reenter;
    case 0x8c: return b->nested_result;
    case 0x90: return r->channel;
    }
    return 0;
}

static void peer_command(PeerBank *b, unsigned command)
{
    RP2350PIODREQ *r = b->producer;
    const RP2350DMARequestOps *ops = &rp2350_pio_request_ops;
    MemTxAttrs attrs = {
        .secure = !!(b->attr_bits & 1), .user = !!(b->attr_bits & 2),
        .debug = !!(b->attr_bits & 4),
        .unspecified = !!(b->attr_bits & 8),
        .requester_id = b->attr_bits >> 8,
    };

    switch (command) {
    case 1:
        ops->bind(r, b->channel, b->generation);
        break;
    case 2:
        b->result = b->credits && ops->issue(r, b->generation, b->token, attrs);
        if (b->result) {
            b->credits--;
        }
        break;
    case 3: {
        hwaddr address = 0x50200000 + r->pio->block_index * 0x100000 +
                         (r->tx ? 0x10 : 0x20) + r->sm * 4 + b->address_offset;
        uint8_t bytes[4];

        if (b->width != 1 && b->width != 2 && b->width != 4) {
            b->result = MEMTX_DECODE_ERROR;
            break;
        }
        /* Generation/token are native bracket metadata, not bus attributes.
         * CPU/debug requests deliberately reach the real MMIO deny path. */
        if (attrs.requester_id == 2 && !attrs.debug &&
            (r->generation != b->generation || !r->issued ||
             r->accessed || r->token != b->token)) {
            b->result = 8; /* Stale scripted operation: no bus access. */
            break;
        }
        stl_le_p(bytes, b->data);
        if (r->tx) {
            b->result = address_space_write(&address_space_memory, address,
                                             attrs, bytes, b->width);
        } else {
            b->result = address_space_read(&address_space_memory, address,
                                            attrs, bytes, b->width);
            if (b->result == MEMTX_OK) {
                b->data = ldl_le_p(bytes);
            }
        }
        break;
    }
    case 4: ops->end_issue(r, b->generation, b->token); break;
    case 5:
        b->result = ops->reconcile(r, b->generation, b->outstanding);
        break;
    case 6: ops->reset(r, b->generation, b->outstanding); break;
    case 7: b->credits = 0; break;
    case 8: ops->bind(r, b->channel + 1, b->generation + 1); break;
    case 9:
        ops->end_issue(r, b->generation, b->token);
        ops->reset(r, b->generation, true);
        ops->bind(r, -1, b->generation + 1);
        break;
    }
}

static void peer_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    PeerBank *b = &DREQ_PEER(opaque)->banks[offset / 0x100];

    if (!b->producer) {
        return;
    }
    switch (offset & 0xff) {
    case 0: b->generation = value; break;
    case 4: b->channel = value; break;
    case 8: b->token = value; break;
    case 12: b->attr_bits = value; break;
    case 0x10: peer_command(b, value); break;
    case 0x18: b->data = value; break;
    case 0x1c: b->accept = value; break;
    case 0x4c: b->outstanding = value; break;
    case 0x50: b->width = value; break;
    case 0x54: b->address_offset = value; break;
    case 0x88:
        b->reenter = value;
        /* TESTONLY fault injection: the default QEMU memory guard already
         * blocks this nested access. Disable it solely for the armed test,
         * to discriminate the producer's own reservation claim. */
        b->producer->pio->mmio.disable_reentrancy_guard = value == 2;
        break;
    }
}

static const MemoryRegionOps peer_ops = {
    .read = peer_read, .write = peer_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

void rp2350_pio_dreq_fixture_irq(DeviceState *dev)
{
    DREQPeer *s = DREQ_PEER(dev);
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(s->banks); i++) {
        PeerBank *b = &s->banks[i];

        if (b->reenter == 2) {
            RP2350PIODREQ *r = b->producer;
            hwaddr address = 0x50200000 + r->pio->block_index * 0x100000 +
                             (r->tx ? 0x10 : 0x20) + r->sm * 4;
            uint8_t bytes[4];

            b->reenter = 0;
            stl_le_p(bytes, b->data);
            /* Deliberately bypass peer metadata admission: exercise the real
             * producer MMIO guard from inside its synchronous IRQ callback. */
            b->nested_result = r->tx ?
                address_space_write(&address_space_memory, address,
                                    r->attrs, bytes, 4) :
                address_space_read(&address_space_memory, address,
                                   r->attrs, bytes, 4);
            r->pio->mmio.disable_reentrancy_guard = false;
        }
    }
}

DeviceState *rp2350_pio_dreq_fixture_init(Object *parent, DeviceState **pio,
                                          unsigned count)
{
    DeviceState *dev = qdev_new(TYPE_DREQ_PEER);
    DREQPeer *s = DREQ_PEER(dev);
    unsigned i, j;

    object_property_add_child(parent, "dreq-peer", OBJECT(dev));
    qdev_realize_and_unref(dev, NULL, &error_fatal);
    for (i = 0; i < count; i++) {
        for (j = 0; j < 8; j++) {
            PeerBank *b = &s->banks[8 * i + j];

            b->generation = 7;
            b->attr_bits = 2 << 8;
            b->width = 4;
            b->producer = rp2350_pio_request_attach(RP2350_PIO(pio[i]),
                j % 4, j < 4, dev, &peer_sink);
        }
    }
    memory_region_init_io(&s->controls, OBJECT(dev), &peer_ops, s,
                          "pio-dreq-scripted-peer", 0x1800);
    memory_region_add_subregion(get_system_memory(), 0x11000000, &s->controls);
    return dev;
}

static const TypeInfo peer_info = {
    .name = TYPE_DREQ_PEER,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(DREQPeer),
};

static void peer_register_types(void)
{
    type_register_static(&peer_info);
}
type_init(peer_register_types)
