/*
 * RP2350 PIO, after datasheet release 8 chapter 11. Limits are described in
 * docs/specs/rp2350-pio.rst.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/core/qdev-properties.h"
#include "qapi/error.h"
#include "hw/misc/rp2350-pio.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-clock.h"
#include "qemu/host-utils.h"
#include "qemu/log.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "system/system.h"
#include "trace.h"
#include "exec/icount.h"
#include "hw/core/cpu.h"
#include "system/replay.h"
#include "system/runstate.h"

/* Outside effects of one fabric cycle; a cycle with none is silent. */
#define PIO_EFFECT_PIN  1 /* Pin, output enable or HSTX source level. */
#define PIO_EFFECT_IRQ  2 /* irq_out[] level. */
#define PIO_EFFECT_DREQ 4 /* DMA offer attempt, accepted or refused. */

/* A coalescing predictor's copy: evaluates cycles, never calls out. */
static inline bool pio_is_scratch(RP2350PIO *s)
{
    return s->fabric && s->fabric->scratch;
}

static void G_GNUC_NORETURN pio_coalesce_diverge(RP2350PIOFabric *s,
                                                  const char *what);

/* Skip mode: a deferred cycle reached an outside effect. Stop before it. */
static inline void pio_effect(RP2350PIO *s, uint8_t effect)
{
    if (s->fabric) {
        s->fabric->effects |= effect;
        if (s->fabric->catchup) {
            pio_coalesce_diverge(s->fabric, effect == PIO_EFFECT_PIN ? "pin" :
                                 effect == PIO_EFFECT_IRQ ? "irq" : "dreq");
        }
    }
}

static void pio_enter(RP2350PIO *s, unsigned kind)
{
    if (s->fabric) {
        rp2350_pio_coalesce_enter(s->fabric, kind);
    }
}

static bool pio_fabric_check_clocks(RP2350PIOFabric *s, Error **errp)
{
    unsigned i;

    /* Check only settled wiring, not transient same-BQL propagation order. */
    for (i = 0; i < ARRAY_SIZE(s->clk_pio); i++) {
        if (clock_has_source(s->clk_pio[i]) && clock_get(s->clk_pio[i]) &&
            clock_get(s->clk_pio[i]) != clock_get(s->clk_sys)) {
            error_setg(errp, "PIO%u gate period differs from clk_sys", i);
            return false;
        }
    }
    return true;
}

static bool pio_running(RP2350PIO *s)
{
    return !s->held_reset && (!s->fabric ||
        !clock_has_source(s->fabric->clk_pio[s->block_index]) ||
        clock_get(s->fabric->clk_pio[s->block_index]));
}

static void pio_settle(RP2350PIO *s);
static void pio_wake(RP2350PIO *s);
static void pio_reschedule(RP2350PIO *s, bool wake);

void rp2350_pio_set_security(RP2350PIO *s, bool nonsecure,
                            uint64_t gpio_nonsecure_mask)
{
    assert(bql_locked() && !s->in_edge);
    pio_enter(s, PIO_ENTRY_SECURITY);
    pio_settle(s);
    s->nonsecure = nonsecure;
    s->gpio_nonsecure_mask = gpio_nonsecure_mask;
    pio_wake(s);
}

/* Map little-endian instruction bits onto a wrapping PIO pin range. */
static void pio_pin_write(uint32_t *pins, unsigned base, unsigned count,
                          uint32_t value)
{
    unsigned i;

    for (i = 0; i < count; i++) {
        *pins = deposit32(*pins, (base + i) & 31, 1, (value >> i) & 1);
    }
}

static void pio_sticky_apply(RP2350PIOSM *sm, uint32_t *pins, uint32_t *oe)
{
    uint32_t *target = sm->sticky_pindirs ? oe : pins;

    if (sm->execctrl & BIT(17)) {
        *target = (*target & ~sm->sticky_mask) | sm->sticky_value;
    }
}

static void pio_out_set(RP2350PIOSM *sm, uint16_t ins, uint32_t value,
                        uint32_t *pins, uint32_t *oe)
{
    bool out = (ins >> 13) == 3;
    bool pindirs = extract32(ins, 5, 3) == 4;
    unsigned base = out ? sm->pinctrl & 31 : extract32(sm->pinctrl, 5, 5);
    unsigned count = out ? MIN(32, extract32(sm->pinctrl, 20, 6)) :
                           MIN(5, extract32(sm->pinctrl, 26, 3));
    uint32_t *target = pindirs ? oe : pins;
    uint32_t mask = 0;

    /* Inline enable qualifies extracted OUT data, not pad OE or raw OSR. */
    if (out && (sm->execctrl & BIT(18)) &&
        !(value & BIT(extract32(sm->execctrl, 19, 5)))) {
        sm->sticky_mask = sm->sticky_value = 0;
        return;
    }
    pio_pin_write(target, base, count, value);
    pio_pin_write(&mask, base, count, UINT32_MAX);
    sm->sticky_mask = sm->execctrl & BIT(17) ? mask : 0;
    sm->sticky_value = *target & sm->sticky_mask;
    sm->sticky_pindirs = pindirs;
}

static uint32_t pio_mapped_input(RP2350PIOSM *sm, uint32_t input)
{
    unsigned count = sm->shiftctrl & 31;
    uint32_t mapped = ror32(input, extract32(sm->pinctrl, 15, 5));

    return count ? extract32(mapped, 0, count) : mapped;
}

static unsigned pio_rx_capacity(RP2350PIOSM *sm)
{
    if (sm->shiftctrl & (BIT(14) | BIT(15))) {
        return 0; /* Indexed storage is not an RX queue. */
    }
    return sm->shiftctrl & BIT(30) ? 0 : sm->shiftctrl & BIT(31) ? 8 : 4;
}

static unsigned pio_tx_capacity(RP2350PIOSM *sm)
{
    return sm->shiftctrl & BIT(31) ? 0 : sm->shiftctrl & BIT(30) ? 8 : 4;
}

static unsigned pio_request_available(RP2350PIODREQ *r)
{
    RP2350PIOSM *sm = &r->pio->sm[r->sm];

    if (sm->shiftctrl & (BIT(14) | BIT(15))) {
        return 0; /* Indexed FIFO operation is outside this profile. */
    }
    return r->tx ? pio_tx_capacity(sm) - sm->tx_count : sm->rx_count;
}

static void pio_request_invalidate(RP2350PIODREQ *r)
{
    if (!r->bound) {
        return;
    }
    /* Never silently clear accepted entitlements or in-flight ownership. */
    if (r->offered || r->issued) {
        r->blocked = true;
    }
    r->sink_ops->invalidated(r->sink, r->source, r->generation);
}

static void pio_request_bind(void *opaque, int channel, uint64_t generation)
{
    RP2350PIODREQ *r = opaque;

    pio_enter(r->pio, PIO_ENTRY_DREQ);
    pio_settle(r->pio);
    trace_rp2350_pio_bind(r->pio->block_index, r->source, channel, generation);
    if (r->bound && r->channel == channel && r->generation == generation) {
        return;
    }
    pio_request_invalidate(r);
    if (r->blocked || r->offering || r->accessing) {
        /* Preserve old ownership identity across an excluded rebind. */
        r->blocked = true;
        return;
    }
    /* Native reset settles end_issue(old) before reset(old), then announces
     * bind(-1,new). That announcement is not a selected consumer. */
    r->bound = channel >= 0;
    r->channel = channel;
    r->generation = generation;
    /* Initial/binding reconciliation is a model convention, not wire timing.
     * In particular this callback must not synchronously offer. */
    pio_wake(r->pio);
}

static bool pio_request_issue(void *opaque, uint64_t generation,
                              uint64_t token, MemTxAttrs attrs)
{
    RP2350PIODREQ *r = opaque;

    pio_enter(r->pio, PIO_ENTRY_DREQ);
    if (!r->bound || r->blocked || r->offering || generation != r->generation ||
        r->issued || !r->offered || attrs.unspecified || attrs.debug ||
        attrs.fetch || attrs.memory || attrs.requester_id != 2) {
        return false;
    }
    r->offered--;
    r->issued = true;
    r->accessed = false;
    r->token = token;
    r->attrs = attrs;
    return true;
}

static void pio_request_end_issue(void *opaque, uint64_t generation,
                                  uint64_t token)
{
    RP2350PIODREQ *r = opaque;

    pio_enter(r->pio, PIO_ENTRY_DREQ);
    pio_settle(r->pio);
    if (r->issued && generation == r->generation && token == r->token) {
        if (r->accessing) {
            r->end_pending = true;
            return;
        }
        /* A failed checked access releases only its reservation. Native DMA
         * owns the already-debited credit and its transfer error. */
        r->issued = r->accessed = false;
        pio_wake(r->pio);
    }
}

static bool pio_request_reconcile(void *opaque, uint64_t generation,
                                  unsigned outstanding_issued)
{
    RP2350PIODREQ *r = opaque;

    pio_enter(r->pio, PIO_ENTRY_DREQ);
    pio_settle(r->pio);
    if (!r->bound || r->blocked || r->offering || generation != r->generation ||
        outstanding_issued || r->issued) {
        return false;
    }
    r->offered = 0;
    pio_wake(r->pio);
    return true;
}

static void pio_request_reset(void *opaque, uint64_t old_generation,
                              bool outstanding)
{
    RP2350PIODREQ *r = opaque;

    pio_enter(r->pio, PIO_ENTRY_DREQ);
    if (!r->bound || old_generation != r->generation) {
        return;
    }
    if (outstanding || r->offered || r->issued || r->offering || r->accessing) {
        r->blocked = true;
        return;
    }
    r->bound = false;
}

const RP2350DMARequestOps rp2350_pio_request_ops = {
    .bind = pio_request_bind,
    .issue = pio_request_issue,
    .end_issue = pio_request_end_issue,
    .reconcile = pio_request_reconcile,
    .reset = pio_request_reset,
};

RP2350PIODREQ *rp2350_pio_request_attach(RP2350PIO *s, unsigned sm,
    bool tx, DeviceState *sink, const RP2350PIODREQSink *ops)
{
    RP2350PIODREQ *r;

    assert(sm < 4 && s->block_index < 3);
    r = &s->dreq[(tx ? 0 : 4) + sm];
    assert(!r->sink_ops && ops && ops->offer && ops->access && ops->invalidated);
    *r = (RP2350PIODREQ) {
        .pio = s, .sm = sm, .source = 8 * s->block_index + (tx ? 0 : 4) + sm,
        .tx = tx, .sink = sink, .sink_ops = ops, .channel = -1,
    };
    return r;
}

/* Edge count since the clock epoch, for diagnostics only. */
static uint64_t pio_cycle(RP2350PIO *s, int64_t *epoch)
{
    *epoch = s->fabric ? s->fabric->clock_epoch_ns : s->clock_epoch_ns;
    if (!s->fabric) {
        return s->clock_cycles;
    }
    /* A skip catch-up runs a deferred cycle while a later one is armed. */
    return s->fabric->catchup ? s->fabric->tick_cycle : s->fabric->clock_cycles;
}

static void pio_request_edge(RP2350PIO *s)
{
    unsigned i;
    int64_t epoch;
    uint64_t cycle;

    for (i = 0; i < ARRAY_SIZE(s->dreq); i++) {
        RP2350PIODREQ *r = &s->dreq[i];
        unsigned reserved = r->offered + (r->issued && !r->accessed);

        if (r->bound && !r->blocked && !r->offering && !r->accessing &&
            pio_request_available(r) > reserved) {
            pio_effect(s, PIO_EFFECT_DREQ);
            if (pio_is_scratch(s)) {
                continue;
            }
            /* Reserve before callbacks. Reentrant issue/reconcile is rejected;
             * lifecycle invalidation blocks without relabelling ownership. */
            r->offering = true;
            r->offered++;
            if (!r->sink_ops->offer(r->sink, r->source, r->generation)) {
                r->offered--;
            }
            r->offering = false;
            cycle = pio_cycle(s, &epoch);
            trace_rp2350_pio_offer(s->block_index, r->source, epoch, cycle,
                                   r->offered + (r->issued && !r->accessed) >
                                   reserved);
        }
    }
}

static bool pio_request_admit(RP2350PIODREQ *r, MemTxAttrs attrs,
                              hwaddr offset, unsigned size)
{
    if (!r->bound) {
        return !r->blocked;
    }
    return !r->blocked && r->issued && !r->accessed && size == 4 &&
        !(offset & ~0xffc) && !attrs.unspecified && !attrs.debug && !attrs.fetch &&
        !attrs.memory && attrs.requester_id == 2 &&
        attrs.secure == r->attrs.secure && attrs.user == r->attrs.user &&
        attrs.space == r->attrs.space && attrs.pid == r->attrs.pid &&
        attrs.address_type == r->attrs.address_type &&
        pio_request_available(r) > 0;
}

static bool pio_request_accessed(RP2350PIODREQ *r, MemTxAttrs attrs)
{
    bool accepted = true;

    if (r->accessing) {
        if (!r->sink_ops->access(r->sink, r->source, r->generation,
                                 r->token, attrs)) {
            /* Consumption already happened. Do not duplicate it on retry. */
            r->blocked = true;
            r->sink_ops->invalidated(r->sink, r->source, r->generation);
            accepted = false;
        }
        r->accessing = false;
        if (r->end_pending) {
            r->end_pending = false;
            r->issued = r->accessed = false;
        }
    }
    return accepted;
}

static bool pio_osr_empty(RP2350PIOSM *sm)
{
    unsigned threshold = extract32(sm->shiftctrl, 25, 5);

    return sm->out_count >= (threshold ? threshold : 32);
}

static void pio_pull(RP2350PIOSM *sm)
{
    sm->osr = sm->tx[sm->tx_head];
    sm->tx_head = (sm->tx_head + 1) & 7;
    sm->tx_count--;
    sm->out_count = 0;
}

static void pio_autopull(RP2350PIOSM *sm)
{
    if ((sm->shiftctrl & BIT(17)) && pio_osr_empty(sm) && sm->tx_count) {
        pio_pull(sm);
    }
}

static RP2350PIO *pio_neighbor(RP2350PIO *s, int direction)
{
    return s->fabric ?
        &s->fabric->pio[(s->block_index + 3 + direction) % 3] : NULL;
}

static bool pio_peer_connected(RP2350PIO *s, RP2350PIO *target)
{
    return s->nonsecure == target->nonsecure;
}

static RP2350PIO *pio_irq_target(RP2350PIO *s, RP2350PIOSM *sm,
                                 unsigned field, unsigned *index)
{
    *index = field & 7;
    switch (field >> 3) {
    case 0: return s;
    case 1: return pio_neighbor(s, -1);
    case 2:
        *index = (field & 4) | ((field + (sm - s->sm)) & 3);
        return s;
    case 3: return pio_neighbor(s, 1);
    default:
        g_assert_not_reached();
    }
}

static void pio_irq_commit(RP2350PIO *s)
{
    /* All SMs sample the prior flags; simultaneous set wins over clear. */
    s->irq = (s->irq & ~s->irq_clear) | s->irq_set;
    s->irq_clear = s->irq_set = 0;
}

static uint32_t pio_irq_raw(RP2350PIO *s)
{
    uint32_t raw = s->irq << 8;
    unsigned i;

    for (i = 0; i < 4; i++) {
        raw |= (s->sm[i].rx_count != 0) << i;
        raw |= (s->sm[i].tx_count < pio_tx_capacity(&s->sm[i])) << (4 + i);
    }
    return raw;
}

static bool pio_irq_level(RP2350PIO *s, uint32_t raw, unsigned n)
{
    return (raw & s->inte[n]) | s->intf[n];
}

/* Drive only level changes: receivers latch edges, not repeated levels. */
static void pio_update_irq(RP2350PIO *s)
{
    uint32_t raw = pio_irq_raw(s);
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(s->irq_out); i++) {
        bool level = pio_irq_level(s, raw, i);

        if (level != s->irq_level[i]) {
            s->irq_level[i] = level;
            pio_effect(s, PIO_EFFECT_IRQ);
            if (!pio_is_scratch(s)) {
                qemu_set_irq(s->irq_out[i], level);
            }
        }
    }
}

static uint32_t pio_flevel(RP2350PIO *s)
{
    uint32_t result = 0;
    unsigned n;

    for (n = 0; n < 4; n++) {
        result |= s->sm[n].tx_count << (8 * n);
        result |= s->sm[n].rx_count << (8 * n + 4);
    }
    return result;
}

static bool pio_autopush(RP2350PIO *s, RP2350PIOSM *sm)
{
    if (sm->rx_count == pio_rx_capacity(sm)) {
        s->fdebug |= BIT(sm - s->sm);
        sm->pending_push = true;
        return false;
    }
    sm->rx[(sm->rx_head + sm->rx_count) & 7] = sm->isr;
    sm->rx_count++;
    sm->isr = 0;
    sm->in_count = 0;
    sm->pending_push = false;
    return true;
}

/*
 * Datasheet §11.4 names these encodings Reserved, or their operation
 * undefined, and defines no behaviour. The model stalls on them; say so
 * once per entry, never for a pulse the idle fast path only tries.
 */
static void pio_reserved(RP2350PIO *s, RP2350PIOSM *sm, uint16_t ins,
                         bool entering, const char *what)
{
    if (entering && !s->probing && !pio_is_scratch(s)) {
        qemu_log_mask(LOG_GUEST_ERROR, "rp2350-pio: PIO%u SM%u instruction "
                      "0x%04x: %s; stalling\n", s->block_index,
                      (unsigned)(sm - s->sm), ins, what);
    }
}

/* @forced: @ins came from SMx_INSTR, not from the state machine's program. */
static bool pio_execute(RP2350PIO *s, RP2350PIOSM *sm, uint16_t ins,
                        bool forced, bool entering, uint32_t input,
                        uint32_t *pins, uint32_t *oe, uint8_t *next_pc)
{
    unsigned side_count = MIN(5, extract32(sm->pinctrl, 29, 3));
    unsigned delay_bits = 5 - side_count;
    unsigned side, source, index, dest, value, count, threshold;
    unsigned irq_index;
    RP2350PIO *irq_pio;
    bool complete = false;

    switch (ins >> 13) {
    case 0: /* JMP: decrement even when the old value is zero. */
        switch (extract32(ins, 5, 3)) {
        case 0: complete = true; break;
        case 1: complete = !sm->x; break;
        case 2: complete = sm->x-- != 0; break;
        case 3: complete = !sm->y; break;
        case 4: complete = sm->y-- != 0; break;
        case 5: complete = sm->x != sm->y; break;
        case 6: complete = (input >> extract32(sm->execctrl, 24, 5)) & 1; break;
        case 7:
            threshold = extract32(sm->shiftctrl, 25, 5);
            complete = sm->out_count < (threshold ? threshold : 32);
            break;
        }
        if (complete) {
            *next_pc = ins & 31;
        }
        complete = true;
        break;
    case 1: /* WAIT: level sensitive, no data capture on completion. */
        source = extract32(ins, 5, 2);
        index = ins & 31;
        if (source == 2) {
            irq_pio = pio_irq_target(s, sm, index, &irq_index);
            if (irq_pio) {
                bool connected = pio_peer_connected(s, irq_pio);

                /* Disconnection reads zero, not an absent WAIT target. */
                complete = (connected && ((irq_pio->irq >> irq_index) & 1)) ==
                           extract32(ins, 7, 1);
                if (connected && !irq_pio->held_reset && complete &&
                    (ins & BIT(7))) {
                    irq_pio->irq_clear |= BIT(irq_index);
                }
            }
            break;
        } else if (source == 1) {
            input = pio_mapped_input(sm, input);
        } else if (source == 3 && index < 4) {
            index = (index + extract32(sm->execctrl, 24, 5)) & 31;
        } else if (source != 0) {
            pio_reserved(s, sm, ins, entering, "reserved WAIT JMPPIN index");
            break;
        }
        complete = extract32(input, index, 1) == extract32(ins, 7, 1);
        break;
    case 2: /* IN: shift once, then retain a full-FIFO pending autopush. */
        if (sm->pending_push) {
            complete = pio_autopush(s, sm);
            break;
        }
        source = extract32(ins, 5, 3);
        count = ins & 31;
        count = count ? count : 32;
        switch (source) {
        case 0: value = pio_mapped_input(sm, input); break;
        case 1: value = sm->x; break;
        case 2: value = sm->y; break;
        case 3: value = 0; break;
        case 6: value = sm->isr; break;
        case 7: value = sm->osr; break;
        default:
            /* Reserved sources do not invent a result. */
            pio_reserved(s, sm, ins, entering, "reserved IN source");
            goto in_done;
        }
        value = extract32(value, 0, count);
        if (count == 32) {
            sm->isr = value;
        } else if (sm->shiftctrl & BIT(18)) {
            sm->isr = (sm->isr >> count) | (value << (32 - count));
        } else {
            sm->isr = (sm->isr << count) | value;
        }
        sm->in_count = MIN(32, sm->in_count + count);
        threshold = extract32(sm->shiftctrl, 20, 5);
        threshold = threshold ? threshold : 32;
        complete = !(sm->shiftctrl & BIT(16)) || sm->in_count < threshold ||
                   pio_autopush(s, sm);
in_done:
        break;
    case 3: /* OUT: shift zeroes into OSR, with encoded zero meaning 32. */
        dest = extract32(ins, 5, 3);
        if ((sm->shiftctrl & BIT(17)) && pio_osr_empty(sm)) {
            if (!sm->tx_count) {
                s->fdebug |= BIT(24 + (sm - s->sm));
            }
            pio_autopull(sm);
            break; /* An empty OUT can fill, but cannot shift on that edge. */
        }
        count = ins & 31;
        count = count ? count : 32;
        value = sm->shiftctrl & BIT(19) ? extract32(sm->osr, 0, count) :
                sm->osr >> (32 - count);
        sm->osr = count == 32 ? 0 : sm->shiftctrl & BIT(19) ?
                  sm->osr >> count : sm->osr << count;
        sm->out_count = MIN(32, sm->out_count + count);
        switch (dest) {
        case 0:
        case 4:
            pio_out_set(sm, ins, value, pins, oe);
            break;
        case 1: sm->x = value; break;
        case 2: sm->y = value; break;
        case 5: *next_pc = value & 31; break;
        case 6: sm->isr = value; sm->in_count = count; break;
        case 7:
            sm->exec_instruction = value;
            sm->exec_pending = true;
            break;
        }
        /*
         * A successful OUT can refill on the same edge. Measured: a forced one
         * does not. The state machine's own next cycle refills the OSR, even
         * while its program stalls; a disabled machine leaves it empty.
         */
        if (!forced) {
            pio_autopull(sm);
        }
        complete = true;
        break;
    case 4: /* PUSH/PULL, or RP2350 indexed RX storage copies. */
        if (ins & BIT(4)) {
            if ((ins & 0x60) || (!(ins & BIT(3)) && (ins & 7))) {
                pio_reserved(s, sm, ins, entering,
                             "reserved MOV to/from RX encoding");
                break;
            }
            index = ins & BIT(3) ? ins & 3 : sm->y & 3;
            if (ins & BIT(7)) {
                if (!(sm->shiftctrl & BIT(14))) {
                    pio_reserved(s, sm, ins, entering,
                                 "MOV from RX without FJOIN_RX_GET");
                    break;
                }
                sm->osr = sm->rx[index];
                sm->out_count = 0;
            } else {
                if (!(sm->shiftctrl & BIT(15))) {
                    pio_reserved(s, sm, ins, entering,
                                 "MOV to RX without FJOIN_RX_PUT");
                    break;
                }
                sm->rx[index] = sm->isr;
            }
            complete = true;
            break;
        }
        if (!(ins & BIT(7))) {
            threshold = extract32(sm->shiftctrl, 20, 5);
            threshold = threshold ? threshold : 32;
            if ((ins & BIT(6)) && sm->in_count < threshold) {
                complete = true;
            } else if (!(ins & BIT(5)) &&
                       sm->rx_count == pio_rx_capacity(sm)) {
                s->fdebug |= BIT(sm - s->sm);
                sm->isr = 0;
                /* The counter reset on discard is not modeled. */
                complete = true;
            } else {
                complete = pio_autopush(s, sm);
            }
            break;
        }
        threshold = extract32(sm->shiftctrl, 25, 5);
        threshold = threshold ? threshold : 32;
        if (((ins & BIT(6)) || (sm->shiftctrl & BIT(17))) &&
            sm->out_count < threshold) {
            complete = true;
            break;
        }
        if (sm->tx_count) {
            pio_pull(sm);
        } else if (ins & BIT(5)) {
            s->fdebug |= BIT(24 + (sm - s->sm));
            break;
        } else {
            sm->osr = sm->x;
        }
        sm->out_count = 0;
        complete = true;
        break;
    case 5: /* MOV, including FIFO and local/neighbor IRQ STATUS. */
        dest = extract32(ins, 5, 3);
        if (extract32(ins, 3, 2) == 3) {
            pio_reserved(s, sm, ins, entering, "reserved MOV operation");
            break;
        }
        switch (ins & 7) {
        case 0: value = pio_mapped_input(sm, input); break;
        case 1: value = sm->x; break;
        case 2: value = sm->y; break;
        case 3: value = 0; break;
        case 5:
            threshold = sm->execctrl & 31;
            switch (extract32(sm->execctrl, 5, 2)) {
            case 0:
                if (threshold > pio_tx_capacity(sm)) {
                    pio_reserved(s, sm, ins, entering,
                                 "STATUS_N above the TX FIFO depth");
                    goto mov_done;
                }
                value = sm->tx_count < threshold ? UINT32_MAX : 0;
                break;
            case 1:
                if (threshold > pio_rx_capacity(sm)) {
                    pio_reserved(s, sm, ins, entering,
                                 "STATUS_N above the RX FIFO depth");
                    goto mov_done;
                }
                value = sm->rx_count < threshold ? UINT32_MAX : 0;
                break;
            case 2:
                /* STATUS ranges differ from the instruction REL encoding. */
                irq_pio = threshold < 8 ? s :
                          threshold < 16 ? pio_neighbor(s, -1) :
                          threshold < 24 ? pio_neighbor(s, 1) : NULL;
                if (!irq_pio) {
                    pio_reserved(s, sm, ins, entering,
                                 "reserved STATUS_N IRQ index");
                    goto mov_done;
                }
                irq_index = threshold & 7;
                value = pio_peer_connected(s, irq_pio) &&
                        (irq_pio->irq & BIT(irq_index)) ? UINT32_MAX : 0;
                break;
            default:
                pio_reserved(s, sm, ins, entering, "reserved STATUS_SEL");
                goto mov_done;
            }
            break;
        case 6: value = sm->isr; break;
        case 7: value = sm->osr; break;
        default:
            pio_reserved(s, sm, ins, entering, "reserved MOV source");
            goto mov_done;
        }
        switch (extract32(ins, 3, 2)) {
        case 1: value = ~value; break;
        case 2: value = revbit32(value); break;
        }
        switch (dest) {
        case 0:
        case 3:
            pio_pin_write(dest == 3 ? oe : pins, sm->pinctrl & 31,
                          MIN(32, extract32(sm->pinctrl, 20, 6)), value);
            break;
        case 1: sm->x = value; break;
        case 2: sm->y = value; break;
        case 4:
            sm->exec_instruction = value;
            sm->exec_pending = true;
            break;
        case 5: *next_pc = value & 31; break;
        case 6: sm->isr = value; sm->in_count = 0; break;
        case 7: sm->osr = value; sm->out_count = 0; break;
        }
        complete = true;
mov_done:
        break;
    case 6: /* IRQ set/clear/wait, local, relative and neighbor addressing. */
        irq_pio = pio_irq_target(s, sm, ins & 31, &irq_index);
        if (!irq_pio) {
            break;
        }
        if (ins & BIT(6)) {
            if (pio_peer_connected(s, irq_pio) && !irq_pio->held_reset) {
                irq_pio->irq_clear |= BIT(irq_index);
            }
            complete = true;
        } else if (entering) {
            if (pio_peer_connected(s, irq_pio) && !irq_pio->held_reset) {
                irq_pio->irq_set |= BIT(irq_index);
            }
            complete = !(ins & BIT(5));
        } else {
            complete = !(pio_peer_connected(s, irq_pio) &&
                         (irq_pio->irq & BIT(irq_index)));
        }
        break;
    case 7: /* SET */
        dest = extract32(ins, 5, 3);
        value = ins & 31;
        switch (dest) {
        case 0:
        case 4:
            pio_out_set(sm, ins, value, pins, oe);
            complete = true;
            break;
        case 1: sm->x = value; complete = true; break;
        case 2: sm->y = value; complete = true; break;
        default:
            pio_reserved(s, sm, ins, entering, "reserved SET destination");
            break;
        }
        break;
    default:
        if (entering && !pio_is_scratch(s)) {
            qemu_log_mask(LOG_UNIMP, "rp2350-pio: opcode %u not implemented\n",
                          ins >> 13);
        }
        break;
    }
    /*
     * §11.5.4.2: every non-OUT cycle refills an empty OSR, MOV and PUSH
     * included; a MOV to the OSR has already reset the count. PULL handles
     * its own fence.
     */
    if ((ins >> 13) != 3 &&
        ((ins >> 13) != 4 || !(ins & BIT(7)) || (ins & BIT(4)))) {
        pio_autopull(sm);
    }
    /* Reassert the latest request before this SM's higher-priority side-set. */
    pio_sticky_apply(sm, pins, oe);
    /* Same-SM side-set wins over SET; only issue it on instruction entry. */
    if (entering && side_count) {
        side = extract32(ins, 8 + delay_bits, side_count);
        if (!(sm->execctrl & BIT(30)) || (side & BIT(side_count - 1))) {
            if (sm->execctrl & BIT(30)) {
                side_count--;
            }
            pio_pin_write(sm->execctrl & BIT(29) ? oe : pins,
                          extract32(sm->pinctrl, 10, 5), side_count, side);
        }
    }
    if (!pio_is_scratch(s)) {
        trace_rp2350_pio_exec(s->block_index, sm - s->sm,
                              forced, entering, complete);
    }
    return complete;
}

/*
 * §11.5.7: after a forced instruction the machine continues its program
 * where it left off, unless the instruction wrote PC. Then the next cycle
 * fetches from the new PC, so drop any memory instruction stalled before,
 * with the autopush an abandoned IN was still waiting to complete.
 */
static bool pio_force(RP2350PIO *s, RP2350PIOSM *sm, bool entering,
                      uint32_t input, uint32_t *pins, uint32_t *oe)
{
    uint8_t next_pc = UINT8_MAX;
    bool complete = pio_execute(s, sm, sm->forced_instruction, true,
                                entering, input, pins, oe, &next_pc);

    if (next_pc != UINT8_MAX) {
        sm->pc = next_pc;
        sm->active = false;
        sm->pending_push = false;
    }
    return complete;
}

static void pio_sm_step(RP2350PIO *s, RP2350PIOSM *sm, uint32_t input,
                         uint32_t *pins, uint32_t *oe)
{
    unsigned delay_bits = 5 - MIN(5, extract32(sm->pinctrl, 29, 3));
    bool entering = !sm->active;
    uint8_t next_pc;

    if (sm->delay) {
        pio_autopull(sm);
        sm->delay--;
        pio_sticky_apply(sm, pins, oe);
        return;
    }
    if (entering) {
        sm->exec_active = sm->exec_pending;
        sm->instruction = sm->exec_active ? sm->exec_instruction : s->instr[sm->pc];
        sm->exec_pending = false;
        sm->active = true;
    }
    /* Only memory execution advances/wraps PC; an injected jump can override. */
    next_pc = sm->exec_active ? sm->pc :
              sm->pc == extract32(sm->execctrl, 12, 5) ?
              extract32(sm->execctrl, 7, 5) : (sm->pc + 1) & 31;
    if (pio_execute(s, sm, sm->instruction, false, entering, input, pins, oe,
                    &next_pc)) {
        sm->active = false;
        sm->delay = delay_bits ? extract32(sm->instruction, 8, delay_bits) : 0;
        if (sm->exec_pending) {
            sm->delay = 0; /* MOV/OUT EXEC wrapper delay is ignored. */
        }
        sm->pc = next_pc;
    }
}

static uint32_t pio_input_snapshot(RP2350PIO *s)
{
    uint32_t input = s->input >> s->gpiobase;

    input = (input & s->sync_bypass) | (s->sync[1] & ~s->sync_bypass);
    /* Policy bits name physical GPIOs, before each SM's local pin mapping. */
    if (!pio_is_scratch(s)) {
        trace_rp2350_pio_input(s->block_index, s->nonsecure,
                               s->gpio_nonsecure_mask);
    }
    return s->nonsecure ? input & (s->gpio_nonsecure_mask >> s->gpiobase) : input;
}

static void pio_publish(RP2350PIO *s, uint32_t pins, uint32_t oe)
{
    uint64_t physical_pins = (uint64_t)pins << s->gpiobase;
    uint64_t physical_oe = (uint64_t)oe << s->gpiobase;
    uint64_t changed_pins = physical_pins ^ s->published_pins;
    uint64_t changed_oe = physical_oe ^ s->published_oe;
    uint32_t changed_hstx = (pins ^ s->pins) >> 12;
    uint64_t changed = (changed_pins | changed_oe) &
                       MAKE_64BIT_MASK(0, ARRAY_SIZE(s->pin_out));
    unsigned i;

    if (changed | changed_hstx || pins != s->pins || oe != s->oe) {
        pio_effect(s, PIO_EFFECT_PIN);
    }
    s->pins = pins;
    s->oe = oe;
    s->published_pins = physical_pins;
    s->published_oe = physical_oe;
    if (pio_is_scratch(s)) {
        return;
    }
    /* Visit only changed pins, in ascending order, level before OE. */
    while (changed) {
        i = ctz64(changed);
        changed &= changed - 1;
        if ((changed_pins >> i) & 1) {
            qemu_set_irq(s->pin_out[i], (physical_pins >> i) & 1);
        }
        if ((changed_oe >> i) & 1) {
            qemu_set_irq(s->oe_out[i], (physical_oe >> i) & 1);
        }
    }
    /* Raw local levels; HSTX owns selection and coupled-path delay. */
    for (i = 0; i < ARRAY_SIZE(s->hstx_source); i++) {
        if ((changed_hstx >> i) & 1) {
            qemu_set_irq(s->hstx_source[i], (pins >> (12 + i)) & 1);
        }
    }
}

/* Absolute rational deadline of a cycle, offset by the retained phase. */
static bool pio_cycle_deadline(uint64_t hz, int64_t epoch, uint32_t phase,
                               uint64_t cycles, int64_t *deadline)
{
    uint64_t ns, high, remainder;

    mulu64(&ns, &high, cycles, 1000000000);
    high -= ns < phase;
    ns -= phase;
    remainder = divu128(&ns, &high, hz);
    if (high || ns >= INT64_MAX - epoch) {
        return false; /* No representable future virtual-clock deadline. */
    }
    ns += remainder != 0;
    if (ns >= INT64_MAX - epoch) {
        return false; /* No representable future virtual-clock deadline. */
    }
    *deadline = epoch + ns;
    return true;
}

static void pio_schedule(Clock *clock, QEMUTimer *timer, int64_t epoch,
                         uint64_t *cycles, uint32_t phase)
{
    uint64_t hz = clock_get_hz(clock);
    int64_t deadline;

    if (!hz || *cycles == UINT64_MAX) {
        return;
    }
    (*cycles)++;
    if (pio_cycle_deadline(hz, epoch, phase, *cycles, &deadline)) {
        timer_mod(timer, deadline);
    }
}

static void pio_clock_rebase(Clock *clock, ClockEvent event, QEMUTimer *timer,
                             int64_t *epoch, uint64_t *cycles, uint32_t *phase)
{
    if (event == ClockPreUpdate) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        uint64_t hz = clock_get_hz(clock);

        /*
         * Integer-ns event times and integer Hz give exact 1e9ths of a cycle.
         * Reduce before multiplying to avoid overflow on long-running clocks.
         */
        *phase = (*phase + ((now - *epoch) % 1000000000) *
                  (hz % 1000000000)) % 1000000000;
        *epoch = now;
        *cycles = 0;
        timer_del(timer);
        return;
    }
    if (!clock_get_hz(clock)) {
        *phase = 0; /* Gating discards partial source progress, not SM work. */
    }
    pio_schedule(clock, timer, *epoch, cycles, *phase);
}

static bool pio_divider_pulse(RP2350PIOSM *sm)
{
    unsigned integer, fraction;

    if (sm->div_remaining) {
        sm->div_remaining--;
        return false;
    }
    integer = sm->clkdiv >> 16;
    integer = integer ? integer : 65536;
    fraction = sm->div_fraction + extract32(sm->clkdiv, 8, 8);
    sm->div_fraction = fraction & 255;
    sm->div_remaining = integer + (fraction >> 8) - 1;
    return true;
}

/* Advance free-running dividers without executing an idle instruction again. */
static void pio_divider_skip(RP2350PIOSM *sm, uint64_t edges)
{
    uint64_t period, pulses, elapsed;
    unsigned integer, fraction;

    if ((sm->clkdiv >> 8) == 0x100 && !sm->div_remaining) {
        return; /* Divider 1 pulses on every edge and keeps no phase. */
    }
    if (edges <= sm->div_remaining) {
        sm->div_remaining -= edges;
        return;
    }
    edges -= sm->div_remaining + 1;
    integer = sm->clkdiv >> 16;
    integer = integer ? integer : 65536;
    fraction = extract32(sm->clkdiv, 8, 8);
    period = integer * 256 + fraction;
    /* Remaining edges include the interval until the next pulse. */
    pulses = (edges / period) * 256;
    pulses += ((edges % period) * 256 + 255 - sm->div_fraction) / period;
    elapsed = pulses * integer + (pulses / 256) * fraction +
              (sm->div_fraction + (pulses % 256) * fraction) / 256;
    sm->div_fraction = (sm->div_fraction + (pulses % 256) * fraction) & 255;
    sm->div_remaining = integer + ((sm->div_fraction + fraction) >> 8) - 1 -
                        (edges - elapsed);
    sm->div_fraction = (sm->div_fraction + fraction) & 255;
}

static bool pio_sm_waiting(RP2350PIO *s, RP2350PIOSM *sm, bool forced)
{
    uint16_t ins = forced ? sm->forced_instruction : sm->instruction;
    unsigned index = ins & 31, irq_index;
    uint32_t rxstall = BIT(sm - s->sm), txstall = BIT(24 + (sm - s->sm));
    RP2350PIO *target;
    uint32_t input;

    if (forced ? sm->forced_enter : (!sm->active || sm->delay)) {
        return false;
    }
    /* Non-OUT attempts can still refill OSR while the instruction stalls. */
    if ((sm->shiftctrl & BIT(17)) && pio_osr_empty(sm) && sm->tx_count) {
        return false;
    }
    switch (ins >> 13) {
    case 1: /* WAIT: only a pin/IRQ/policy/register event can release it. */
        switch (extract32(ins, 5, 2)) {
        case 2:
            target = pio_irq_target(s, sm, index, &irq_index);
            return target && ((pio_peer_connected(s, target) &&
                    ((target->irq >> irq_index) & 1)) != !!(ins & BIT(7)));
        case 0:
        case 1:
        case 3:
            input = pio_input_snapshot(s);
            if (extract32(ins, 5, 2) == 1) {
                input = pio_mapped_input(sm, input);
            } else if (extract32(ins, 5, 2) == 3) {
                if (index >= 4) {
                    return false;
                }
                index = (index + extract32(sm->execctrl, 24, 5)) & 31;
            }
            return extract32(input, index, 1) != extract32(ins, 7, 1);
        }
        g_assert_not_reached();
    /*
     * A FIFO stall sets its FDEBUG flag on every retry, so it is idle only
     * while that flag is still set; software may clear it at any time.
     */
    case 2:
        return sm->pending_push && sm->rx_count == pio_rx_capacity(sm) &&
               (s->fdebug & rxstall);
    case 3:
        return (sm->shiftctrl & BIT(17)) && pio_osr_empty(sm) &&
               !sm->tx_count && (s->fdebug & txstall);
    case 4:
        return !(ins & BIT(4)) && (ins & BIT(5)) &&
               ((ins & BIT(7)) ? !sm->tx_count && (s->fdebug & txstall) :
                sm->rx_count == pio_rx_capacity(sm) && (s->fdebug & rxstall));
    case 6:
        target = pio_irq_target(s, sm, index, &irq_index);
        return (ins & (BIT(5) | BIT(6))) == BIT(5) && target &&
               pio_peer_connected(s, target) && (target->irq & BIT(irq_index));
    default:
        return false; /* Unknown/reserved instructions keep the old engine. */
    }
}

static bool pio_needs_edge(RP2350PIO *s, bool wake)
{
    uint32_t pins = s->pins, oe = s->oe;
    uint32_t input = s->input >> s->gpiobase;
    unsigned i;

    /* Publication is not gated with instruction execution. GPIOBASE can
     * relocate retained levels even with every SM or the child gate off. */
    if (((uint64_t)pins << s->gpiobase) != s->published_pins ||
        ((uint64_t)oe << s->gpiobase) != s->published_oe) {
        return true;
    }
    if (!pio_running(s)) {
        return false;
    }
    for (i = 0; i < ARRAY_SIZE(s->sm); i++) {
        RP2350PIOSM *sm = &s->sm[i];

        if (sm->forced_active || (s->ctrl & BIT(i))) {
            if (wake || !pio_sm_waiting(s, sm, sm->forced_active) ||
                s->sync[0] != input || s->sync[1] != input) {
                return true;
            }
        }
        pio_sticky_apply(sm, &pins, &oe);
    }
    if (pins != s->pins || oe != s->oe) {
        return true; /* Disabled SMs still arbitrate retained sticky requests. */
    }
    for (i = 0; i < ARRAY_SIZE(s->dreq); i++) {
        RP2350PIODREQ *r = &s->dreq[i];
        unsigned reserved = r->offered + (r->issued && !r->accessed);

        if (r->bound && !r->blocked && pio_request_available(r) > reserved) {
            return true; /* One credit per edge, including a refusing sink. */
        }
    }
    return false;
}

/*
 * Idle fast path. A quiet edge changes nothing a device or the CPU can see:
 * no pin, OE, FIFO level, FDEBUG, IRQ flag, IRQ output or DREQ offer moves,
 * and no state machine starts a stall, so pio_needs_edge() gives the same
 * answer before and after it. pio_skip() runs a stretch of quiet edges in one
 * step and leaves every state machine, divider and synchronizer exactly as
 * that many pio_edge() calls would. A pulse is proven quiet by running the
 * real pio_sm_step() and undoing it if it was not, so there is no second
 * instruction decoder. Closed forms cover only what repeats unchanged: delay
 * cycles, divider gaps, an instruction that jumps or wraps to itself and
 * leaves the state machine as it found it, and a JMP X-- or Y-- to itself.
 */
#define PIO_SKIP_STEPS 1024 /* pulses one state machine may step per call */

static bool pio_autopull_idle(RP2350PIOSM *sm)
{
    return !((sm->shiftctrl & BIT(17)) && pio_osr_empty(sm) && sm->tx_count);
}

/* Every field but the trailing padding; RP2350PIOSM has none in between. */
static bool pio_sm_same(RP2350PIOSM *a, RP2350PIOSM *b)
{
    QEMU_BUILD_BUG_ON(offsetof(RP2350PIOSM, sticky_pindirs) != 130);
    return !memcmp(a, b, offsetof(RP2350PIOSM, sticky_pindirs) + 1);
}

/* Pulses the divider gives in the next @edges source edges. */
static uint64_t pio_divider_pulses(RP2350PIOSM *sm, uint64_t edges)
{
    uint64_t integer = sm->clkdiv >> 16 ?: 65536;
    uint64_t period = integer * 256 + extract32(sm->clkdiv, 8, 8);

    if (edges <= sm->div_remaining) {
        return 0;
    }
    edges -= sm->div_remaining + 1;
    return 1 + (edges / period) * 256 +
           ((edges % period) * 256 + 255 - sm->div_fraction) / period;
}

/* Source edges up to and including the divider's @n'th pulse, n >= 1. */
static uint64_t pio_divider_edges(RP2350PIOSM *sm, uint64_t n)
{
    uint64_t integer = sm->clkdiv >> 16 ?: 65536;
    uint64_t period = integer * 256 + extract32(sm->clkdiv, 8, 8);

    return sm->div_remaining + 1 + ((n - 1) * period + sm->div_fraction) / 256;
}

/* Run one pulse of an enabled state machine if it is quiet; else undo it. */
static bool pio_sm_quiet_pulse(RP2350PIO *s, RP2350PIOSM *sm, uint32_t input)
{
    RP2350PIO *blocks = s->fabric ? s->fabric->pio : s;
    RP2350PIOSM saved = *sm;
    uint32_t pins = s->pins, oe = s->oe, fdebug = s->fdebug;
    bool flags = false;
    unsigned b;

    s->probing = true;
    pio_sm_step(s, sm, input, &pins, &oe);
    s->probing = false;
    for (b = 0; b < (s->fabric ? 3 : 1); b++) {
        flags |= blocks[b].irq_set || blocks[b].irq_clear;
        blocks[b].irq_set = blocks[b].irq_clear = 0;
    }
    /*
     * Sticky state must hold too: every later edge, pulse or not, reasserts
     * it, and pio_blocks_quiet() proved only the state the span began with.
     * Mutant 12, test-only, loses pin changes here.
     */
    if (!flags && oe == s->oe && fdebug == s->fdebug &&
        (pins == s->pins || (s->fabric && s->fabric->coalesce_mutant == 12)) &&
        sm->tx_count == saved.tx_count && sm->rx_count == saved.rx_count &&
        sm->sticky_mask == saved.sticky_mask &&
        sm->sticky_value == saved.sticky_value &&
        sm->sticky_pindirs == saved.sticky_pindirs &&
        (saved.active || !sm->active)) {
        return true;
    }
    *sm = saved;
    s->fdebug = fdebug;
    return false;
}

/*
 * Run up to @limit quiet pulses of an enabled state machine; count them.
 * @stalled_only admits only pulses that retry a stall, never progress.
 */
static uint64_t pio_sm_run(RP2350PIO *s, RP2350PIOSM *sm, uint32_t input,
                           uint64_t limit, bool stalled_only)
{
    uint64_t done = 0, rest;
    uint32_t *reg;
    unsigned steps = 0, period;
    RP2350PIOSM before;

    while (done < limit) {
        if (stalled_only && !sm->active) {
            break;
        }
        if (sm->delay && pio_autopull_idle(sm)) {
            rest = MIN(sm->delay, limit - done);
            sm->delay -= rest;
            done += rest;
            continue;
        }
        before = *sm;
        if (++steps > PIO_SKIP_STEPS || !pio_sm_quiet_pulse(s, sm, input)) {
            break;
        }
        done++;
        if (sm->active) {
            if (pio_sm_same(&before, sm)) {
                done = limit; /* A stall that changes nothing never will. */
            }
            continue;
        }
        /* Did one instruction from memory return to itself? */
        if (before.active || before.delay || before.exec_pending ||
            sm->exec_pending || sm->exec_active || sm->pc != before.pc ||
            !pio_autopull_idle(sm)) {
            continue;
        }
        before.instruction = sm->instruction;
        before.exec_active = false;
        before.delay = sm->delay;
        reg = NULL;
        if ((sm->instruction >> 13) == 0 && (sm->instruction & 31) == sm->pc) {
            switch (extract32(sm->instruction, 5, 3)) {
            case 2: before.x--; reg = &sm->x; break;
            case 4: before.y--; reg = &sm->y; break;
            }
        }
        if (!pio_sm_same(&before, sm)) {
            continue;
        }
        /* Each further execution comes after sm->delay delay pulses. */
        period = sm->delay + 1;
        rest = limit - done;
        if (reg && rest / period > *reg) {
            /* Taken while nonzero; the next execution at zero falls out. */
            done += (uint64_t)*reg * period + sm->delay;
            *reg = 0;
            sm->delay = 0;
            continue;
        }
        if (reg) {
            *reg -= rest / period;
        }
        sm->delay = period - 1 - rest % period;
        done = limit;
    }
    return done;
}

/* The PIO0 machine on the serial sink's clock and data pins (fast only). */
static bool pio_serial_pins(RP2350PIO *p, RP2350PIOSM *c)
{
    RP2350PIOFabric *f = p->fabric;

    return f && f->serial_fast_forward && f->serial_ops && p == &f->pio[0] &&
           extract32(c->pinctrl, 10, 5) + p->gpiobase == f->serial_clock &&
           extract32(c->pinctrl, 0, 5) + p->gpiobase == f->serial_data;
}

/* Conditions on whole blocks that make every edge after this one quiet. */
static bool pio_blocks_quiet(RP2350PIO *blocks, unsigned count)
{
    unsigned b, i;

    for (b = 0; b < count; b++) {
        RP2350PIO *s = &blocks[b];
        uint32_t pins = s->pins, oe = s->oe, raw = pio_irq_raw(s);
        uint32_t input = s->input >> s->gpiobase;

        if (((uint64_t)pins << s->gpiobase) != s->published_pins ||
            ((uint64_t)oe << s->gpiobase) != s->published_oe ||
            pio_irq_level(s, raw, 0) != s->irq_level[0] ||
            pio_irq_level(s, raw, 1) != s->irq_level[1]) {
            return false;
        }
        if (!pio_running(s)) {
            continue;
        }
        for (i = 0; i < ARRAY_SIZE(s->sm); i++) {
            RP2350PIOSM *sm = &s->sm[i];

            /* Enabled machines read a constant input only once it is synced. */
            if (sm->forced_active || ((s->ctrl & BIT(i)) &&
                (s->sync[0] != input || s->sync[1] != input))) {
                return false;
            }
            pio_sticky_apply(sm, &pins, &oe);
        }
        if (pins != s->pins || oe != s->oe) {
            return false;
        }
        for (i = 0; i < ARRAY_SIZE(s->dreq); i++) {
            RP2350PIODREQ *r = &s->dreq[i];
            unsigned reserved = r->offered + (r->issued && !r->accessed);

            if (r->bound && !r->blocked && pio_request_available(r) > reserved) {
                return false;
            }
        }
    }
    return true;
}

/* Run the quiet edges from the next one, at most @limit; count them. */
static uint64_t pio_skip(RP2350PIO *blocks, unsigned count, uint64_t limit)
{
    RP2350PIOSM saved[3][4];
    uint64_t ran[3][4];
    uint32_t input[3];
    unsigned b, i, stepped = 0;

    if (!limit || !pio_blocks_quiet(blocks, count)) {
        return 0;
    }
    for (b = 0; b < count && limit; b++) {
        RP2350PIO *s = &blocks[b];

        if (!pio_running(s) || !(s->ctrl & 15)) {
            continue;
        }
        input[b] = pio_input_snapshot(s);
        for (i = 0; i < ARRAY_SIZE(s->sm) && limit; i++) {
            RP2350PIOSM *sm = &s->sm[i];
            uint64_t pulses;

            if (!(s->ctrl & BIT(i))) {
                continue;
            }
            pulses = pio_divider_pulses(sm, limit);
            saved[b][i] = *sm;
            stepped |= BIT(4 * b + i);
            /* A shifter's progress stays with pio_serial_fast_forward. */
            ran[b][i] = pio_sm_run(s, sm, input[b], pulses,
                                   pio_serial_pins(s, sm));
            if (ran[b][i] < pulses) {
                /* Stop before the edge that carries the loud pulse. */
                limit = pio_divider_edges(sm, ran[b][i] + 1) - 1;
            }
        }
    }
    for (b = 0; b < count; b++) {
        for (i = 0; i < 4; i++) {
            RP2350PIOSM *sm = &blocks[b].sm[i];
            uint64_t pulses;

            if (!(stepped & BIT(4 * b + i))) {
                continue;
            }
            pulses = limit ? pio_divider_pulses(sm, limit) : 0;
            if (pulses != ran[b][i]) {
                *sm = saved[b][i];
                ran[b][i] = pio_sm_run(&blocks[b], sm, input[b], pulses,
                                       pio_serial_pins(&blocks[b], sm));
                assert(ran[b][i] == pulses);
            }
        }
    }
    if (!limit) {
        return 0;
    }
    for (b = 0; b < count; b++) {
        RP2350PIO *s = &blocks[b];

        if (!pio_running(s)) {
            continue;
        }
        for (i = 0; i < ARRAY_SIZE(s->sm); i++) {
            pio_divider_skip(&s->sm[i], limit);
        }
        /* As pio_settle(): input is constant across quiet edges. */
        s->sync[1] = limit == 1 ? s->sync[0] : s->input >> s->gpiobase;
        s->sync[0] = s->input >> s->gpiobase;
    }
    return limit;
}

/*
 * A skip attempt costs more than a cycle or two run singly. While pins change
 * on almost every cycle, attempts keep failing or gaining less than
 * PIO_SKIP_WORTH cycles, so run up to PIO_SKIP_HOLD cycles between them.
 * Running a cycle singly is always valid, so this changes host work only.
 */
#define PIO_SKIP_WORTH 4
#define PIO_SKIP_MISSES 4
#define PIO_SKIP_HOLD 32

static bool pio_backoff_try(RP2350PIOFabric *s)
{
    if (s->skip_hold) {
        s->skip_hold--;
        return false;
    }
    return true;
}

static void pio_backoff_result(RP2350PIOFabric *s, uint64_t cycles)
{
    if (cycles >= PIO_SKIP_WORTH) {
        s->skip_misses = 0;
    } else if (++s->skip_misses > PIO_SKIP_MISSES) {
        s->skip_misses = MIN(s->skip_misses, PIO_SKIP_MISSES + 6);
        s->skip_hold = MIN(PIO_SKIP_HOLD,
                           1u << (s->skip_misses - PIO_SKIP_MISSES - 1));
    }
}

static void pio_settle(RP2350PIO *s)
{
    RP2350PIOFabric *fabric = s->fabric;
    RP2350PIO *blocks = fabric ? fabric->pio : s;
    QEMUTimer *timer = fabric ? fabric->timer : s->timer;
    Clock *clock = fabric ? fabric->clk_sys : s->clk_sys;
    int64_t epoch = fabric ? fabric->clock_epoch_ns : s->clock_epoch_ns;
    uint32_t phase = fabric ? fabric->clock_phase : s->clock_phase;
    uint64_t *cycles = fabric ? &fabric->clock_cycles : &s->clock_cycles;
    uint64_t ns, high, edges, now;
    unsigned b, i;

    pio_enter(s, PIO_ENTRY_OTHER);
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (timer_pending(timer) || s->in_edge || s->in_tick ||
        (fabric && fabric->in_tick)) {
        return;
    }
    mulu64(&ns, &high, now - epoch, clock_get_hz(clock));
    high += ns > UINT64_MAX - phase;
    ns += phase;
    divu128(&ns, &high, 1000000000);
    assert(!high);
    if (ns <= *cycles) {
        return; /* A burst already ran these cycles ahead of virtual time. */
    }
    edges = ns - *cycles;
    *cycles = ns;
    if (!edges) {
        return;
    }
    for (b = 0; b < (fabric ? 3 : 1); b++) {
        RP2350PIO *pio = &blocks[b];

        if (!pio_running(pio)) {
            continue;
        }
        for (i = 0; i < ARRAY_SIZE(pio->sm); i++) {
            pio_divider_skip(&pio->sm[i], edges);
        }
        pio->sync[1] = edges == 1 ? pio->sync[0] : pio->input >> pio->gpiobase;
        pio->sync[0] = pio->input >> pio->gpiobase;
    }
}

static void pio_reschedule(RP2350PIO *s, bool wake)
{
    RP2350PIOFabric *fabric = s->fabric;
    QEMUTimer *timer = fabric ? fabric->timer : s->timer;
    bool needed = false;
    unsigned b;

    if (s->in_edge || s->in_tick || (fabric && fabric->in_tick)) {
        return;
    }
    for (b = 0; b < (fabric ? 3 : 1) && !needed; b++) {
        needed = pio_needs_edge(fabric ? &fabric->pio[b] : s, wake);
    }
    if (!needed && timer_pending(timer)) {
        timer_del(timer);
        /* pio_schedule counts its pending edge, which has not happened yet. */
        if (fabric) {
            fabric->clock_cycles--;
        } else {
            s->clock_cycles--;
        }
    } else if (needed && !timer_pending(timer)) {
        pio_schedule(fabric ? fabric->clk_sys : s->clk_sys, timer,
                     fabric ? fabric->clock_epoch_ns : s->clock_epoch_ns,
                     fabric ? &fabric->clock_cycles : &s->clock_cycles,
                     fabric ? fabric->clock_phase : s->clock_phase);
    }
}

static void pio_wake(RP2350PIO *s)
{
    pio_reschedule(s, true);
}

/* What one edge can change that a device or the CPU can see. */
static void pio_observation(RP2350PIO *s, uint32_t *v)
{
    v[0] = s->pins;
    v[1] = s->oe;
    v[2] = s->irq;
    v[3] = pio_flevel(s);
    v[4] = s->fdebug;
    v[5] = s->irq_level[0] | s->irq_level[1] << 1;
}

static void pio_edge(RP2350PIO *blocks, unsigned count)
{
    uint32_t pins[3], oe[3], input[3], seen[3][6], now[6];
    bool observe = trace_event_get_state_backends(TRACE_RP2350_PIO_OBSERVE);
    unsigned b, i;

    assert(count == 1 || count == 3);
    /* A predictor copy observes and traces nothing. */
    observe = observe && !pio_is_scratch(blocks);
    if (!pio_is_scratch(blocks)) {
        trace_rp2350_pio_edge(count);
    }
    for (b = 0; observe && b < count; b++) {
        pio_observation(&blocks[b], seen[b]);
    }
    /* Snapshot every block before any evaluation or output callback. */
    for (b = 0; b < count; b++) {
        RP2350PIO *s = &blocks[b];

        assert(!s->in_edge && !s->irq_set && !s->irq_clear);
        s->in_edge = true;
        pins[b] = s->pins;
        oe[b] = s->oe;
        if (!pio_running(s)) {
            continue;
        }
        input[b] = pio_input_snapshot(s);
        if (!pio_is_scratch(s)) {
            trace_rp2350_pio_sync(s->block_index);
        }
        s->sync[1] = s->sync[0];
        s->sync[0] = s->input >> s->gpiobase;
    }
    for (b = 0; b < count; b++) {
        RP2350PIO *s = &blocks[b];

        if (!pio_running(s)) {
            continue;
        }
        /* Ascending writes preserve the block's highest-SM pin priority. */
        for (i = 0; i < 4; i++) {
            RP2350PIOSM *sm = &s->sm[i];
            bool pulse = pio_divider_pulse(sm);

            if (!pio_is_scratch(s)) {
                trace_rp2350_pio_divider(s->block_index, i);
            }
            if (sm->forced_active) {
                sm->forced_active = !pio_force(s, sm, sm->forced_enter,
                                               input[b], &pins[b], &oe[b]);
                sm->forced_enter = false;
            } else if (pulse && (s->ctrl & BIT(i))) {
                pio_sm_step(s, sm, input[b], &pins[b], &oe[b]);
            } else {
                pio_sticky_apply(sm, &pins[b], &oe[b]);
            }
        }
    }
    /* All SMs read prior flags until this commit phase. */
    for (b = 0; b < count; b++) {
        pio_irq_commit(&blocks[b]);
    }
    for (b = 0; b < count; b++) {
        pio_publish(&blocks[b], pins[b], oe[b]);
        pio_update_irq(&blocks[b]);
    }
    for (b = 0; b < count; b++) {
        blocks[b].in_edge = false;
    }
    for (b = 0; b < count; b++) {
        if (pio_running(&blocks[b])) {
            pio_request_edge(&blocks[b]);
        }
    }
    for (b = 0; observe && b < count; b++) {
        int64_t epoch;
        uint64_t cycle = pio_cycle(&blocks[b], &epoch);

        pio_observation(&blocks[b], now);
        if (memcmp(now, seen[b], sizeof(now))) {
            trace_rp2350_pio_observe(blocks[b].block_index, epoch, cycle, now[0], now[1], now[2],
                                     now[3], now[4], now[5]);
        }
    }
}

static void pio_tick(void *opaque)
{
    RP2350PIO *s = opaque;

    /* Request callbacks run after in_edge clears, but are not idle time. */
    s->in_tick = true;
    pio_edge(s, 1);
    s->in_tick = false;
    pio_reschedule(s, false);
}

static void pio_clock_update(void *opaque, ClockEvent event)
{
    RP2350PIO *s = opaque;

    assert(!s->in_edge);
    if (event == ClockPreUpdate) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

        pio_settle(s);
        /* Finish elapsed old-rate work before rebasing the fractional cycle. */
        while (timer_pending(s->timer) &&
               timer_expire_time_ns(s->timer) <= now) {
            timer_del(s->timer);
            pio_tick(s);
        }
    }
    pio_clock_rebase(s->clk_sys, event, s->timer, &s->clock_epoch_ns,
                     &s->clock_cycles, &s->clock_phase);
    if (event == ClockUpdate) {
        pio_reschedule(s, true);
    }
}

static uint32_t pio_read_word(RP2350PIO *s, hwaddr offset)
{
    unsigned n, reg;
    uint32_t result;

    assert(!s->in_edge);
    offset &= 0xfff;
    if (offset == 0) {
        return s->ctrl;
    }
    if (offset == 4) {
        result = 0;
        for (n = 0; n < 4; n++) {
            result |= (s->sm[n].rx_count == 0) << (8 + n);
            result |= (s->sm[n].rx_count == pio_rx_capacity(&s->sm[n])) << n;
            result |= (s->sm[n].tx_count == 0) << (24 + n);
            result |= (s->sm[n].tx_count == pio_tx_capacity(&s->sm[n])) << (16 + n);
        }
        return result;
    }
    if (offset == 8) {
        return s->fdebug;
    }
    if (offset == 12) {
        return pio_flevel(s);
    }
    if (offset >= 0x20 && offset < 0x30) {
        RP2350PIOSM *sm = &s->sm[(offset - 0x20) / 4];
        if (!sm->rx_count) {
            s->fdebug |= BIT(8 + (sm - s->sm));
            return 0; /* Architecturally undefined empty-read data. */
        }
        result = sm->rx[sm->rx_head];
        sm->rx_head = (sm->rx_head + 1) & 7;
        sm->rx_count--;
        pio_update_irq(s);
        return result;
    }
    if (offset == 0x30) {
        return s->irq;
    }
    if (offset == 0x38) {
        return s->sync_bypass;
    }
    if (offset == 0x168) {
        return s->gpiobase;
    }
    if (offset == 0x16c) {
        return pio_irq_raw(s);
    }
    if (offset >= 0x170 && offset < 0x188) {
        n = (offset - 0x170) / 12;
        switch ((offset - 0x170) % 12) {
        case 0: return s->inte[n];
        case 4: return s->intf[n];
        default: return (pio_irq_raw(s) & s->inte[n]) | s->intf[n];
        }
    }
    if (offset == 0x3c) {
        return s->pins;
    }
    if (offset == 0x40) {
        return s->oe;
    }
    if (offset == 0x44) {
        /* VERSION=1, IMEM_SIZE=32, SM_COUNT=4, normal FIFO_DEPTH=4. */
        return (1U << 28) | (32U << 16) | (4U << 8) | 4U;
    }
    if (offset >= 0x48 && offset < 0xc8) {
        return 0; /* WO programming aperture; SMx_INSTR remains readable. */
    }
    if (offset >= 0xc8 && offset < 0x128) {
        n = (offset - 0xc8) / 0x18;
        reg = (offset - 0xc8) % 0x18;
        switch (reg) {
        case 0: return s->sm[n].clkdiv;
        case 4: return (s->sm[n].execctrl & ~BIT(31)) |
                        (s->sm[n].forced_active ? BIT(31) : 0);
        case 8: return s->sm[n].shiftctrl;
        case 12: return s->sm[n].pc;
        case 16: return s->instr[s->sm[n].pc];
        case 20: return s->sm[n].pinctrl;
        }
    }
    if (offset >= 0x128 && offset < 0x168) {
        RP2350PIOSM *sm = &s->sm[(offset - 0x128) / 16];

        if ((sm->shiftctrl & (BIT(14) | BIT(15))) == BIT(15)) {
            return sm->rx[((offset - 0x128) / 4) & 3];
        }
    }
    qemu_log_mask(LOG_UNIMP, "rp2350-pio: unimplemented read 0x%" HWADDR_PRIx
                  "\n", offset);
    return 0;
}

static uint64_t pio_read(void *opaque, hwaddr offset, unsigned size)
{
    /* One endpoint read (including a FIFO pop), then select the bus lanes. */
    return extract32(pio_read_word(RP2350_PIO(opaque), offset & ~3),
                     (offset & 3) * 8, size * 8);
}

static void pio_write(void *opaque, hwaddr offset, uint64_t value,
                      unsigned size)
{
    RP2350PIO *s = opaque;
    unsigned alias = (offset >> 12) & 3;
    uint32_t data = value;
    unsigned n, reg;
    uint32_t old;
    uint32_t *word = NULL;

    assert(!s->in_edge);
    if (offset & BIT(14)) {
        /* A14 disables broadcast: invalid byte lanes are driven to zero. */
        data <<= (offset & 3) * 8;
    } else if (size == 1) {
        data *= 0x01010101U;
    } else if (size == 2) {
        data |= data << 16;
    }
    offset &= 0xffc;
    if (offset == 0) {
        word = &s->ctrl;
    } else if (offset == 8) {
        s->fdebug &= ~data;
        return;
    } else if (offset == 0x44) {
        return; /* CFGINFO is RO; writes do not change hardware parameters. */
    } else if (offset == 0x30) {
        s->irq &= ~data; /* W1C, immediately visible to MMIO and SMs. */
        pio_update_irq(s);
        return;
    } else if (offset == 0x34) {
        s->irq |= data; /* Internal flag force; INTF is not SM-visible. */
        pio_update_irq(s);
        return;
    } else if (offset >= 0x170 && offset < 0x188 &&
               (offset - 0x170) % 12 != 8) {
        n = (offset - 0x170) / 12;
        word = (offset - 0x170) % 12 ? &s->intf[n] : &s->inte[n];
    } else if (offset >= 0x10 && offset < 0x20) {
        RP2350PIOSM *sm = &s->sm[(offset - 0x10) / 4];

        if (sm->tx_count == pio_tx_capacity(sm)) {
            s->fdebug |= BIT(16 + (sm - s->sm));
        } else {
            sm->tx[(sm->tx_head + sm->tx_count) & 7] = data;
            sm->tx_count++;
        }
        pio_update_irq(s);
        return;
    } else if (offset == 0x38) {
        word = &s->sync_bypass;
    } else if (offset == 0x168) {
        word = &s->gpiobase;
    } else if (offset >= 0x48 && offset < 0xc8) {
        s->instr[(offset - 0x48) / 4] = data;
        return;
    } else if (offset >= 0xc8 && offset < 0x128) {
        n = (offset - 0xc8) / 0x18;
        reg = (offset - 0xc8) % 0x18;
        switch (reg) {
        case 0: word = &s->sm[n].clkdiv; break;
        case 4: word = &s->sm[n].execctrl; break;
        case 8: word = &s->sm[n].shiftctrl; break;
        case 16: {
            RP2350PIOSM *sm = &s->sm[n];
            uint32_t pins = s->pins, oe = s->oe;

            sm->forced_instruction = data;
            if (s->fabric) {
                pio_fabric_check_clocks(s->fabric, &error_fatal);
            }
            if (!pio_running(s)) {
                sm->forced_active = true;
                sm->forced_enter = true;
                return;
            }
            sm->forced_enter = false;
            sm->forced_active = !pio_force(s, sm, true,
                                           pio_input_snapshot(s), &pins, &oe);
            if (s->fabric) {
                for (n = 0; n < ARRAY_SIZE(s->fabric->pio); n++) {
                    pio_irq_commit(&s->fabric->pio[n]);
                }
                for (n = 0; n < ARRAY_SIZE(s->fabric->pio); n++) {
                    pio_update_irq(&s->fabric->pio[n]);
                }
            } else {
                pio_irq_commit(s);
                pio_update_irq(s);
            }
            pio_publish(s, pins, oe);
            return;
        }
        case 20: word = &s->sm[n].pinctrl; break;
        }
    }
    if (offset >= 0x128 && offset < 0x168) {
        RP2350PIOSM *sm = &s->sm[(offset - 0x128) / 16];

        if (!alias && (sm->shiftctrl & (BIT(14) | BIT(15))) == BIT(14)) {
            sm->rx[((offset - 0x128) / 4) & 3] = data;
            return;
        }
    }
    if (!word) {
        qemu_log_mask(LOG_UNIMP, "rp2350-pio: unimplemented write 0x%"
                      HWADDR_PRIx "\n", offset);
        return;
    }
    old = *word;
    switch (alias) {
    case 0: *word = data; break;
    case 1: *word ^= data; break;
    case 2: *word |= data; break;
    case 3: *word &= ~data; break;
    }
    if (offset >= 0xc8 && offset < 0x128 &&
        (offset - 0xc8) % 0x18 == 8 && (*word & (BIT(14) | BIT(15)))) {
        *word &= ~(BIT(30) | BIT(31));
    }
    if (word == &s->inte[0] || word == &s->inte[1] ||
        word == &s->intf[0] || word == &s->intf[1]) {
        *word &= 0xffff;
    }
    if (word == &s->gpiobase) {
        *word &= BIT(4);
    }
    if (offset >= 0xc8 && offset < 0x128 &&
        (offset - 0xc8) % 0x18 == 8 && ((old ^ *word) & (BIT(30) | BIT(31)))) {
        n = (offset - 0xc8) / 0x18;
        /* Joining flushes FIFO storage, not the ISR or its shift counter. */
        s->sm[n].rx_head = s->sm[n].rx_count = 0;
        s->sm[n].tx_head = s->sm[n].tx_count = 0;
    }
    if (offset >= 0xc8 && offset < 0x128 &&
        (offset - 0xc8) % 0x18 == 8 &&
        ((old ^ *word) & (BIT(14) | BIT(15) | BIT(30) | BIT(31)))) {
        n = (offset - 0xc8) / 0x18;
        pio_request_invalidate(&s->dreq[n]);
        pio_request_invalidate(&s->dreq[4 + n]);
    }
    if (offset == 0) {
        for (n = 0; n < 4; n++) {
            RP2350PIOSM *sm = &s->sm[n];

            if (s->ctrl & BIT(4 + n)) {
                sm->isr = 0;
                sm->in_count = sm->delay = 0;
                sm->out_count = 32;
                sm->active = sm->pending_push = sm->forced_active = false;
                sm->forced_enter = false;
                sm->exec_pending = sm->exec_active = false;
                sm->sticky_mask = sm->sticky_value = 0;
            }
            if (s->ctrl & BIT(8 + n)) {
                sm->div_remaining = sm->div_fraction = 0;
            }
        }
        for (n = 0; n < 2; n++) {
            RP2350PIO *target = pio_neighbor(s, n ? 1 : -1);
            unsigned mask = extract32(s->ctrl, 16 + 4 * n, 4);
            unsigned i;

            if (!target || target->held_reset ||
                !pio_peer_connected(s, target)) {
                continue;
            }
            assert(!target->in_edge);
            /* Neighbor masks/strobes are from this same effective write. */
            if (s->ctrl & BIT(25)) {
                target->ctrl &= ~mask; /* Disable wins over enable. */
            } else if (s->ctrl & BIT(24)) {
                target->ctrl |= mask;
            }
            if (s->ctrl & BIT(26)) {
                for (i = 0; i < 4; i++) {
                    if (mask & BIT(i)) {
                        target->sm[i].div_remaining = 0;
                        target->sm[i].div_fraction = 0;
                    }
                }
            }
        }
        s->ctrl &= 15;
    }
    pio_update_irq(s);
}

static MemTxResult pio_read_attrs(void *opaque, hwaddr offset, uint64_t *value,
                                  unsigned size, MemTxAttrs attrs)
{
    RP2350PIO *s = opaque;
    unsigned reg = offset & 0xfff;
    RP2350PIODREQ *r = NULL;
    uint64_t read_id = 0;
    uint32_t data = 0;
    MemTxResult result = MEMTX_OK;

    pio_enter(s, attrs.requester_id == 2 ? PIO_ENTRY_DMA_READ :
                 PIO_ENTRY_MMIO_READ);
    pio_settle(s);
    if (reg >= 0x20 && reg < 0x30) {
        r = &s->dreq[4 + (reg - 0x20) / 4];
        read_id = ++s->rx_trace_reads;
        trace_rp2350_piorx_request(s->block_index, ++s->rx_trace_sequence,
            read_id, (reg - 0x20) / 4, offset, size,
            (attrs.requester_id << 2) | (attrs.secure << 1) | attrs.user,
            attrs.space | (attrs.fetch << 2) | (attrs.memory << 3) |
            (attrs.debug << 4) | (attrs.unspecified << 5) |
            (attrs.pid << 6) | (attrs.address_type << 14),
            s->sm[(reg - 0x20) / 4].rx_count);
        trace_rp2350_piorx_identity(s->block_index, ++s->rx_trace_sequence,
            read_id, r->bound, r->channel, r->generation, r->token, r->issued);
        if (!pio_request_admit(r, attrs, offset, size)) {
            result = MEMTX_ACCESS_ERROR;
            goto record;
        }
        if (r->bound) {
            r->accessing = r->accessed = true;
        }
    }
    *value = pio_read(opaque, offset, size);
    data = *value;
    if (r && !pio_request_accessed(r, attrs)) {
        result = MEMTX_ERROR;
    }
record:
    if (r) {
        trace_rp2350_piorx_result(s->block_index, ++s->rx_trace_sequence,
            read_id, s->sm[(reg - 0x20) / 4].rx_count, data, result);
    }
    if (result == MEMTX_OK && reg >= 0x20 && reg < 0x30) {
        pio_wake(s);
    }
    return result;
}

static MemTxResult pio_write_attrs(void *opaque, hwaddr offset, uint64_t value,
                                   unsigned size, MemTxAttrs attrs)
{
    RP2350PIO *s = opaque;
    unsigned reg = offset & 0xfff;
    RP2350PIODREQ *r = NULL;

    pio_enter(s, attrs.requester_id == 2 ? PIO_ENTRY_DMA_WRITE :
                 PIO_ENTRY_MMIO_WRITE);
    pio_settle(s);
    /* Reset-held register writes cannot create work for release. */
    if (s->held_reset) {
        /* Never report a successful bound DMA push without consumption. */
        if (reg >= 0x10 && reg < 0x20 &&
            s->dreq[(reg - 0x10) / 4].bound) {
            return MEMTX_ACCESS_ERROR;
        }
        return MEMTX_OK;
    }
    if (reg >= 0x10 && reg < 0x20) {
        r = &s->dreq[(reg - 0x10) / 4];
        if (!pio_request_admit(r, attrs, offset, size)) {
            return MEMTX_ACCESS_ERROR;
        }
        if (r->bound) {
            r->accessing = r->accessed = true;
        }
    }
    pio_write(opaque, offset, value, size);
    pio_wake(s);
    if (r && !pio_request_accessed(r, attrs)) {
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

static const MemoryRegionOps pio_ops = {
    .read_with_attrs = pio_read_attrs,
    .write_with_attrs = pio_write_attrs,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void pio_input(void *opaque, int n, int level)
{
    RP2350PIO *s = opaque;

    if (((s->input >> n) & 1) == !!level) {
        return;
    }
    pio_enter(s, PIO_ENTRY_INPUT);
    pio_settle(s);
    s->input = deposit64(s->input, n, 1, !!level);
    pio_wake(s);
}

void rp2350_pio_retire_dreq(RP2350PIO *s)
{
    /* Keep the wiring, not the old entitlements. */
    for (unsigned i = 0; i < ARRAY_SIZE(s->dreq); i++) {
        RP2350PIODREQ *r = &s->dreq[i];

        *r = (RP2350PIODREQ) {
            .pio = r->pio, .sink = r->sink, .sink_ops = r->sink_ops,
            .sm = r->sm, .source = r->source, .tx = r->tx, .channel = -1,
        };
    }
}

static void pio_reset(DeviceState *dev)
{
    RP2350PIO *s = RP2350_PIO(dev);
    unsigned i;

    assert(!s->in_edge);
    pio_enter(s, PIO_ENTRY_RESET);
    pio_settle(s);
    trace_rp2350_piorx_reset(s->block_index, ++s->rx_trace_sequence);
    trace_rp2350_pio_reset(s->block_index);
    if (bus_is_in_reset(sysbus_get_default())) {
        rp2350_pio_retire_dreq(s);
    } else {
        for (i = 0; i < ARRAY_SIZE(s->dreq); i++) {
            pio_request_invalidate(&s->dreq[i]);
        }
    }
    /* Child reset must not reset the independently supplied source-clock phase. */
    s->ctrl = s->pins = s->oe = s->sync_bypass = 0;
    s->published_pins = s->published_oe = 0;
    s->gpiobase = 0;
    s->fdebug = 0;
    s->irq = s->irq_set = s->irq_clear = 0;
    memset(s->inte, 0, sizeof(s->inte));
    memset(s->intf, 0, sizeof(s->intf));
    memset(s->sync, 0, sizeof(s->sync));
    memset(s->instr, 0, sizeof(s->instr));
    memset(s->sm, 0, sizeof(s->sm));
    for (i = 0; i < 4; i++) {
        s->sm[i].clkdiv = 0x10000;
        s->sm[i].execctrl = 0x1f000;
        s->sm[i].shiftctrl = 0xc0000;
        s->sm[i].pinctrl = 0x14000000;
        s->sm[i].out_count = 32;
    }
    for (i = 0; i < ARRAY_SIZE(s->pin_out); i++) {
        qemu_set_irq(s->pin_out[i], 0);
        qemu_set_irq(s->oe_out[i], 0);
    }
    for (i = 0; i < ARRAY_SIZE(s->hstx_source); i++) {
        qemu_set_irq(s->hstx_source[i], 0);
    }
    pio_update_irq(s);
    pio_wake(s);
}

static void pio_reset_input(void *opaque, int n, int level)
{
    RP2350PIO *s = opaque;

    assert(bql_locked() && !s->in_edge);
    pio_enter(s, PIO_ENTRY_RESET);
    pio_settle(s);
    if (level && !s->held_reset) {
        /* Hold before callbacks; never repair outstanding entitlements. */
        s->held_reset = true;
        pio_reset(DEVICE(s));
    } else if (!level) {
        s->held_reset = false;
    }
    pio_wake(s);
}

static void pio_init(Object *obj)
{
    RP2350PIO *s = RP2350_PIO(obj);
    DeviceState *dev = DEVICE(obj);
    unsigned i;

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, pio_tick, s);
    s->clk_sys = qdev_init_clock_in(dev, "clk_sys", pio_clock_update, s,
                                    ClockPreUpdate | ClockUpdate);
    memory_region_init_io(&s->mmio, obj, &pio_ops, s, TYPE_RP2350_PIO, 0x8000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    for (i = 0; i < ARRAY_SIZE(s->irq_out); i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq_out[i]);
    }
    qdev_init_gpio_in_named(dev, pio_input, "gpio-in", 48);
    qdev_init_gpio_in_named(dev, pio_reset_input, "reset", 1);
    qdev_init_gpio_out_named(dev, s->pin_out, "pins", 48);
    qdev_init_gpio_out_named(dev, s->oe_out, "oe", 48);
    qdev_init_gpio_out_named(dev, s->hstx_source, "hstx-source", 8);
}

static void pio_finalize(Object *obj)
{
    timer_free(RP2350_PIO(obj)->timer);
}

static void pio_rx_trace_exit(Notifier *notifier, void *data)
{
    RP2350PIO *s = container_of(notifier, RP2350PIO, rx_trace_exit);

    trace_rp2350_piorx_frame(s->block_index, ++s->rx_trace_sequence,
                            true, s->rx_trace_reads);
}

static void pio_unrealize(DeviceState *dev)
{
    RP2350PIO *s = RP2350_PIO(dev);

    qemu_remove_exit_notifier(&s->rx_trace_exit);
}

static void pio_realize(DeviceState *dev, Error **errp)
{
    RP2350PIO *s = RP2350_PIO(dev);

    if (s->fabric) {
        if (clock_has_source(s->clk_sys)) {
            error_setg(errp, "Fabric PIO clocks must come from the fabric");
            return;
        }
    } else {
        /* Initial clock wiring copies the period without ClockUpdate. */
        pio_clock_update(s, ClockUpdate);
    }
    trace_rp2350_piorx_frame(s->block_index, ++s->rx_trace_sequence,
                            false, s->rx_trace_reads);
    s->rx_trace_exit.notify = pio_rx_trace_exit;
    qemu_add_exit_notifier(&s->rx_trace_exit);
}

static void pio_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = pio_realize;
    dc->unrealize = pio_unrealize;
    device_class_set_legacy_reset(dc, pio_reset);
    /* Migration is deliberately outside this incremental model's contract. */
}

static const TypeInfo pio_info = {
    .name = TYPE_RP2350_PIO,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350PIO),
    .instance_init = pio_init,
    .instance_finalize = pio_finalize,
    .class_init = pio_class_init,
};

void rp2350_pio_set_serial_sink(RP2350PIOFabric *f, unsigned clock_gpio,
                                unsigned data_gpio,
                                const RP2350PIOSerialSink *ops, void *opaque)
{
    f->serial_ops = ops;
    f->serial_opaque = opaque;
    f->serial_clock = clock_gpio;
    f->serial_data = data_gpio;
}

static bool pio_fabric_skips(RP2350PIOFabric *s)
{
    return s->idle_skip == ON_OFF_AUTO_ON ||
           (s->idle_skip == ON_OFF_AUTO_AUTO && s->burst_cycles > 1);
}

/*
 * Fast profile only (serial-fast-forward). Runs whole iterations of
 *
 *     bitloop: out pins, 1        side 0
 *              jmp x-- bitloop    side 1
 *
 * on PIO0 when that is the fabric's only enabled state machine, its clock
 * divider is 1, and the sink reports that nothing else observes the clock
 * and data pins. Each iteration's two cycles reach the sink as the same pin
 * changes, in the same order, that pio_publish() would send, so the
 * receiver decodes identical bytes. What this gives up, and why it is not
 * the quick or accurate profile:
 *
 * - pads, IO_BANK0, GPIO_IN and every other pin consumer see only the
 *   levels at the end of a chunk (at most 31 bits), published once;
 * - DREQ credits are offered at chunk boundaries, so DMA refills of the TX
 *   FIFO move later by up to one chunk;
 * - an IO security or function change of the two pins takes effect at the
 *   next chunk boundary (the sink re-qualifies before every chunk);
 * - both input synchronizer stages hold the chunk-end levels, so a forced
 *   CPU instruction right after a chunk sees no one-cycle sync delay.
 *
 * Only iterations whose JMP is taken and whose OUT leaves the OSR
 * non-empty are run here, so no autopull, FIFO, IRQ or wrap state changes
 * inside a chunk; the loop's last bit and every refill take the ordinary
 * per-cycle path. Returns the PIO cycles consumed, or 0.
 */
static unsigned pio_serial_fast_forward(RP2350PIOFabric *f, unsigned budget)
{
    RP2350PIO *s = &f->pio[0];
    RP2350PIOSM *sm = NULL;
    unsigned b, i, pc, limit, iterations, clock_bit, data_bit;
    uint32_t pins;

    if (!f->serial_fast_forward || !f->serial_ops || budget < 2 ||
        !pio_running(s)) {
        return 0;
    }
    for (b = 0; b < ARRAY_SIZE(f->pio); b++) {
        RP2350PIO *p = &f->pio[b];

        /* Every observer must already hold the published levels. */
        if (p->irq_set || p->irq_clear ||
            ((uint64_t)p->pins << p->gpiobase) != p->published_pins ||
            ((uint64_t)p->oe << p->gpiobase) != p->published_oe) {
            return 0;
        }
        for (i = 0; i < ARRAY_SIZE(p->sm); i++) {
            RP2350PIOSM *c = &p->sm[i];

            if (c->forced_active || c->exec_pending || c->exec_active ||
                (c->execctrl & BIT(17))) {
                return 0;
            }
            /*
             * Another enabled machine can drive or outrank the serial pins
             * on any edge, which quietness against retained pins misses.
             */
            if (p->ctrl & BIT(i)) {
                if (b || sm) {
                    return 0;
                }
                sm = c;
            }
        }
    }
    if (!sm || sm->active || sm->delay || sm->pending_push ||
        sm->clkdiv != (1u << 16) || sm->div_remaining) {
        return 0;
    }
    /* One mandatory side-set bit on pins, one OUT pin, left shift, no
     * inline OUT enable. */
    if (extract32(sm->pinctrl, 29, 3) != 1 || extract32(sm->pinctrl, 20, 6) != 1 ||
        (sm->execctrl & (BIT(30) | BIT(29) | BIT(18))) ||
        (sm->shiftctrl & BIT(19))) {
        return 0;
    }
    clock_bit = extract32(sm->pinctrl, 10, 5);
    data_bit = extract32(sm->pinctrl, 0, 5);
    if (clock_bit + s->gpiobase != f->serial_clock ||
        data_bit + s->gpiobase != f->serial_data) {
        return 0;
    }
    pc = sm->pc;
    if (pc == 31 || pc == extract32(sm->execctrl, 12, 5) ||
        s->instr[pc] != 0x6001 || s->instr[pc + 1] != (0x1040 | pc)) {
        return 0;
    }
    limit = extract32(sm->shiftctrl, 25, 5);
    limit = limit ? limit : 32;
    if (sm->out_count + 1 >= limit) {
        return 0;
    }
    iterations = MIN(MIN(limit - 1 - sm->out_count, budget / 2), sm->x);
    if (!iterations || !f->serial_ops->qualify(f->serial_opaque)) {
        return 0;
    }
    pins = s->pins;
    for (i = 0; i < iterations; i++) {
        bool bit = sm->osr >> 31;
        bool clock_was = (pins >> clock_bit) & 1;
        bool data_was = (pins >> data_bit) & 1;

        sm->osr <<= 1;
        sm->out_count++;
        pins = deposit32(deposit32(pins, data_bit, 1, bit), clock_bit, 1, 0);
        /* pio_publish order: ascending GPIO, level before OE. */
        if (clock_bit < data_bit) {
            if (clock_was) {
                f->serial_ops->pin(f->serial_opaque, f->serial_clock, false);
            }
            if (data_was != bit) {
                f->serial_ops->pin(f->serial_opaque, f->serial_data, bit);
            }
        } else {
            if (data_was != bit) {
                f->serial_ops->pin(f->serial_opaque, f->serial_data, bit);
            }
            if (clock_was) {
                f->serial_ops->pin(f->serial_opaque, f->serial_clock, false);
            }
        }
        sm->x--;
        pins = deposit32(pins, clock_bit, 1, 1);
        f->serial_ops->pin(f->serial_opaque, f->serial_clock, true);
    }
    /*
     * State as the per-cycle engine leaves it after the last JMP. Publish
     * the final levels now so pads, IO and every other observer catch up
     * (the panel sees only levels it already has, so it decodes no extra
     * edge) and later per-cycle publications diff against what they last
     * received. Receiver callback counts therefore differ from quick.
     */
    pio_publish(s, pins, s->oe);
    sm->instruction = s->instr[pc + 1];
    sm->sticky_mask = sm->sticky_value = 0;
    sm->sticky_pindirs = false;
    for (b = 0; b < ARRAY_SIZE(f->pio); b++) {
        RP2350PIO *p = &f->pio[b];

        if (!pio_running(p)) {
            continue;
        }
        /* Every SM's divider ticks on every edge, enabled or not. */
        for (i = 0; i < ARRAY_SIZE(p->sm); i++) {
            if (&p->sm[i] != sm) {
                pio_divider_skip(&p->sm[i], 2 * iterations);
            }
        }
        /* Both sync stages hold the chunk-end input (the loop reads none). */
        p->sync[1] = p->sync[0] = p->input >> p->gpiobase;
    }
    f->serial_bits += iterations;
    return 2 * iterations;
}

static bool pio_fabric_needs_edge(RP2350PIOFabric *s)
{
    for (unsigned b = 0; b < ARRAY_SIZE(s->pio); b++) {
        if (pio_needs_edge(&s->pio[b], false)) {
            return true;
        }
    }
    return false;
}

/*
 * Quick profile: run later edges now instead of one timer per cycle.
 * Every edge still evaluates and publishes pins in order; only the virtual
 * time at which the CPU and other devices observe them moves earlier, by at
 * most burst_cycles - 1 cycles. The next deadline follows the advanced cycle
 * count, so the average rate is unchanged.
 */
static uint32_t pio_fabric_budget(RP2350PIOFabric *s)
{
    uint32_t budget = s->burst_cycles;
    int64_t delta;

    if (budget <= 1) {
        return budget;
    }
    /*
     * A free-running peer keeps the fabric busy even while another SM
     * waits on a pin. Don't run past a queued input transition and lose
     * the entire pulse. Leave coincident edges to timer dispatch.
     */
    delta = timerlist_deadline_ns(s->timer->timer_list);
    if (delta >= 0) {
        uint64_t ticks = clock_ns_to_ticks(s->clk_sys, MAX(delta - 1, 0));

        budget = 1 + MIN(ticks, budget - 1);
    }
    return budget;
}

/*
 * Opt-in deadline coalescing, shadow mode. The reference schedule runs
 * unchanged: one timer per cycle. After each cycle, a scratch copy of the
 * fabric predicts the span a coalescing build would arm: the cycles before the
 * next one with an outside effect, a stall, the cap or another virtual timer's
 * deadline. Every later event is then checked against that prediction. Real
 * cycles in the span must be silent and keep running. An entry or a foreign
 * timer arm closes the span and checks that the reference ran exactly the
 * cycles the horizon rule names. A foreign timer must not fire inside a span.
 * The checks only count; they never change the reference path.
 */
static RP2350PIOFabric *pio_coalesce_fabric;
/*
 * The only coalescing state a thread without the BQL may touch. It lives
 * outside the fabric so the predictor's snapshot of the fabric never reads a
 * field another thread writes. One shadow fabric per process owns it.
 */
static uint64_t pio_coalesce_nobql_events;

static void G_GNUC_PRINTF(2, 3) pio_coalesce_error(RP2350PIOFabric *s,
                                                   const char *fmt, ...)
{
    va_list ap;

    if (s->stats.errors_logged++ >= 32) {
        return;
    }
    va_start(ap, fmt);
    fputs("PIO-COALESCE-ERR ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static char *pio_coalesce_json(RP2350PIOFabric *s);

const char *const rp2350_pio_coalesce_names[PIO_COALESCE_MODES] = {
    "off", "shadow", "skip", "lookahead", "lookahead-check"
};

/* Modes that defer cycles, unlike shadow. */
static bool pio_coalesce_defers(RP2350PIOFabric *s)
{
    return s->coalesce >= PIO_COALESCE_SKIP;
}

static bool pio_coalesce_lookahead(RP2350PIOFabric *s)
{
    return s->coalesce >= PIO_COALESCE_LOOKAHEAD;
}

/* Skip mode never continues on a wrong guess: report and stop QEMU. */
static void G_GNUC_NORETURN pio_coalesce_diverge(RP2350PIOFabric *s,
                                                  const char *what)
{
    g_autofree char *json = pio_coalesce_json(s);

    fprintf(stderr, "PIO-COALESCE-DIVERGE %s base=%" PRIu64 " n=%" PRIu64
            " done=%" PRIu64 "\nPIO-COALESCE %s\n", what, s->span.base,
            s->span.n, s->span.done, json);
    _exit(3);
}

static void pio_coalesce_arm(RP2350PIOFabric *s, uint64_t cycle)
{
    int64_t deadline;

    s->clock_cycles = cycle;
    if (!pio_cycle_deadline(clock_get_hz(s->clk_sys), s->clock_epoch_ns,
                            s->clock_phase, cycle, &deadline)) {
        pio_coalesce_diverge(s, "unrepresentable");
    }
    timer_mod(s->timer, deadline);
}

/* A copy that only evaluates cycles: every link they follow stays in it. */
static void pio_scratch_copy(RP2350PIOFabric *sc, RP2350PIOFabric *s)
{
    unsigned b, i;

    memcpy(sc, s, sizeof(*sc));
    sc->scratch = true;
    for (b = 0; b < ARRAY_SIZE(sc->pio); b++) {
        sc->pio[b].fabric = sc;
        for (i = 0; i < ARRAY_SIZE(sc->pio[b].dreq); i++) {
            sc->pio[b].dreq[i].pio = &sc->pio[b];
        }
    }
}

/* Whether two fabrics agree on everything a cycle without a DMA offer sets. */
static bool pio_fabric_same(RP2350PIOFabric *a, RP2350PIOFabric *b)
{
    for (unsigned i = 0; i < ARRAY_SIZE(a->pio); i++) {
        RP2350PIO *x = &a->pio[i], *y = &b->pio[i];

        for (unsigned m = 0; m < ARRAY_SIZE(x->sm); m++) {
            if (!pio_sm_same(&x->sm[m], &y->sm[m])) {
                return false;
            }
        }
        if (x->pins != y->pins || x->oe != y->oe ||
            x->published_pins != y->published_pins ||
            x->published_oe != y->published_oe || x->fdebug != y->fdebug ||
            x->irq != y->irq || x->irq_set != y->irq_set ||
            x->irq_clear != y->irq_clear ||
            memcmp(x->irq_level, y->irq_level, sizeof(x->irq_level)) ||
            memcmp(x->sync, y->sync, sizeof(x->sync))) {
            return false;
        }
    }
    return true;
}

/*
 * Run up to @limit cycles of the scratch copy @sc, ending with the first that
 * has an outside effect or stalls the fabric. Return how many ran and set
 * *@end if one of them ended the span. @skip runs quiet stretches in one
 * step; both ways must agree. @stats counts the work, or is NULL.
 */
static uint64_t pio_coalesce_predict(RP2350PIOFabric *sc, uint64_t limit,
                                     bool skip, bool lose_pins,
                                     RP2350PIOCoalesceStats *stats,
                                     unsigned *end)
{
    uint64_t j = 0;

    while (j < limit) {
        uint64_t quiet = skip ? pio_skip(sc->pio, ARRAY_SIZE(sc->pio),
                                         limit - j) : 0;

        if (quiet) {
            /* No effect, and the fabric still runs: see pio_skip(). */
            j += quiet;
            if (stats) {
                stats->predict_skipped += quiet;
            }
            continue;
        }
        j++;
        sc->effects = 0;
        pio_edge(sc->pio, ARRAY_SIZE(sc->pio));
        if (stats) {
            stats->scratch_cycles++;
        }
        if (lose_pins) {
            sc->effects &= ~PIO_EFFECT_PIN;
        }
        if (sc->effects) {
            *end = PIO_END_EFFECT;
            break;
        }
        if (!pio_fabric_needs_edge(sc)) {
            *end = PIO_END_STALL;
            break;
        }
    }
    return j;
}

/*
 * Lookahead-check: @n quiet cycles were skipped from the state in checker.
 * With none skipped, the attempt must have left the fabric as it was.
 */
static void pio_coalesce_check_skip(RP2350PIOFabric *s, uint64_t n)
{
    unsigned end = PIO_END_CAP;

    if (pio_coalesce_predict(s->checker, n, false, false, NULL, &end) != n ||
        end != PIO_END_CAP || !pio_fabric_same(s->checker, s)) {
        pio_coalesce_diverge(s, "check-catchup");
    }
    s->stats.checked_cycles += n;
}

/*
 * Skip mode: run deferred cycles up to @last on the real state, exactly as
 * the reference's timer callbacks would, including the reschedule test.
 * Each must be silent and keep the fabric running. Lookahead skips the quiet
 * ones, which trusts pio_skip() for that unless lookahead-check replays them.
 */
static void pio_coalesce_catchup(RP2350PIOFabric *s, uint64_t last)
{
    RP2350PIOSpan *sp = &s->span;

    while (sp->done < last) {
        uint64_t quiet = 0;

        if (pio_coalesce_lookahead(s)) {
            if (s->coalesce == PIO_COALESCE_LOOKAHEAD_CHECK) {
                pio_scratch_copy(s->checker, s);
            }
            quiet = pio_skip(s->pio, ARRAY_SIZE(s->pio), last - sp->done);
            if (s->coalesce == PIO_COALESCE_LOOKAHEAD_CHECK) {
                pio_coalesce_check_skip(s, quiet);
            }
        }
        if (quiet) {
            sp->done += quiet;
            s->stats.catchup_skipped += quiet;
            s->stats.catchup_cycles += quiet;
            s->stats.cycles_run += quiet;
            continue;
        }
        sp->done++;
        s->in_tick = true;
        s->catchup = true;
        s->tick_cycle = sp->done;
        pio_fabric_check_clocks(s, &error_fatal);
        pio_edge(s->pio, ARRAY_SIZE(s->pio));
        s->catchup = false;
        s->in_tick = false;
        if (!pio_fabric_needs_edge(s)) {
            pio_coalesce_diverge(s, "stall");
        }
        s->stats.catchup_cycles++;
        s->stats.cycles_run++;
    }
}

static int pio_coalesce_guard(RP2350PIOFabric *s, unsigned peer)
{
    if (s->burst_cycles != 1 || s->serial_fast_forward ||
        pio_fabric_skips(s)) {
        return PIO_GUARD_PROFILE;
    }
    if (icount_enabled() != ICOUNT_PRECISE || icount_sleep_enabled() ||
        replay_mode != REPLAY_MODE_NONE) {
        return PIO_GUARD_ICOUNT;
    }
    return peer == PIO_PEER_OFF ? -1 : PIO_GUARD_PEER;
}

/*
 * Mutants 7 and 8, test-only: on the first span open, after the timer list
 * is read, a thread without the BQL arms a distant virtual timer and the
 * opener waits for it. Mutant 8 then reads the no-BQL count late, as
 * before the count moved ahead of the list read, and so misses the event.
 */
static QemuSemaphore pio_coalesce_go, pio_coalesce_done;

static void pio_coalesce_nobql_noop(void *opaque)
{
}

static void *pio_coalesce_interleave_thread(void *opaque)
{
    QEMUTimer *t = timer_new_ns(QEMU_CLOCK_VIRTUAL, pio_coalesce_nobql_noop,
                                NULL);

    qemu_sem_wait(&pio_coalesce_go);
    timer_mod(t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                 NANOSECONDS_PER_SECOND * 3600);
    qemu_sem_post(&pio_coalesce_done);
    return NULL;
}

static void pio_coalesce_interleave(void)
{
    static bool done;

    if (!done) {
        done = true;
        qemu_sem_post(&pio_coalesce_go);
        qemu_sem_wait(&pio_coalesce_done);
    }
}

/* The last cycle due at or before @when: ceil((c * 1e9 - phase) / hz) ns. */
static uint64_t pio_cycles_due(int64_t epoch, uint32_t phase, uint64_t hz,
                               int64_t when)
{
    uint64_t low, high;

    if (when < epoch) {
        return 0;
    }
    mulu64(&low, &high, when - epoch, hz);
    high += low + phase < low;
    low += phase;
    divu128(&low, &high, 1000000000);
    return high ? UINT64_MAX : low;
}

/*
 * Cycles after @base a span may cover: at most the cap, and all due strictly
 * before @other, the earliest other virtual deadline (-1 if none).
 */
static uint64_t pio_coalesce_limit(RP2350PIOFabric *s, uint64_t base,
                                   int64_t other, unsigned *end)
{
    uint64_t hz = clock_get_hz(s->clk_sys), limit = MAX(s->coalesce_cap, 1);
    int64_t deadline;

    *end = PIO_END_CAP;
    if (other >= 0) {
        uint64_t due = pio_cycles_due(s->clock_epoch_ns, s->clock_phase, hz,
                                      other - 1);
        uint64_t room = due > base ? due - base : 0;

        if (room < limit) {
            *end = PIO_END_DEADLINE;
            limit = room;
        }
    }
    if (limit && !pio_cycle_deadline(hz, s->clock_epoch_ns, s->clock_phase,
                                     base + limit, &deadline)) {
        *end = PIO_END_UNREPRESENTABLE;
        limit = 0;
    }
    return limit;
}

/* Predict the span after the cycle just run; the next one is pending. */
static void pio_coalesce_open(RP2350PIOFabric *s)
{
    RP2350PIOFabric *sc = s->predictor;
    uint64_t base = s->clock_cycles - 1, limit, n;
    /*
     * Read the no-BQL count before the timer list: an insertion the list
     * read misses counts after this, so the span is charged with it.
     */
    uint64_t nobql = qatomic_load_acquire(&pio_coalesce_nobql_events);
    int64_t other = s->coalesce_mutant == 4 ? -1 :
        qemu_clock_earliest_expire(QEMU_CLOCK_VIRTUAL, s->timer);
    int64_t start = get_clock();
    unsigned end;

    if (s->coalesce_mutant == 7 || s->coalesce_mutant == 8) {
        pio_coalesce_interleave();
        if (s->coalesce_mutant == 8) {
            nobql = qatomic_load_acquire(&pio_coalesce_nobql_events);
        }
    }
    limit = pio_coalesce_limit(s, base, other, &end);
    pio_scratch_copy(sc, s);
    n = pio_coalesce_predict(sc, limit, pio_coalesce_lookahead(s),
                             s->coalesce_mutant == 3, &s->stats, &end);
    if (s->coalesce == PIO_COALESCE_LOOKAHEAD_CHECK) {
        unsigned want;

        pio_coalesce_limit(s, base, other, &want);
        pio_scratch_copy(s->checker, s);
        if (pio_coalesce_predict(s->checker, limit, false, false, NULL,
                                 &want) != n || want != end ||
            !pio_fabric_same(s->checker, sc)) {
            pio_coalesce_diverge(s, "check-predict");
        }
        s->stats.checked_cycles += n;
    }
    n = MAX(n, 1); /* The next cycle is armed whatever it does. */
    s->stats.scratch_ns += get_clock() - start;
    s->stats.opens++;
    s->stats.open_ends[end]++;
    s->stats.span_hist[MIN(17, 63 - clz64(n))]++;
    if (n > 1) {
        s->span = (RP2350PIOSpan) {
            .open = true, .end = end, .base = base, .n = n,
            .epoch = s->clock_epoch_ns, .phase = s->clock_phase,
            .bias = icount_get_bias(),
            .nobql = nobql,
            .done = base,
        };
        if (pio_coalesce_defers(s)) {
            /* Defer base+1..base+n-1; the reference armed base+1. */
            s->stats.skip_armed++;
            pio_coalesce_arm(s, base + n);
        }
    }
}

/*
 * Span state and stats belong to the BQL holder. Fail any span a thread
 * without the BQL may have observed or affected.
 */
static void pio_coalesce_owned(RP2350PIOFabric *s)
{
    /*
     * Compare with the count the span opened at, so an event is charged to
     * every span it may have overlapped and never to a later one. Spans are
     * compared again as they close or complete. An event racing that last
     * read is charged to no span; runs with any event at all are rejected as
     * evidence.
     */
    if (s->span.open &&
        qatomic_read(&pio_coalesce_nobql_events) != s->span.nobql) {
        if (pio_coalesce_defers(s)) {
            pio_coalesce_diverge(s, "nobql");
        }
        s->stats.nobql_spans++;
        pio_coalesce_error(s, "nobql-event-in-span base=%" PRIu64,
                           s->span.base);
        s->span.open = false;
    }
}

/* Deferred cycles of @sp, base+1..base+n-1, due at or before @when. */
static uint64_t pio_span_due(RP2350PIOSpan *sp, uint64_t hz, int64_t when)
{
    uint64_t due = pio_cycles_due(sp->epoch, sp->phase, hz, when);

    return due <= sp->base ? 0 : MIN(due - sp->base, sp->n - 1);
}

/*
 * Shadow: check the horizon at a closing entry against what the reference
 * ran. Skip: return how many deferred cycles the entry must see run.
 */
static uint64_t pio_coalesce_check(RP2350PIOFabric *s, unsigned kind)
{
    RP2350PIOSpan *sp = &s->span;
    CPUState *cpu = current_cpu;
    uint64_t hz = clock_get_hz(s->clk_sys), p[PIO_RULES] = { 0 }, actual, j;
    uint64_t lt_insn;
    bool eq_now, eq_insn;
    int64_t now, insn;
    RP2350PIOHorizonStats *h;
    unsigned ctx, rule;
    bool warped;

    ctx = kind == PIO_ENTRY_STOP ? PIO_CTX_STOP : !cpu ? PIO_CTX_HOST :
          cpu->running ? PIO_CTX_CPU : PIO_CTX_VCPU;
    if (ctx == PIO_CTX_HOST) {
        /*
         * A host thread enters at a host-timed point: the reference may be
         * on either side of the dispatch at now. Skip refuses before the
         * entry has any effect; mutant 9 keeps the exploratory <= now.
         */
        s->stats.host_refusals++;
        if (pio_coalesce_defers(s) && s->coalesce_mutant != 9) {
            pio_coalesce_diverge(s, "host-entry");
        }
    }
    if (ctx == PIO_CTX_CPU && !cpu->neg.can_do_io) {
        if (pio_coalesce_defers(s)) {
            pio_coalesce_diverge(s, "noio");
        }
        s->stats.noio++; /* The clock cannot be read here. */
        pio_coalesce_error(s, "noio kind=%u base=%" PRIu64, kind, sp->base);
        return 0;
    }
    if (!hz || sp->epoch != s->clock_epoch_ns || sp->phase != s->clock_phase) {
        if (pio_coalesce_defers(s)) {
            pio_coalesce_diverge(s, "epoch");
        }
        s->stats.epoch_changed++;
        pio_coalesce_error(s, "epoch kind=%u base=%" PRIu64, kind, sp->base);
        return 0;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    insn = icount_to_ns(1);
    /* Idle time moves only by a warp to the earliest deadline. */
    warped = icount_get_bias() != sp->bias;
    actual = (timer_pending(s->timer) ? s->clock_cycles - 1 : s->clock_cycles) -
             sp->base;
    p[PIO_RULE_LE_NOW] = pio_span_due(sp, hz, now);
    p[PIO_RULE_LT_NOW] = pio_span_due(sp, hz, now - 1);
    p[PIO_RULE_LE_NOW_INSN] = pio_span_due(sp, hz, now - insn);
    lt_insn = pio_span_due(sp, hz, now - insn - 1);
    eq_now = p[PIO_RULE_LE_NOW] != p[PIO_RULE_LT_NOW];
    eq_insn = p[PIO_RULE_LE_NOW_INSN] != lt_insn;
    rule = warped ? PIO_RULE_LT_NOW : PIO_RULE_LE_NOW_INSN;
    if (s->coalesce_mutant == 1 && warped) {
        rule = PIO_RULE_LE_NOW_INSN;
    } else if (s->coalesce_mutant == 2 && !warped) {
        rule = PIO_RULE_LE_NOW;
    } else if (s->coalesce_mutant == 11 && !warped) {
        /* Test-only: exclude a deadline exactly one instruction back. */
        p[PIO_RULE_LE_NOW_INSN] = lt_insn;
    }
    /* Boundary coverage: a deferred deadline exactly at a rule's edge. */
    s->stats.horizon[ctx][warped].eq_now += eq_now;
    s->stats.horizon[ctx][warped].eq_insn += eq_insn;
    if (pio_coalesce_defers(s)) {
        s->stats.skip_closed[ctx][warped] += kind != PIO_ENTRY_ACCESS;
        /*
         * A stop runs every cycle due by now, one of the states the
         * reference reaches there; host entries reach here only as mutant 9.
         */
        return p[ctx >= PIO_CTX_HOST ? PIO_RULE_LE_NOW : rule];
    }
    h = &s->stats.horizon[ctx][warped];
    h->checks++;
    for (j = 0; j < PIO_RULES; j++) {
        h->match[j] += p[j] == actual;
    }
    h->discriminating += p[PIO_RULE_LE_NOW] != p[PIO_RULE_LT_NOW] ||
                         p[PIO_RULE_LT_NOW] != p[PIO_RULE_LE_NOW_INSN];
    if (ctx >= PIO_CTX_HOST) {
        /*
         * A thread other than the vCPU takes the BQL before or after the
         * dispatch at now, by host timing, so no rule computed from now
         * selects one state. Shadow only checks that the reference is in one
         * of the three candidate states; a skip build still needs a rule.
         */
        if (p[PIO_RULE_LE_NOW] == actual || p[PIO_RULE_LT_NOW] == actual ||
            p[PIO_RULE_LE_NOW_INSN] == actual) {
            h->ok++;
            return 0;
        }
    } else if (p[rule] == actual) {
        h->ok++;
        return 0;
    }
    if (actual > p[rule]) {
        h->late++;
    } else {
        h->early++;
    }
    pio_coalesce_error(s, "horizon kind=%u ctx=%u warped=%d base=%" PRIu64
                       " n=%" PRIu64 " actual=%" PRIu64 " rule=%" PRIu64
                       " le=%" PRIu64 " lt=%" PRIu64 " insn=%" PRIu64
                       " now=%" PRId64, kind, ctx, warped, sp->base, sp->n,
                       actual, p[rule], p[PIO_RULE_LE_NOW],
                       p[PIO_RULE_LT_NOW], p[PIO_RULE_LE_NOW_INSN], now);
    return 0;
}

void rp2350_pio_coalesce_enter(RP2350PIOFabric *s, unsigned kind)
{
    if (!s || !s->coalesce || s->scratch) {
        return;
    }
    if (!bql_locked()) {
        qatomic_inc(&pio_coalesce_nobql_events);
        return;
    }
    if (s->coalesce_mutant == 10 &&
        (kind == PIO_ENTRY_MMIO_WRITE || kind == PIO_ENTRY_OTHER)) {
        /* Test-only: a fabric write or settle keeps the stale prediction. */
        return;
    }
    pio_coalesce_owned(s);
    if (!s->span.open) {
        return;
    }
    s->stats.entries[kind]++;
    if (s->in_tick) {
        /* Inside the armed cycle the reference and a candidate agree. */
        if (s->tick_cycle - s->span.base < s->span.n) {
            s->stats.entry_in_deferred++;
            pio_coalesce_error(s, "entry-in-deferred kind=%u base=%" PRIu64
                               " cycle=%" PRIu64, kind, s->span.base,
                               s->tick_cycle);
            s->span.open = false;
        }
        return;
    }
    if (pio_coalesce_defers(s)) {
        RP2350PIOSpan *sp = &s->span;
        uint64_t last = sp->base + MIN(pio_coalesce_check(s, kind), sp->n - 1);

        /* Leave exactly the reference state: cycles to last run, last+1 armed. */
        pio_coalesce_catchup(s, last);
        pio_coalesce_owned(s);
        sp->open = false;
        if (last + 1 != sp->base + sp->n) {
            pio_coalesce_arm(s, last + 1);
        }
        return;
    }
    pio_coalesce_check(s, kind);
    /* An event since the first comparison still overlapped this span. */
    pio_coalesce_owned(s);
    if (s->span.open) {
        s->span.open = false;
        s->stats.spans_closed++;
    }
}

static void pio_coalesce_timer_event(QEMUTimer *ts, bool fire)
{
    RP2350PIOFabric *s = pio_coalesce_fabric;

    if (!s || ts == s->timer) {
        return;
    }
    if (!bql_locked()) {
        /*
         * Another thread may hold the BQL and own the span: touch only this
         * atomic. The BQL holder fails every span open across the event.
         */
        qatomic_inc(&pio_coalesce_nobql_events);
        return;
    }
    pio_coalesce_owned(s);
    if (!s->span.open) {
        return;
    }
    if (fire) {
        if (pio_coalesce_defers(s)) {
            pio_coalesce_diverge(s, "fire-in-span");
        }
        s->stats.fire_in_span++;
        pio_coalesce_error(s, "fire-in-span base=%" PRIu64 " n=%" PRIu64
                           " expire=%" PRId64, s->span.base, s->span.n,
                           timer_expire_time_ns(ts));
        s->span.open = false;
        return;
    }
    rp2350_pio_coalesce_enter(s, PIO_ENTRY_TIMER_ARM);
}

/*
 * Every device access, before its trace and handler. While a span is open,
 * an access from the executing CPU first sees the deferred cycles the
 * reference has run by then, using the same per-context rule as a closing
 * entry, so the merged order of PIO edges and accesses matches the
 * reference. The span stays open: an access that changes the fabric's inputs
 * closes or re-arms it through its own entry hook. An access from a host
 * thread or a callback on host time stops skip before it has any effect.
 */
static void pio_coalesce_access(MemoryRegion *mr, bool is_write)
{
    RP2350PIOFabric *s = pio_coalesce_fabric;
    CPUState *cpu = current_cpu;
    unsigned origin = qemu_dispatch_origin, cls;

    if (!bql_locked()) {
        qatomic_inc(&pio_coalesce_nobql_events);
        return;
    }
    cls = cpu && cpu->running ? PIO_ACCESS_CPU :
          origin & QEMU_ORIGIN_VTIMER ? PIO_ACCESS_VTIMER :
          origin & QEMU_ORIGIN_BH ? PIO_ACCESS_BH :
          origin & QEMU_ORIGIN_HTIMER ? PIO_ACCESS_HTIMER :
          cpu ? PIO_ACCESS_VCPU : PIO_ACCESS_NONE;
    /*
     * The run state changes before the vCPU pauses, so an executing CPU's
     * access is the reference's whatever the run state says.
     */
    if (cls != PIO_ACCESS_CPU && !runstate_is_running()) {
        s->stats.access_stopped++;
        return;
    }
    /*
     * A deferred cycle must be silent, so no access can start inside a
     * skip catch-up. An access nested in another device's handler drains at
     * the same virtual time as the outer one, so it runs no further cycles.
     */
    if (s->catchup) {
        pio_coalesce_diverge(s, "access-in-catchup");
    }
    pio_coalesce_owned(s);
    s->stats.access[cls][s->span.open]++;
    if (!s->span.open || s->in_tick) {
        return;
    }
    if (cls != PIO_ACCESS_CPU && cls != PIO_ACCESS_VCPU) {
        /*
         * A host thread (QMP and HMP run from a bottom half) or a callback
         * on host time: the reference may be on either side of the
         * dispatch at now, so skip refuses before the access has any effect.
         */
        s->stats.host_refusals++;
        if (pio_coalesce_defers(s) && s->coalesce_mutant != 9) {
            pio_coalesce_diverge(s, "host-access");
        }
        return;
    }
    s->stats.entries[PIO_ENTRY_ACCESS]++;
    if (pio_coalesce_defers(s)) {
        RP2350PIOSpan *sp = &s->span;
        uint64_t last = sp->base + MIN(pio_coalesce_check(s, PIO_ENTRY_ACCESS),
                                       sp->n - 1);

        if (last > sp->done && s->coalesce_mutant != 6) {
            s->stats.drains++;
            s->stats.drain_cycles += last - sp->done;
            pio_coalesce_catchup(s, last);
        }
        return;
    }
    pio_coalesce_check(s, PIO_ENTRY_ACCESS);
}

/*
 * A stopping VM leaves the state the reference has at the stop: the span
 * closes like an entry, running the cycles due by then and re-arming the
 * next, so nothing deferred is left while stopped.
 */
static void pio_coalesce_vm_state(void *opaque, bool running, RunState state)
{
    RP2350PIOFabric *s = opaque;

    if (running) {
        return;
    }
    pio_coalesce_owned(s);
    if (s->span.open) {
        s->stats.stops_in_span++;
        rp2350_pio_coalesce_enter(s, PIO_ENTRY_STOP);
    }
}

/* Verify the cycle just run against the open span, then predict the next. */
static void pio_coalesce_after_cycle(RP2350PIOFabric *s, uint64_t cycle,
                                     uint8_t effects, bool may_open)
{
    RP2350PIOSpan *sp = &s->span;
    bool running = timer_pending(s->timer);
    unsigned peer = s->peer_state ? s->peer_state(s->peer_opaque) :
                    PIO_PEER_RUNNABLE;
    int guard;

    pio_coalesce_owned(s);
    s->stats.ticks++;
    s->stats.peer[peer]++;
    if (sp->open) {
        uint64_t j = cycle - sp->base;

        if (j < sp->n) {
            if (effects) {
                s->stats.false_silent++;
                pio_coalesce_error(s, "false-silent base=%" PRIu64 " j=%"
                                   PRIu64 " n=%" PRIu64 " effects=%u",
                                   sp->base, j, sp->n, effects);
                sp->open = false;
            } else if (!running) {
                s->stats.false_continue++;
                pio_coalesce_error(s, "false-continue base=%" PRIu64 " j=%"
                                   PRIu64 " n=%" PRIu64, sp->base, j, sp->n);
                sp->open = false;
            } else {
                return; /* A coalescing build would have deferred it. */
            }
        } else if (j == sp->n) {
            /* Count a span verified only if no no-BQL event overlapped it. */
            pio_coalesce_owned(s);
            if (sp->open) {
                s->stats.spans_completed++;
                s->stats.deferred_ok += sp->n - 1;
                s->stats.end_effect_silent +=
                    sp->end == PIO_END_EFFECT && !effects;
                s->stats.end_stall_running +=
                    sp->end == PIO_END_STALL && running;
                sp->open = false;
            }
        } else {
            s->stats.overrun++;
            pio_coalesce_error(s, "overrun base=%" PRIu64 " cycle=%" PRIu64,
                               sp->base, cycle);
            sp->open = false;
        }
    }
    if (!running || !may_open) {
        return;
    }
    guard = pio_coalesce_guard(s, peer);
    if (guard >= 0) {
        s->stats.guard_fail[guard]++;
        return;
    }
    if (!pio_coalesce_lookahead(s)) {
        pio_coalesce_open(s);
    } else if (pio_backoff_try(s)) {
        pio_coalesce_open(s);
        pio_backoff_result(s, s->span.open ? s->span.n : 0);
    }
}

/*
 * Mutant 5, test-only: a thread without the BQL arms and cancels a distant
 * virtual timer, so the no-BQL path and span attribution are exercised.
 */
static void *pio_coalesce_nobql_thread(void *opaque)
{
    QEMUTimer *t = timer_new_ns(QEMU_CLOCK_VIRTUAL, pio_coalesce_nobql_noop,
                                NULL);

    for (;;) {
        timer_mod(t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                     NANOSECONDS_PER_SECOND * 3600);
        timer_del(t);
        g_usleep(200);
    }
    return NULL;
}

static char *pio_coalesce_json(RP2350PIOFabric *s)
{
    RP2350PIOCoalesceStats *c = &s->stats;
    GString *g = g_string_new("{");
    unsigned i, w;

#define ONE(x) g_string_append_printf(g, "\"" #x "\":%" PRIu64 ",", c->x)
#define ROW(x) do { \
        g_string_append(g, "\"" #x "\":["); \
        for (i = 0; i < ARRAY_SIZE(c->x); i++) { \
            g_string_append_printf(g, "%s%" PRIu64, i ? "," : "", c->x[i]); \
        } \
        g_string_append(g, "],"); \
    } while (0)
    g_string_append_printf(g, "\"mode\":\"%s\",\"cap\":%u,\"mutant\":%u,",
                           rp2350_pio_coalesce_names[s->coalesce],
                           s->coalesce_cap, s->coalesce_mutant);
    ONE(callbacks); ONE(cycles_run); ONE(skip_armed); ONE(skip_fired);
    ONE(catchup_cycles); ONE(predict_skipped); ONE(catchup_skipped);
    ONE(checked_cycles);
    g_string_append_printf(g, "\"skip_closed\":{\"cpu\":[%" PRIu64 ",%" PRIu64
                           "],\"vcpu\":[%" PRIu64 ",%" PRIu64 "],\"host\":[%"
                           PRIu64 ",%" PRIu64 "],\"stop\":[%" PRIu64 ",%" PRIu64
                           "]},",
                           c->skip_closed[0][0], c->skip_closed[0][1],
                           c->skip_closed[1][0], c->skip_closed[1][1],
                           c->skip_closed[2][0], c->skip_closed[2][1],
                           c->skip_closed[3][0], c->skip_closed[3][1]);
    ONE(ticks); ONE(opens); ROW(open_ends); ROW(guard_fail);
    ONE(deferred_ok); ONE(spans_completed); ONE(spans_closed);
    ONE(end_effect_silent); ONE(end_stall_running);
    ONE(false_silent); ONE(false_continue); ONE(overrun);
    ROW(entries); ONE(entry_in_deferred); ONE(fire_in_span);
    ONE(noio); ONE(epoch_changed); ONE(nobql_spans);
    g_string_append_printf(g, "\"nobql_events\":%" PRIu64 ",",
                           qatomic_read(&pio_coalesce_nobql_events));
    ONE(scratch_cycles); ONE(scratch_ns);
    ROW(peer); ROW(span_hist);
    g_string_append(g, "\"access\":[");
    for (i = 0; i < PIO_ACCESS_CLASSES; i++) {
        g_string_append_printf(g, "%s[%" PRIu64 ",%" PRIu64 "]", i ? "," : "",
                               c->access[i][0], c->access[i][1]);
    }
    g_string_append(g, "],");
    ONE(access_stopped); ONE(drains); ONE(drain_cycles); ONE(stops_in_span);
    ONE(host_refusals);
    g_string_append(g, "\"horizon\":{");
    for (i = 0; i < PIO_CTX_COUNT; i++) {
        static const char *const ctx[] = { "cpu", "vcpu", "host", "stop" };

        for (w = 0; w < 2; w++) {
            RP2350PIOHorizonStats *h = &c->horizon[i][w];

            g_string_append_printf(g, "%s\"%s%s\":{\"checks\":%" PRIu64
                ",\"ok\":%" PRIu64 ",\"late\":%" PRIu64 ",\"early\":%" PRIu64
                ",\"discriminating\":%" PRIu64 ",\"le_now\":%" PRIu64
                ",\"lt_now\":%" PRIu64 ",\"le_now_insn\":%" PRIu64
                ",\"eq_now\":%" PRIu64 ",\"eq_insn\":%" PRIu64 "}",
                i || w ? "," : "", ctx[i], w ? "-warped" : "", h->checks,
                h->ok, h->late, h->early, h->discriminating,
                h->match[PIO_RULE_LE_NOW], h->match[PIO_RULE_LT_NOW],
                h->match[PIO_RULE_LE_NOW_INSN], h->eq_now, h->eq_insn);
        }
    }
    g_string_append_printf(g, "},\"errors\":%" PRIu64 ",\"virtual_ns\":%" PRId64
                           "}", c->errors_logged,
                           qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
#undef ONE
#undef ROW
    return g_string_free(g, false);
}

static void pio_coalesce_exit(Notifier *notifier, void *data)
{
    RP2350PIOFabric *s = container_of(notifier, RP2350PIOFabric, coalesce_exit);
    g_autofree char *json = pio_coalesce_json(s);

    fprintf(stderr, "PIO-COALESCE %s\n", json);
}

static char *pio_coalesce_get_stats(Object *obj, Error **errp)
{
    return pio_coalesce_json(RP2350_PIO_FABRIC(obj));
}

void rp2350_pio_set_peer_state(RP2350PIOFabric *s, RP2350PIOPeerState peer,
                               void *opaque)
{
    s->peer_state = peer;
    s->peer_opaque = opaque;
}

/* pio_skip() for a burst, tried less often while it gains little. */
static uint64_t pio_burst_skip(RP2350PIOFabric *s, uint64_t limit)
{
    uint64_t quiet;

    if (s->skip_backoff && !pio_backoff_try(s)) {
        return 0;
    }
    quiet = pio_skip(s->pio, ARRAY_SIZE(s->pio), limit);
    if (s->skip_backoff) {
        pio_backoff_result(s, quiet);
    }
    return quiet;
}

/* @timer: a fabric timer callback, not catch-up inside a gate entry. */
static void pio_fabric_run(RP2350PIOFabric *s, bool timer)
{
    bool skip = pio_fabric_skips(s);
    uint64_t budget = 0, n = 0, quiet;
    uint64_t cycle = s->clock_cycles;
    uint8_t effects;

    if (pio_coalesce_defers(s) && s->span.open) {
        /* The armed cycle: run the deferred ones first, as late as allowed. */
        if (!timer || cycle != s->span.base + s->span.n) {
            pio_coalesce_diverge(s, "armed-cycle");
        }
        pio_coalesce_catchup(s, cycle - 1);
        pio_coalesce_owned(s);
        s->span.open = false;
        s->stats.skip_fired++;
    }
    if (s->coalesce) {
        s->stats.cycles_run++;
    }
    s->in_tick = true;
    s->tick_cycle = cycle;
    pio_fabric_check_clocks(s, &error_fatal);
    s->effects = 0;
    /*
     * Quiet edges change nothing, so the deadline seen before them is the
     * one pio_edge() would leave. The burst grid, and so the virtual time
     * at which anything is observed, stays as without the fast path.
     */
    if (skip) {
        budget = pio_fabric_budget(s);
        n = pio_burst_skip(s, pio_fabric_needs_edge(s) ? budget : 1);
        s->clock_cycles += n ? n - 1 : 0;
    }
    if (!n) {
        pio_edge(s->pio, ARRAY_SIZE(s->pio));
        budget = pio_fabric_budget(s);
        n = 1;
    }
    effects = s->effects;
    for (; n < budget; n++) {
        unsigned cycles;

        if (!pio_fabric_needs_edge(s)) {
            break;
        }
        cycles = pio_serial_fast_forward(s, budget - n);
        if (cycles) {
            s->clock_cycles += cycles;
            n += cycles - 1;
            continue;
        }
        quiet = skip ? pio_burst_skip(s, budget - n) : 0;
        if (quiet) {
            s->clock_cycles += quiet;
            n += quiet - 1;
            continue;
        }
        s->clock_cycles++;
        pio_edge(s->pio, ARRAY_SIZE(s->pio));
    }
    s->in_tick = false;
    /* A synchronous sink may reset children or install a new clock deadline. */
    pio_reschedule(&s->pio[0], false);
    if (s->coalesce) {
        pio_coalesce_after_cycle(s, cycle, effects, timer);
    }
}

static void pio_fabric_tick(void *opaque)
{
    RP2350PIOFabric *s = opaque;

    s->stats.callbacks++;
    pio_fabric_run(s, true);
}

static void pio_fabric_gate_update(void *opaque, ClockEvent event)
{
    RP2350PIOFabric *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(s->pio); i++) {
        assert(!s->pio[i].in_edge);
    }
    rp2350_pio_coalesce_enter(s, PIO_ENTRY_CLOCK);
    if (event == ClockUpdate) {
        pio_wake(&s->pio[0]);
        return;
    }
    pio_settle(&s->pio[0]);
    /*
     * Complete elapsed work under the old gate level. A gate never rebases
     * the common source clock or makes paused divider ticks catch up.
     */
    while (timer_pending(s->timer) &&
           timer_expire_time_ns(s->timer) <= now) {
        timer_del(s->timer);
        pio_fabric_run(s, false);
    }
}

static void pio_fabric_clock_update(void *opaque, ClockEvent event)
{
    RP2350PIOFabric *s = opaque;

    rp2350_pio_coalesce_enter(s, PIO_ENTRY_CLOCK);
    if (event == ClockPreUpdate) {
        pio_fabric_gate_update(s, event);
    }
    pio_clock_rebase(s->clk_sys, event, s->timer, &s->clock_epoch_ns,
                     &s->clock_cycles, &s->clock_phase);
    if (event == ClockUpdate) {
        pio_wake(&s->pio[0]);
    }
}

static void pio_fabric_init(Object *obj)
{
    RP2350PIOFabric *s = RP2350_PIO_FABRIC(obj);
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(s->pio); i++) {
        g_autofree char *name = g_strdup_printf("pio%u", i);
        g_autofree char *clock_name = g_strdup_printf("clk_pio%u", i);

        object_initialize_child(obj, name, &s->pio[i], TYPE_RP2350_PIO);
        s->pio[i].fabric = s;
        s->pio[i].block_index = i;
        s->clk_pio[i] = qdev_init_clock_in(DEVICE(obj), clock_name,
                                          pio_fabric_gate_update, s,
                                          ClockPreUpdate | ClockUpdate);
    }
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, pio_fabric_tick, s);
    s->clk_sys = qdev_init_clock_in(DEVICE(obj), "clk_sys",
                                    pio_fabric_clock_update, s,
                                    ClockPreUpdate | ClockUpdate);
    object_property_add_str(obj, "coalesce-stats", pio_coalesce_get_stats,
                            NULL);
}

static void pio_fabric_realize(DeviceState *dev, Error **errp)
{
    RP2350PIOFabric *s = RP2350_PIO_FABRIC(dev);
    unsigned i;

    if (!pio_fabric_check_clocks(s, errp)) {
        return;
    }
    for (i = 0; i < ARRAY_SIZE(s->pio); i++) {
        if (!sysbus_realize(SYS_BUS_DEVICE(&s->pio[i]), errp)) {
            return;
        }
    }
    pio_fabric_clock_update(s, ClockUpdate);
    if (s->coalesce) {
        if (s->coalesce >= PIO_COALESCE_MODES || pio_coalesce_fabric) {
            error_setg(errp, "unsupported PIO coalesce mode %u", s->coalesce);
            return;
        }
        s->predictor = g_new0(RP2350PIOFabric, 1);
        if (s->coalesce == PIO_COALESCE_LOOKAHEAD_CHECK) {
            s->checker = g_new0(RP2350PIOFabric, 1);
        }
        pio_coalesce_fabric = s;
        qemu_timer_set_virtual_observer(pio_coalesce_timer_event);
        memory_set_dispatch_observer(pio_coalesce_access);
        qemu_add_vm_change_state_handler(pio_coalesce_vm_state, s);
        s->coalesce_exit.notify = pio_coalesce_exit;
        qemu_add_exit_notifier(&s->coalesce_exit);
        if (s->coalesce_mutant == 5) {
            QemuThread thread;

            qemu_thread_create(&thread, "pio-nobql", pio_coalesce_nobql_thread,
                               NULL, QEMU_THREAD_DETACHED);
        } else if (s->coalesce_mutant == 7 || s->coalesce_mutant == 8) {
            QemuThread thread;

            qemu_sem_init(&pio_coalesce_go, 0);
            qemu_sem_init(&pio_coalesce_done, 0);
            qemu_thread_create(&thread, "pio-interleave",
                               pio_coalesce_interleave_thread, NULL,
                               QEMU_THREAD_DETACHED);
        }
        fprintf(stderr, "RP2350 pio-coalesce=%s cap=%u mutant=%u\n",
                rp2350_pio_coalesce_names[s->coalesce], s->coalesce_cap,
                s->coalesce_mutant);
    }
}

static void pio_fabric_finalize(Object *obj)
{
    RP2350PIOFabric *s = RP2350_PIO_FABRIC(obj);

    timer_free(s->timer);
    g_free(s->predictor);
    g_free(s->checker);
}

static const Property pio_fabric_props[] = {
    DEFINE_PROP_UINT32("burst-cycles", RP2350PIOFabric, burst_cycles, 1),
    DEFINE_PROP_BOOL("serial-fast-forward", RP2350PIOFabric,
                     serial_fast_forward, false),
    DEFINE_PROP_ON_OFF_AUTO("idle-skip", RP2350PIOFabric, idle_skip,
                            ON_OFF_AUTO_AUTO),
    DEFINE_PROP_BOOL("skip-backoff", RP2350PIOFabric, skip_backoff, false),
    /* Opt-in, startup-only; 0 (off) keeps the reference schedule alone. */
    DEFINE_PROP_UINT8("coalesce", RP2350PIOFabric, coalesce, PIO_COALESCE_OFF),
    DEFINE_PROP_UINT32("coalesce-cap", RP2350PIOFabric, coalesce_cap, 256),
    DEFINE_PROP_UINT32("coalesce-mutant", RP2350PIOFabric, coalesce_mutant, 0),
};

static void pio_fabric_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = pio_fabric_realize;
    device_class_set_props(dc, pio_fabric_props);
    /* Embedded children and the shared clock have machine lifetime. */
    dc->user_creatable = false;
    dc->hotpluggable = false;
}

static const TypeInfo pio_fabric_info = {
    .name = TYPE_RP2350_PIO_FABRIC,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(RP2350PIOFabric),
    .instance_init = pio_fabric_init,
    .instance_finalize = pio_fabric_finalize,
    .class_init = pio_fabric_class_init,
};

static void pio_register_types(void)
{
    type_register_static(&pio_info);
    type_register_static(&pio_fabric_info);
}
type_init(pio_register_types)
