/*
 * RP2350 functional DMA: finite, permanent or fractional-timer requests.
 * Contract: pinned datasheet release8 section12.6 and SDK dma.h.
 * One read/write pair per virtual clock event, not a physical bus pipeline.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/host-utils.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/resettable.h"
#include "hw/dma/rp2350-dma.h"
#include "migration/vmstate.h"
#include "system/system.h"
#include "trace.h"

#define TYPE_RP2350_DMA "rp2350-dma"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350DMA, RP2350_DMA)

#define DMA_BUSY (1u << 26)
#define DMA_ERRORS (3u << 29)
#define DMA_CTRL_MASK 0x03ffffff

typedef struct RP2350DMAChannel {
    uint32_t read, write, reload, count, ctrl, errors;
    uint8_t security, credits;
    bool busy;
} RP2350DMAChannel;

typedef struct RP2350DMARequest {
    const RP2350DMARequestOps *ops;
    void *opaque;
    uint32_t address;
    int channel;
    uint64_t generation, token;
    MemTxAttrs attrs;
    uint8_t access;
    bool tx, active, accessed, blocked, callback;
} RP2350DMARequest;

struct RP2350DMA {
    SysBusDevice parent;
    MemoryRegion mmio, *downstream;
    AddressSpace bus;
    Clock *clk;
    QEMUTimer *timer;
    qemu_irq irq[4];
    RP2350DMAChannel channel[16];
    RP2350DMARequest request[24];
    uint16_t intr, inte[4], intf[4];
    uint8_t irq_security[4];
    uint32_t mpu_ctrl, bar[8], lar[8];
    uint32_t pacing[4], phase[4], misc_security;
    uint32_t sniff_data;
    int64_t pacing_epoch;
    uint64_t pacing_ticks;
    unsigned next;
    uint64_t generation;
    bool held_reset;
    bool quick_mode;
    bool rebind_clears_dreq;
    uint64_t rebind_clears; /* Host observation: conventions applied. */
    int64_t quick_next_ns; /* Survives guest resets: bounded same-time work. */
    /* Observation identities survive guest resets; never drive DMA behavior. */
    uint64_t trace_sequence, trace_issue;
    bool trace_irq_level[4];
    Notifier trace_exit;
};

static unsigned dma_level(MemTxAttrs attrs)
{
    return (attrs.secure ? 2 : 0) | !attrs.user;
}

static uint16_t dma_visible(RP2350DMA *s, unsigned level)
{
    uint16_t mask = 0;

    for (unsigned i = 0; i < 16; i++) {
        if ((s->channel[i].security & 3) <= level) {
            mask |= 1u << i;
        }
    }
    return mask;
}

static uint16_t dma_irq_status(RP2350DMA *s, unsigned irq)
{
    return ((s->intr & s->inte[irq]) | s->intf[irq]) &
           dma_visible(s, s->irq_security[irq]);
}

static void dma_irqs(RP2350DMA *s)
{
    for (unsigned i = 0; i < 4; i++) {
        bool level = !!dma_irq_status(s, i);

        if (s->trace_irq_level[i] != level) {
            s->trace_irq_level[i] = level;
            trace_rp2350_profile_irq(i, level);
        }
        qemu_set_irq(s->irq[i], level);
    }
}

static unsigned dma_treq(RP2350DMAChannel *c)
{
    return (c->ctrl >> 17) & 63;
}

static bool dma_timer_visible(RP2350DMA *s, RP2350DMAChannel *c)
{
    unsigned treq = dma_treq(c);

    return treq >= 59 && treq <= 62 && (c->security & 3) >=
           ((s->misc_security >> (2 + 2 * (treq - 59))) & 3);
}

static RP2350DMARequest *dma_request(RP2350DMA *s, unsigned channel)
{
    unsigned treq = dma_treq(&s->channel[channel]);
    RP2350DMARequest *r = treq < 24 ? &s->request[treq] : NULL;

    return r && r->ops && r->channel == channel ? r : NULL;
}

static bool dma_request_connected(RP2350DMAChannel *c, RP2350DMARequest *r)
{
    unsigned effective = r->access & 15;

    if (!(effective & 8)) {
        effective &= ~4u;
    }
    if (!(effective & 2)) {
        effective &= ~1u;
    }
    return effective && (c->security & 3) >= ctz32(effective);
}

/* Lazy elapsed-cycle accounting also accumulates credits while idle/paused. */
static void dma_pacing_sync(RP2350DMA *s)
{
    uint64_t elapsed = clock_ns_to_ticks(s->clk,
        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->pacing_epoch);
    uint64_t ticks = elapsed - s->pacing_ticks;
    unsigned pulses[4] = { 0 };

    s->pacing_ticks = elapsed;
    if (s->held_reset || !ticks) {
        return;
    }
    for (unsigned i = 0; i < 4; i++) {
        unsigned x = s->pacing[i] >> 16, y = s->pacing[i] & 0xffff;

        if (!x) {
            continue;
        }
        if (x >= y) {
            pulses[i] = MIN(ticks, 63);
        } else {
            uint64_t tail = (ticks % y) * x + s->phase[i];
            uint64_t whole = MIN(ticks / y, 63) * x;

            s->phase[i] = tail % y;
            pulses[i] = MIN(whole + tail / y, 63);
        }
    }
    for (unsigned i = 0; i < 16; i++) {
        RP2350DMAChannel *c = &s->channel[i];

        if (dma_timer_visible(s, c)) {
            c->credits = MIN(63, c->credits + pulses[dma_treq(c) - 59]);
        }
    }
}

static void dma_schedule(RP2350DMA *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t deadline = INT64_MAX;

    timer_del(s->timer);
    if (s->held_reset || !clock_get(s->clk) ||
        (s->quick_mode && now == INT64_MAX)) {
        return;
    }
    for (unsigned i = 0; i < 16; i++) {
        RP2350DMAChannel *c = &s->channel[i];
        RP2350DMARequest *r = dma_request(s, i);
        bool requested = dma_treq(c) == 63 ||
            (r && !r->blocked && dma_request_connected(c, r) && c->credits) ||
            (dma_timer_visible(s, c) &&
             (c->credits || (s->pacing[dma_treq(c) - 59] >> 16)));

        if (c->busy && (c->ctrl & 1) && requested) {
            bool ready = dma_treq(c) == 63 || c->credits;
            int64_t when = s->quick_mode && ready ?
                MAX(now, s->quick_next_ns) :
                now + clock_ticks_to_ns(s->clk, 1) + 1;

            deadline = MIN(deadline, when);
        }
    }
    if (deadline != INT64_MAX) {
        timer_mod(s->timer, deadline);
    }
}

bool rp2350_dma_register_request(DeviceState *dev, unsigned source,
                                 uint32_t address, bool tx,
                                 const RP2350DMARequestOps *ops, void *opaque)
{
    RP2350DMA *s = RP2350_DMA(dev);

    if (source >= 24 || (address & 3) || s->request[source].ops ||
        !ops || !ops->bind || !ops->issue || !ops->end_issue ||
        !ops->reconcile || !ops->reset) {
        return false;
    }
    s->request[source] = (RP2350DMARequest) {
        .ops = ops, .opaque = opaque, .address = address, .tx = tx,
        .channel = -1, .generation = 1,
    };
    return true;
}

void rp2350_dma_request_set_access(DeviceState *dev, unsigned source,
                                  uint8_t access)
{
    RP2350DMA *s = RP2350_DMA(dev);

    assert(source < 24 && s->request[source].ops);
    s->request[source].access = access;
    dma_schedule(s);
}

bool rp2350_dma_request_offer(DeviceState *dev, unsigned source,
                              uint64_t generation)
{
    RP2350DMA *s = RP2350_DMA(dev);
    RP2350DMARequest *r = source < 24 ? &s->request[source] : NULL;

    if (!r || !r->ops || r->channel < 0 || r->blocked || r->callback ||
        generation != r->generation || s->held_reset ||
        !dma_request_connected(&s->channel[r->channel], r) ||
        s->channel[r->channel].credits == 63) {
        return false;
    }
    s->channel[r->channel].credits++;
    dma_schedule(s);
    return true;
}

bool rp2350_dma_request_access(DeviceState *dev, unsigned source,
                               uint64_t generation, uint64_t token,
                               MemTxAttrs attrs)
{
    RP2350DMA *s = RP2350_DMA(dev);
    RP2350DMARequest *r = source < 24 ? &s->request[source] : NULL;

    if (!r || !r->active || r->accessed || r->blocked ||
        r->generation != generation || r->token != token ||
        attrs.unspecified || attrs.requester_id != 2 || attrs.fetch ||
        attrs.secure != r->attrs.secure || attrs.user != r->attrs.user) {
        return false;
    }
    r->accessed = true;
    return true;
}

void rp2350_dma_request_invalidated(DeviceState *dev, unsigned source,
                                   uint64_t generation)
{
    RP2350DMA *s = RP2350_DMA(dev);
    RP2350DMARequest *r = source < 24 ? &s->request[source] : NULL;

    if (r && r->ops && generation == r->generation && r->channel >= 0 &&
        (s->channel[r->channel].credits || r->active)) {
        r->blocked = true;
        dma_schedule(s);
    }
}

static void dma_clock(void *opaque, ClockEvent event)
{
    RP2350DMA *s = opaque;

    if (event == ClockPreUpdate) {
        dma_pacing_sync(s);
        s->pacing_epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        s->pacing_ticks = 0;
    } else {
        dma_schedule(s);
    }
}

static bool dma_mpu(RP2350DMA *s, uint32_t address, unsigned level)
{
    uint32_t policy = s->mpu_ctrl;

    address &= ~31u;
    for (unsigned i = 0; i < 8; i++) {
        if ((s->lar[i] & 1) && address >= s->bar[i] &&
            address <= (s->lar[i] & ~31u)) {
            policy = s->lar[i];
            break;
        }
    }
    return level >= ((policy >> 1) & 3);
}

static uint32_t dma_advance(uint32_t address, unsigned bits, unsigned size,
                            unsigned ring)
{
    int step = bits == 3 ? -(int)size : bits == 2 ? 2 * size :
               bits == 1 ? size : 0;
    uint32_t next = address + step;
    uint32_t mask = (1u << ring) - 1;

    return ring ? (address & ~mask) | (next & mask) : next;
}

static bool dma_supported(RP2350DMA *s, uint32_t ctrl)
{
    unsigned treq = (ctrl >> 17) & 63;

    /* External producers are opt-in; ordinary aligned32 only. */
    return !(ctrl & ((1u << 25) | 2)) && ((ctrl >> 2) & 3) < 3 &&
           (treq >= 59 || (treq < 24 && s->request[treq].ops &&
                           ((ctrl >> 2) & 3) == 2));
}

static bool dma_select_request(RP2350DMA *s, unsigned n, uint32_t ctrl)
{
    RP2350DMARequest *old = dma_request(s, n);
    unsigned treq = (ctrl >> 17) & 63;
    RP2350DMARequest *r = treq < 24 && s->request[treq].ops &&
                         ((ctrl >> 2) & 3) == 2 ?
                         &s->request[treq] : NULL;

    /*
     * Opt-in convention, not silicon authority: a CTRL write that changes a
     * quiescent channel's request clears its DREQ counter as a DBG_CTDREQ
     * write would. The datasheet does not say what happens to outstanding
     * credits on a TREQ_SEL change, so the default refuses the rebind below.
     */
    if (s->rebind_clears_dreq && old && old != r && !old->active &&
        s->channel[n].credits) {
        old->callback = true;
        bool accepted = old->ops->reconcile(old->opaque, old->generation, 0);
        old->callback = false;
        if (accepted) {
            s->channel[n].credits = 0;
            s->rebind_clears++;
        }
    }
    if ((old && old != r && (old->active || s->channel[n].credits)) ||
        (r && ((r->blocked && r != old) ||
               (r->channel >= 0 && r->channel != n)))) {
        trace_rp2350_profile_refused(n, dma_treq(&s->channel[n]), treq,
                                     s->channel[n].credits,
                                     qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        return false;
    }
    if (old && old != r) {
        old->channel = -1;
        old->generation++;
        old->callback = true;
        old->ops->bind(old->opaque, -1, old->generation);
        old->callback = false;
    }
    if (r && r->channel < 0) {
        r->channel = n;
        r->generation++;
        r->callback = true;
        r->ops->bind(r->opaque, n, r->generation);
        r->callback = false;
    }
    return true;
}

static void dma_trigger(RP2350DMA *s, unsigned n)
{
    RP2350DMAChannel *c = &s->channel[n];

    if (c->busy || !(c->ctrl & 1) || c->errors) {
        return;
    }
    c->count = c->reload;
    c->busy = c->count != 0;
    trace_rp2350_profile_dma("start", n, dma_treq(c), c->count, c->errors);
    if (!c->busy && !(c->ctrl & (1u << 23))) {
        s->intr |= 1u << n;
    }
}

static bool dma_beat(RP2350DMA *s)
{
    bool progressed = false;

    for (unsigned i = 0; i < 16; i++) {
        unsigned n = (s->next + i) % 16;
        RP2350DMAChannel *c = &s->channel[n];
        unsigned level = c->security & 3;
        unsigned size = 1u << ((c->ctrl >> 2) & 3);
        unsigned ring = (c->ctrl >> 8) & 15;
        uint8_t data[4];
        uint64_t generation = s->generation;
        RP2350DMARequest *r = dma_request(s, n);
        uint64_t request_generation = r ? r->generation : 0;
        MemTxAttrs attrs = { .secure = !!(level & 2), .user = !(level & 1),
                             .requester_id = 2 };
        MemTxResult result;
        uint64_t issue;
        uint32_t read_address, write_address;

        if (!c->busy || !(c->ctrl & 1)) {
            continue;
        }
        if (dma_treq(c) != 63) {
            if (!c->credits || (r ? r->blocked || !dma_request_connected(c, r) :
                                    !dma_timer_visible(s, c))) {
                continue;
            }
            c->credits--;
            if (r) {
                if (size != 4 || (r->tx ? c->write : c->read) != r->address) {
                    c->credits++;
                    r->blocked = true; /* Outside the registered FIFO profile. */
                    continue;
                }
                r->attrs = attrs;
                r->accessed = false;
                r->active = true;
                r->token++;
                if (!r->ops->issue(r->opaque, r->generation, r->token, attrs)) {
                    c->credits++;
                    r->active = false;
                    r->blocked = true; /* Entitlement disagreement, not data. */
                    continue;
                }
            }
        }
        progressed = true;
        s->next = (n + 1) % 16;
        issue = ++s->trace_issue;
        read_address = c->read;
        write_address = c->write;
        s->trace_sequence++;
        trace_rp2350_dma_issue(s->trace_sequence, issue, n, dma_treq(c),
            request_generation, r ? r->token : 0, read_address, write_address,
            size, (attrs.requester_id << 2) | (attrs.secure << 1) | attrs.user);
        /* Unaligned hardware data is unspecified; never cross a boundary. */
        if ((c->read | c->write) & (size - 1)) {
            c->errors |= 1u << 30;
        } else if (!dma_mpu(s, c->read, level)) {
            c->errors |= 1u << 30;
        } else {
            /* Failed reads must not expose uninitialized trace bytes. */
            memset(data, 0, sizeof(data));
            result = address_space_read(&s->bus, c->read, attrs, data, size);
            s->trace_sequence++;
            trace_rp2350_dma_bus(s->trace_sequence, issue, false,
                read_address, size, ldl_le_p(data), result, r && r->accessed);
            if (result != MEMTX_OK || (r && !r->tx && !r->accessed)) {
                c->errors |= 1u << 30;
            } else if (!dma_mpu(s, c->write, level)) {
                c->errors |= 1u << 29;
            } else {
                if (c->ctrl & (1u << 24)) {
                    for (unsigned j = 0; j < size / 2; j++) {
                        uint8_t swap = data[j];

                        data[j] = data[size - j - 1];
                        data[size - j - 1] = swap;
                    }
                }
                result = address_space_write(&s->bus, c->write, attrs,
                                               data, size);
                /*
                 * Record even a write which reset/aborted DMA, before the
                 * producer check can replace the actual bus result.
                 */
                s->trace_sequence++;
                trace_rp2350_dma_bus(s->trace_sequence, issue, true,
                    write_address, size, ldl_le_p(data), result,
                    r && r->accessed);
                if (r && r->tx && !r->accessed) {
                    result = MEMTX_ACCESS_ERROR;
                }
                /* A transfer may reset or abort the DMA itself. */
                if (generation != s->generation || !c->busy) {
                    s->trace_sequence++;
                    trace_rp2350_dma_end(s->trace_sequence, issue,
                                         c->errors, true);
                    if (r && r->generation == request_generation && r->active) {
                        r->ops->end_issue(r->opaque, request_generation,
                                          r->token);
                        r->active = false;
                    }
                    break;
                }
                if (result != MEMTX_OK) {
                    c->errors |= 1u << 29;
                }
            }
        }
        if (r) {
            r->ops->end_issue(r->opaque, request_generation, r->token);
            r->active = false;
        }
        s->trace_sequence++;
        trace_rp2350_dma_end(s->trace_sequence, issue, c->errors, false);
        c->read = dma_advance(c->read, (c->ctrl >> 4) & 3, size,
                              c->ctrl & (1u << 12) ? 0 : ring);
        c->write = dma_advance(c->write, (c->ctrl >> 6) & 3, size,
                               c->ctrl & (1u << 12) ? ring : 0);
        if (c->errors) {
            trace_rp2350_profile_dma("error", n, dma_treq(c), c->count,
                                     c->errors);
            c->busy = false;
            s->intr |= 1u << n;
        } else if (!--c->count) {
            unsigned chain = (c->ctrl >> 13) & 15;

            trace_rp2350_profile_dma("done", n, dma_treq(c), 0, 0);
            c->busy = false;
            if (!(c->ctrl & (1u << 23))) {
                s->intr |= 1u << n;
            }
            if (chain != n && (s->channel[chain].security & 3) <= level) {
                dma_trigger(s, chain);
            }
        }
        break;
    }
    dma_irqs(s);
    return progressed;
}

static void dma_tick(void *opaque)
{
    RP2350DMA *s = opaque;
    unsigned budget = s->quick_mode ? 64 : 1;

    dma_pacing_sync(s);
    if (s->quick_mode) {
        /*
         * Reserve a strictly future continuation before checked MMIO can
         * reenter/reset/retrigger DMA. Never an unbounded zero-time chain.
         */
        s->quick_next_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1;
    }
    for (unsigned i = 0; i < budget; i++) {
        if (s->held_reset || !clock_get(s->clk) || !dma_beat(s)) {
            break;
        }
    }
    dma_schedule(s);
}

/* Table1253 maps the four channel aliases onto the same live registers. */
static unsigned dma_reg(hwaddr offset)
{
    static const uint8_t registers[4][4] = {
        { 0, 1, 2, 3 }, { 3, 0, 1, 2 },
        { 3, 2, 0, 1 }, { 3, 1, 2, 0 },
    };

    return registers[(offset >> 4) & 3][(offset >> 2) & 3];
}

/* Section2.1.3 native storage updates, not a bus read/modify/write. Readback
 * may be filtered, or (TRANS_COUNT) expose a different register entirely. */
static uint32_t dma_atomic(uint32_t old, uint32_t data, unsigned alias)
{
    return alias == 0 ? data : alias == 1 ? old ^ data :
           alias == 2 ? old | data : old & ~data;
}

static MemTxResult dma_read(void *opaque, hwaddr offset, uint64_t *data,
                            unsigned size, MemTxAttrs attrs)
{
    RP2350DMA *s = opaque;
    unsigned level = dma_level(attrs), n;

    if (s->held_reset || offset >= 0x4000) {
        return MEMTX_DECODE_ERROR;
    }
    offset &= 0xfff;
    dma_pacing_sync(s);
    if (offset < 0x400) {
        RP2350DMAChannel *c = &s->channel[offset / 64];

        if (level < (c->security & 3)) {
            return MEMTX_ACCESS_ERROR;
        }
        switch (dma_reg(offset)) {
        case 0: *data = c->read; break;
        case 1: *data = c->write; break;
        case 2: *data = c->count; break;
        case 3:
            *data = c->ctrl | c->errors | (c->errors ? 1u << 31 : 0) |
                    (c->busy ? DMA_BUSY : 0);
            break;
        }
    } else if (offset == 0x400) {
        *data = s->intr & dma_visible(s, level);
    } else if (offset < 0x440 && (offset & 15)) {
        n = (offset - 0x400) / 16;
        if (level < s->irq_security[n]) {
            return MEMTX_ACCESS_ERROR;
        }
        *data = (offset & 15) == 4 ? s->inte[n] :
                (offset & 15) == 8 ? s->intf[n] &
                dma_visible(s, s->irq_security[n]) : dma_irq_status(s, n);
    } else if (offset >= 0x440 && offset < 0x450) {
        n = (offset - 0x440) / 4;
        if (level < ((s->misc_security >> (2 + 2 * n)) & 3)) {
            return MEMTX_ACCESS_ERROR;
        }
        *data = s->pacing[n];
    } else if (offset == 0x450 || offset == 0x464) {
        *data = 0; /* No pending triggers or in-flight abort pipeline. */
    } else if (offset == 0x454 || offset == 0x458) {
        if (level < (s->misc_security & 3)) {
            return MEMTX_ACCESS_ERROR;
        }
        *data = offset == 0x454 ? 0 : s->sniff_data;
    } else if (offset == 0x468) {
        *data = 16;
    } else if (offset >= 0x480 && offset < 0x4c0) {
        *data = s->channel[(offset - 0x480) / 4].security;
    } else if (offset >= 0x4c0 && offset < 0x4d0) {
        *data = s->irq_security[(offset - 0x4c0) / 4];
    } else if (offset == 0x4d0) {
        *data = s->misc_security;
    } else if (offset >= 0x500 && offset <= 0x540) {
        if (attrs.user) {
            return MEMTX_ACCESS_ERROR;
        }
        if (offset == 0x500) {
            *data = s->mpu_ctrl;
        } else {
            n = (offset - 0x504) / 8;
            uint32_t visible = attrs.secure ? ~0u :
                (s->lar[n] & 4) || (s->mpu_ctrl & 8) ? 7 : ~0u;

            *data = ((offset & 4) ? s->bar[n] : s->lar[n]) & visible;
        }
    } else if (offset >= 0x800 && offset < 0xc00 && (offset & 63) <= 4) {
        n = (offset - 0x800) / 64;
        if (level < (s->channel[n].security & 3)) {
            return MEMTX_ACCESS_ERROR;
        }
        *data = (offset & 4) ? s->channel[n].reload : s->channel[n].credits;
    } else {
        return MEMTX_DECODE_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult dma_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size, MemTxAttrs attrs)
{
    RP2350DMA *s = opaque;
    uint32_t data = value;
    unsigned level = dma_level(attrs), n;
    unsigned alias = offset >> 12;

    if (s->held_reset || offset >= 0x4000) {
        return MEMTX_DECODE_ERROR;
    }
    offset &= 0xfff;
    dma_pacing_sync(s);
    if (offset < 0x400) {
        RP2350DMAChannel *c = &s->channel[offset / 64];
        unsigned reg = dma_reg(offset);

        if (level < (c->security & 3)) {
            return MEMTX_ACCESS_ERROR;
        }
        /* Native RW storage is specified separately from WC error bits and
         * nonzero/null trigger strobes. Do not guess their composition with
         * XOR/SET/CLR or synthesize a write from status/readback bits. */
        if (alias && ((offset & 15) == 12 ||
                      (reg == 3 && (data & DMA_ERRORS)))) {
            return MEMTX_DECODE_ERROR;
        }
        uint32_t old = reg == 0 ? c->read : reg == 1 ? c->write :
                       reg == 2 ? c->reload : c->ctrl;

        data = dma_atomic(old, data, alias);
        /* Table1258 count writes change only the next sequence's reload.
         * Other live reconfiguration remains pause/resume/error W1C only.
         */
        if (c->busy && reg != 2 && (reg != 3 ||
            ((data ^ c->ctrl) & (DMA_CTRL_MASK & ~1u)))) {
            return MEMTX_DECODE_ERROR;
        }
        if ((reg == 2 && (data >> 28)) ||
            (reg == 3 && (data & 1) && !dma_supported(s, data))) {
            return MEMTX_DECODE_ERROR;
        }
        if (reg == 3 && !dma_select_request(s, offset / 64, data)) {
            return MEMTX_DECODE_ERROR;
        }
        switch (reg) {
        case 0: c->read = data; break;
        case 1: c->write = data; break;
        case 2: c->reload = data; break;
        case 3:
            if ((data ^ c->ctrl) & 0x007e0000) {
                c->credits = 0;
            }
            c->ctrl = data & DMA_CTRL_MASK;
            c->errors &= ~(data & DMA_ERRORS);
            break;
        }
        c->security |= 4;
        if ((offset & 15) == 12) {
            if (data) {
                dma_trigger(s, offset / 64);
            } else if (c->ctrl & (1u << 23)) {
                s->intr |= 1u << (offset / 64);
            }
        }
    } else if (offset == 0x400) {
        if (alias) {
            return MEMTX_DECODE_ERROR; /* WC/atomic composition unqualified. */
        }
        s->intr &= ~(data & dma_visible(s, level));
    } else if (offset < 0x440 && (offset & 15)) {
        n = (offset - 0x400) / 16;
        if (level < s->irq_security[n]) {
            return MEMTX_ACCESS_ERROR;
        }
        if ((offset & 15) == 4) {
            s->inte[n] = dma_atomic(s->inte[n], data, alias);
        } else if ((offset & 15) == 8) {
            uint16_t mask = dma_visible(s, s->irq_security[n]);

            data = dma_atomic(s->intf[n], data, alias);
            s->intf[n] = (s->intf[n] & ~mask) | (data & mask);
        } else {
            if (alias) {
                return MEMTX_DECODE_ERROR; /* Filtered WC is not RW storage. */
            }
            s->intr &= ~(data & dma_visible(s, s->irq_security[n]));
        }
    } else if (offset >= 0x440 && offset < 0x450) {
        n = (offset - 0x440) / 4;
        if (level < ((s->misc_security >> (2 + 2 * n)) & 3)) {
            return MEMTX_ACCESS_ERROR;
        }
        data = dma_atomic(s->pacing[n], data, alias);
        /* No invented semantics for a nonzero dividend with zero divisor. */
        if ((data >> 16) && !(data & 0xffff)) {
            return MEMTX_DECODE_ERROR;
        }
        s->pacing[n] = data;
        s->phase[n] = 0;
    } else if (offset == 0x450 || offset == 0x464) {
        if (alias) {
            return MEMTX_DECODE_ERROR; /* Trigger/SC, not stored bitmap RMW. */
        }
        data &= dma_visible(s, level);
        for (n = 0; n < 16; n++) {
            if (!(data & (1u << n))) {
                continue;
            }
            if (offset == 0x450) {
                dma_trigger(s, n);
            } else {
                RP2350DMAChannel *c = &s->channel[n];

                trace_rp2350_profile_dma("abort", n, dma_treq(c), c->count,
                                         c->errors);
                c->busy = false;
                c->count = 0;
            }
        }
    } else if (offset == 0x454 || offset == 0x458) {
        if (level < (s->misc_security & 3)) {
            return MEMTX_ACCESS_ERROR;
        }
        if (offset == 0x454) {
            /* Disabled reset configuration only; no checksum engine or
             * transformed DATA reads. Refuse changes before any mutation.
             */
            if (dma_atomic(0, data, alias)) {
                return MEMTX_DECODE_ERROR;
            }
        } else {
            s->sniff_data = dma_atomic(s->sniff_data, data, alias);
        }
    } else if (offset >= 0x480 && offset < 0x4d0) {
        uint8_t *security = offset < 0x4c0 ?
            &s->channel[(offset - 0x480) / 4].security :
            &s->irq_security[(offset - 0x4c0) / 4];

        if (attrs.user) {
            return MEMTX_ACCESS_ERROR;
        }
        if (alias && !attrs.secure) {
            return MEMTX_ACCESS_ERROR; /* NSP SECCFG authority remains held. */
        }
        if (!(*security & 4)) {
            if (attrs.secure) {
                data = dma_atomic(*security, data, alias);
                *security = data & (offset < 0x4c0 ? 7 : 3);
            } else if (!(*security & 2)) {
                *security = (*security & ~1) | (data & 1);
            }
        }
    } else if (offset == 0x4d0) {
        /* Lower-context SECCFG_MISC writes are not qualified in this subset. */
        if (!attrs.secure || attrs.user) {
            return MEMTX_ACCESS_ERROR;
        }
        data = dma_atomic(s->misc_security, data, alias);
        if ((data & 3) != 3) { /* Sniffer configuration remains unsupported. */
            return MEMTX_DECODE_ERROR;
        }
        s->misc_security = data & 0x3ff;
    } else if (offset >= 0x500 && offset <= 0x540) {
        if (attrs.user) {
            return MEMTX_ACCESS_ERROR;
        }
        if (offset == 0x500) {
            if (attrs.secure) {
                s->mpu_ctrl = dma_atomic(s->mpu_ctrl, data, alias) & 14;
            }
        } else {
            n = (offset - 0x504) / 8;
            if (attrs.secure) {
                if (offset & 4) {
                    s->bar[n] = dma_atomic(s->bar[n], data, alias) & ~31u;
                } else {
                    s->lar[n] = dma_atomic(s->lar[n], data, alias) & 0xffffffe7;
                }
            } else if (!(offset & 4) && !(s->lar[n] & 4)) {
                data = dma_atomic(s->lar[n], data, alias);
                s->lar[n] = (s->lar[n] & ~2u) | (data & 2);
            }
        }
    } else if (offset >= 0x800 && offset < 0xc00 && !(offset & 63)) {
        n = (offset - 0x800) / 64;
        RP2350DMARequest *r = dma_request(s, n);
        if (level < (s->channel[n].security & 3)) {
            return MEMTX_ACCESS_ERROR;
        }
        if (alias) {
            return MEMTX_DECODE_ERROR; /* Any-write clear/handshake, not RW. */
        }
        if (r) {
            if (r->blocked || r->active) {
                return MEMTX_DECODE_ERROR;
            }
            r->callback = true;
            bool accepted = r->ops->reconcile(r->opaque, r->generation, 0);
            r->callback = false;
            if (!accepted) {
                return MEMTX_DECODE_ERROR;
            }
        }
        s->channel[n].credits = 0;
    } else {
        return MEMTX_DECODE_ERROR;
    }
    dma_irqs(s);
    dma_schedule(s);
    return MEMTX_OK;
}

static const MemoryRegionOps dma_ops = {
    .read_with_attrs = dma_read,
    .write_with_attrs = dma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void dma_clear(RP2350DMA *s)
{
    timer_del(s->timer);
    s->generation++;
    for (unsigned i = 0; i < 24; i++) {
        RP2350DMARequest *r = &s->request[i];

        if (r->ops && r->channel >= 0) {
            bool outstanding = r->active || s->channel[r->channel].credits;

            r->callback = true;
            /* Settle the old issue exactly once before producer rebinding.
             * This does not qualify outstanding independent-reset recovery. */
            if (r->active) {
                r->ops->end_issue(r->opaque, r->generation, r->token);
                r->active = false;
            }
            r->ops->reset(r->opaque, r->generation, outstanding);
            r->generation++;
            r->blocked |= outstanding;
            r->active = false;
            r->channel = -1;
            r->ops->bind(r->opaque, -1, r->generation);
            r->callback = false;
        }
    }
    memset(s->channel, 0, sizeof(s->channel));
    for (unsigned i = 0; i < 16; i++) {
        s->channel[i].security = 3;
    }
    memset(s->irq_security, 3, sizeof(s->irq_security));
    memset(s->inte, 0, sizeof(s->inte));
    memset(s->intf, 0, sizeof(s->intf));
    memset(s->bar, 0, sizeof(s->bar));
    memset(s->lar, 0, sizeof(s->lar));
    memset(s->pacing, 0, sizeof(s->pacing));
    memset(s->phase, 0, sizeof(s->phase));
    s->misc_security = 0x3ff;
    s->sniff_data = 0;
    s->pacing_epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->pacing_ticks = 0;
    s->mpu_ctrl = s->intr = s->next = 0;
    dma_irqs(s);
}

static void dma_reset_input(void *opaque, int n, int level)
{
    RP2350DMA *s = opaque;

    if (level && !s->held_reset) {
        dma_clear(s);
    }
    s->held_reset = level;
}

void rp2350_dma_retire_dreq(DeviceState *dev)
{
    RP2350DMA *s = RP2350_DMA(dev);

    /* Drop even a previously detached refusal, keeping registrations and
     * monotonically advancing issue IDs. dma_clear already zeroed credits. */
    for (unsigned i = 0; i < ARRAY_SIZE(s->request); i++) {
        RP2350DMARequest *r = &s->request[i];

        r->blocked = r->accessed = false;
    }
}

static void dma_reset(Object *obj, ResetType type)
{
    dma_clear(RP2350_DMA(obj));
    if (bus_is_in_reset(sysbus_get_default())) {
        rp2350_dma_retire_dreq(DEVICE(obj));
    }
}

static void dma_trace_exit(Notifier *notifier, void *data)
{
    RP2350DMA *s = container_of(notifier, RP2350DMA, trace_exit);

    s->trace_sequence++;
    trace_rp2350_dma_frame(s->trace_sequence, true, s->trace_issue);
}

static void dma_unrealize(DeviceState *dev)
{
    RP2350DMA *s = RP2350_DMA(dev);

    qemu_remove_exit_notifier(&s->trace_exit);
}

static void dma_realize(DeviceState *dev, Error **errp)
{
    RP2350DMA *s = RP2350_DMA(dev);

    if (!s->downstream) {
        error_setg(errp, "rp2350-dma requires checked downstream bus");
        return;
    }
    address_space_init(&s->bus, s->downstream, TYPE_RP2350_DMA);
    s->trace_sequence++;
    trace_rp2350_dma_frame(s->trace_sequence, false, s->trace_issue);
    s->trace_exit.notify = dma_trace_exit;
    qemu_add_exit_notifier(&s->trace_exit);
}

static void dma_init(Object *obj)
{
    RP2350DMA *s = RP2350_DMA(obj);

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, dma_tick, s);
    object_property_add_uint64_ptr(obj, "rebind-clears", &s->rebind_clears,
                                   OBJ_PROP_FLAG_READ);
    s->clk = qdev_init_clock_in(DEVICE(s), "clk", dma_clock, s,
                               ClockPreUpdate | ClockUpdate);
    qdev_init_gpio_in_named(DEVICE(s), dma_reset_input, "reset", 1);
    memory_region_init_io(&s->mmio, obj, &dma_ops, s, TYPE_RP2350_DMA, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    for (unsigned i = 0; i < 4; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[i]);
    }
}

static const Property dma_properties[] = {
    DEFINE_PROP_BOOL("quick-mode", RP2350DMA, quick_mode, false),
    DEFINE_PROP_BOOL("rebind-clears-dreq", RP2350DMA, rebind_clears_dreq, false),
    DEFINE_PROP_LINK("downstream", RP2350DMA, downstream,
                     TYPE_MEMORY_REGION, MemoryRegion *),
};

static const VMStateDescription dma_vmstate = {
    .name = TYPE_RP2350_DMA,
    .unmigratable = 1,
};

static void dma_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = dma_realize;
    dc->unrealize = dma_unrealize;
    dc->vmsd = &dma_vmstate;
    device_class_set_props(dc, dma_properties);
    RESETTABLE_CLASS(oc)->phases.hold = dma_reset;
}

static const TypeInfo dma_info = {
    .name = TYPE_RP2350_DMA,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350DMA),
    .instance_init = dma_init,
    .class_init = dma_class_init,
};

static void dma_register_types(void)
{
    type_register_static(&dma_info);
}

type_init(dma_register_types)
