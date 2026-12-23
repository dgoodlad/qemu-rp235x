/*
 * RP2350 DW_apb_i2c component.
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Register contract: RP2350 datasheet release 8, section 12.2;
 * pico-sdk 079c6f39023649b154152db30f1d781e884879bc, RP2350 i2c.h.
 * Incremental transaction and ideal-digital master/slave component.
 */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-clock.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "hw/core/resettable.h"
#include "hw/i2c/i2c.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"

#define TYPE_RP2350_I2C "rp2350-i2c"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350I2C, RP2350_I2C)

#define FIFO_DEPTH 16
#define CMD_READ (1u << 8)
#define CMD_STOP (1u << 9)
#define CMD_RESTART (1u << 10)
#define IRQ_RX_UNDER (1u << 0)
#define IRQ_RX_OVER (1u << 1)
#define IRQ_RX_FULL (1u << 2)
#define IRQ_TX_OVER (1u << 3)
#define IRQ_TX_EMPTY (1u << 4)
#define IRQ_RD_REQ (1u << 5)
#define IRQ_TX_ABRT (1u << 6)
#define IRQ_RX_DONE (1u << 7)
#define IRQ_ACTIVITY (1u << 8)
#define IRQ_STOP (1u << 9)
#define IRQ_START (1u << 10)
#define IRQ_GEN_CALL (1u << 11)

typedef enum WirePhase {
    WIRE_IDLE, WIRE_BUS_WAIT, WIRE_START_HOLD,
    WIRE_BIT_LOW, WIRE_BIT_WAIT_HIGH, WIRE_BIT_HIGH,
    WIRE_RX_ACK_WAIT,
    WIRE_RESTART_LOW, WIRE_RESTART_WAIT_HIGH, WIRE_RESTART_HIGH,
    WIRE_STOP_LOW, WIRE_STOP_WAIT_HIGH, WIRE_STOP_HIGH,
} WirePhase;

typedef enum WireAddress {
    WIRE_ADDR_NONE, WIRE_ADDR_7,
    WIRE_ADDR_10_FIRST, WIRE_ADDR_10_SECOND, WIRE_ADDR_10_READ,
} WireAddress;

typedef enum SlavePhase {
    SLAVE_IDLE, SLAVE_ADDRESS, SLAVE_ADDRESS_ACK, SLAVE_RX, SLAVE_RX_ACK,
    SLAVE_10_HEADER_ACK, SLAVE_10_LOW,
    SLAVE_TX_WAIT, SLAVE_TX, SLAVE_TX_ACK, SLAVE_TX_DONE,
} SlavePhase;

struct RP2350I2C {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    I2CBus *bus;
    Clock *clk_sys;
    qemu_irq irq;
    qemu_irq dma_request[2]; /* Component eligibility ABI: 0=TX, 1=RX. */
    /* Indices 0=SCL, 1=SDA. Outputs assert low; inputs are resolved levels. */
    qemu_irq drive_low[2];
    bool line_in[2], wire_mode, quick_mode;
    bool reset_asserted; /* External source level, not resettable device state. */
    bool drive_state[2], wire_ack;
    WireAddress wire_address;
    uint16_t wire_tar; /* IC_TAR may change before the address is out. */
    bool wire_bus_busy;
    int64_t wire_start_after;
    uint8_t wire_byte, wire_bit;
    WirePhase wire_phase;
    QEMUTimer *timer;
    uint32_t con, tar, sar, mask, enable;
    uint32_t sticky, abort_source;
    uint32_t dma_cr, dma_tdlr, dma_rdlr;
    uint16_t scl_count[4];
    uint16_t tx[FIFO_DEPTH], rx[FIFO_DEPTH], command;
    unsigned tx_head, tx_count, rx_head, rx_count, tx_tl, rx_tl;
    bool enabled, active, reading, pending, first_rx, rx_ack_pending;
    SlavePhase slave_phase;
    uint8_t slave_byte, slave_bits;
    bool slave_addressed, slave_read, slave_general_call, ack_general_call;
    bool slave_10_selected;
    bool slave_data_nack_only;
    bool slave_rx_disable_pending;
    uint8_t slave_disable_status;
};

static void rp2350_i2c_schedule(RP2350I2C *s);
static void rp2350_i2c_wire_abort(RP2350I2C *s, uint32_t reason);
static void rp2350_i2c_drive(RP2350I2C *s, unsigned line, bool low);

static uint32_t rp2350_i2c_raw(RP2350I2C *s)
{
    uint32_t raw = s->sticky;

    /* RX_FULL clears on requested disable, even while a byte is pending. */
    if ((s->enable & 1) && s->rx_count > s->rx_tl) {
        raw |= IRQ_RX_FULL;
    }
    if (s->enabled && s->tx_count <= s->tx_tl &&
        (!(s->con & (1u << 8)) || !s->pending)) {
        raw |= IRQ_TX_EMPTY;
    }
    return raw;
}

static void rp2350_i2c_update_irq(RP2350I2C *s)
{
    bool dma_active;

    qemu_set_irq(s->irq, (rp2350_i2c_raw(s) & s->mask) != 0);
    /* Stable component eligibility, not a silicon DMA handshake waveform. */
    dma_active = s->enabled && !(s->sticky & IRQ_TX_ABRT);
    qemu_set_irq(s->dma_request[0], dma_active && (s->dma_cr & 2) &&
                 s->tx_count <= s->dma_tdlr);
    qemu_set_irq(s->dma_request[1], dma_active && (s->dma_cr & 1) &&
                 s->rx_count > s->dma_rdlr);
}

static void rp2350_i2c_disable_idle(RP2350I2C *s)
{
    if (!(s->enable & 1) && !s->active && !s->pending &&
        !s->slave_rx_disable_pending) {
        s->enabled = false;
        s->tx_count = s->rx_count = 0;
        s->sticky = s->abort_source = 0;
        s->slave_phase = SLAVE_IDLE;
        s->slave_addressed = false;
        s->slave_general_call = false;
        s->slave_10_selected = false;
        rp2350_i2c_drive(s, 0, false);
        rp2350_i2c_drive(s, 1, false);
    }
}

static void rp2350_i2c_stop(RP2350I2C *s)
{
    if (s->active) {
        if (s->rx_ack_pending) {
            i2c_nack(s->bus);
        }
        i2c_end_transfer(s->bus);
        s->active = s->rx_ack_pending = false;
        s->sticky |= IRQ_STOP;
    }
}

static void rp2350_i2c_abort(RP2350I2C *s, uint32_t reason)
{
    if (s->wire_mode) {
        rp2350_i2c_wire_abort(s, reason);
        return;
    }
    rp2350_i2c_stop(s);
    s->abort_source = reason | (s->tx_count << 23);
    s->tx_count = 0;
    s->sticky |= IRQ_TX_ABRT;
}

static void rp2350_i2c_drive(RP2350I2C *s, unsigned line, bool low)
{
    if (s->drive_state[line] != low) {
        /* Store intent before synchronous resolved-input feedback. */
        s->drive_state[line] = low;
        qemu_set_irq(s->drive_low[line], low);
    }
}

/* Slave aborts flush the FIFO without synthesizing a master STOP. */
static void rp2350_i2c_slave_abort(RP2350I2C *s, uint32_t reason)
{
    s->abort_source = reason | (s->tx_count << 23);
    s->tx_count = s->rx_count = 0;
    s->sticky |= IRQ_TX_ABRT;
}

/* Software must fill, then clear RD_REQ before the documented release.
 * Install the shifter and SDA while SCL is low, before synchronous feedback
 * from releasing SCL can clock the first data bit.
 */
static void rp2350_i2c_slave_transmit(RP2350I2C *s)
{
    if (s->slave_phase != SLAVE_TX_WAIT || !s->tx_count ||
        (s->sticky & (IRQ_RD_REQ | IRQ_TX_ABRT))) {
        return;
    }
    if (s->tx[s->tx_head] & CMD_READ) {
        rp2350_i2c_slave_abort(s, 1u << 15); /* ABRT_SLVRD_INTX */
        return;
    }
    s->slave_byte = s->tx[s->tx_head];
    s->tx_head = (s->tx_head + 1) % FIFO_DEPTH;
    s->tx_count--;
    s->slave_bits = 0;
    s->slave_phase = SLAVE_TX;
    rp2350_i2c_drive(s, 1, !(s->slave_byte & 0x80));
    rp2350_i2c_drive(s, 0, false);
}

static void rp2350_i2c_slave_request(RP2350I2C *s)
{
    s->slave_phase = SLAVE_TX_WAIT;
    s->sticky |= IRQ_RD_REQ;
    rp2350_i2c_drive(s, 0, true);
    rp2350_i2c_drive(s, 1, false);
}

/* Externally clocked target. No timer or transaction-bus callback
 * advances this state. The target owns address/RX ACK; the host owns TX ACK.
 * All SDA changes occur on falling SCL, except data prepared during a hold.
 * Full ten-bit selection survives repeated START for the abbreviated read
 * header; an upper-only match is not selection. STOP ends that context.
 * The RX-full ideal convention extends the low before the filling byte's ACK;
 * its exact ACK-relative silicon phase remains unqualified.
 */
static void rp2350_i2c_slave_edge(RP2350I2C *s, bool high)
{
    switch (s->slave_phase) {
    case SLAVE_ADDRESS:
    case SLAVE_10_LOW:
    case SLAVE_RX:
        if (!high) {
            return;
        }
        s->slave_byte = (s->slave_byte << 1) | s->line_in[1];
        if (++s->slave_bits != 8) {
            return;
        }
        if (s->slave_rx_disable_pending) {
            /* Table 1133: finish the current receiver byte, then NACK.
             * Do not enqueue it or enter the normal ACK/hold path. Install
             * inactive state before releasing drivers through feedback.
             */
            s->slave_rx_disable_pending = false;
            rp2350_i2c_disable_idle(s);
            break;
        }
        if (s->slave_phase == SLAVE_ADDRESS) {
            s->slave_read = s->slave_byte & 1;
            /* 0x00 is general call; 0x01 is the unacknowledged START byte,
             * not a general-call read. Payload uses the ordinary RX path.
             */
            s->slave_general_call = s->slave_byte == 0;
            s->slave_addressed = s->slave_general_call ? s->ack_general_call :
                s->slave_byte != 1 &&
                (s->slave_byte >> 1) == (s->sar & 0x7f);
            s->slave_phase = SLAVE_ADDRESS_ACK;
            if ((s->con & (1u << 3)) && !s->slave_general_call) {
                bool upper = ((s->slave_byte >> 1) & 3) == (s->sar >> 8);

                /* A1 is upper-only matching, before the low byte exists.
                 * Do not mark the target fully addressed or consume FIRST.
                 * R/W=1 needs prior full selection across Sr, not a cold read.
                 */
                s->slave_addressed = s->slave_10_selected &&
                    (s->slave_byte & 0xf9) == 0xf1 && upper;
                s->slave_10_selected = s->slave_addressed;
                if ((s->slave_byte & 0xf9) == 0xf0 && upper) {
                    s->slave_phase = SLAVE_10_HEADER_ACK;
                }
            } else {
                s->slave_10_selected = false;
            }
        } else if (s->slave_phase == SLAVE_10_LOW) {
            s->slave_addressed = s->slave_byte == (s->sar & 0xff);
            s->slave_10_selected = s->slave_addressed;
            s->slave_phase = SLAVE_ADDRESS_ACK;
        } else if (s->slave_data_nack_only) {
            /* Refuse payload only: retain address context for STOP/GEN_CALL,
             * but do not store data or manufacture a master TX abort.
             */
            s->slave_phase = SLAVE_RX_ACK;
        } else {
            uint16_t value = s->slave_byte;

            if (s->first_rx) {
                value |= 1u << 11;
                s->first_rx = false;
            }
            if (s->rx_count < FIFO_DEPTH) {
                s->rx[(s->rx_head + s->rx_count++) % FIFO_DEPTH] = value;
            } else {
                s->sticky |= IRQ_RX_OVER;
            }
            s->slave_phase = SLAVE_RX_ACK;
        }
        s->slave_bits = 0;
        break;
    case SLAVE_10_HEADER_ACK:
        if (!high && s->slave_bits == 0) {
            s->slave_bits = 1;
            rp2350_i2c_drive(s, 1, true);
        } else if (high && s->slave_bits == 1) {
            s->slave_bits = 2;
        } else if (!high && s->slave_bits == 2) {
            s->slave_phase = SLAVE_10_LOW;
            s->slave_bits = s->slave_byte = 0;
            rp2350_i2c_drive(s, 1, false);
        }
        break;
    case SLAVE_ADDRESS_ACK:
    case SLAVE_RX_ACK:
        if (!high && s->slave_bits == 0) {
            s->slave_bits = 1;
            rp2350_i2c_drive(s, 1, s->slave_addressed &&
                           (s->slave_phase == SLAVE_ADDRESS_ACK ||
                            !s->slave_data_nack_only));
            if (s->slave_phase == SLAVE_RX_ACK &&
                !s->slave_data_nack_only &&
                s->rx_count == FIFO_DEPTH && (s->con & (1u << 9))) {
                /* FIFO commit and ACK state precede a possible read/resume.
                 * Never truncate a high clock or wait for an IRQ clear.
                 */
                rp2350_i2c_drive(s, 0, true);
            }
        } else if (high && s->slave_bits == 1) {
            s->slave_bits = 2;
            if (s->slave_phase == SLAVE_ADDRESS_ACK &&
                s->slave_addressed && s->slave_general_call) {
                s->sticky |= IRQ_GEN_CALL;
            }
        } else if (!high && s->slave_bits == 2) {
            bool transmit = s->slave_phase == SLAVE_ADDRESS_ACK &&
                            s->slave_addressed && s->slave_read;

            s->slave_phase = s->slave_addressed ? SLAVE_RX : SLAVE_IDLE;
            s->slave_bits = s->slave_byte = 0;
            rp2350_i2c_drive(s, 1, false);
            if (transmit) {
                /* Explicit single-request rule: discard stale response data.
                 * Conflicting pre-address bulk-prefill prose is unqualified.
                 */
                if (s->tx_count) {
                    rp2350_i2c_slave_abort(s, 1u << 13);
                }
                rp2350_i2c_slave_request(s);
            }
        }
        break;
    case SLAVE_TX:
        if (high) {
            s->slave_bits++;
        } else if (s->slave_bits == 8) {
            s->slave_phase = SLAVE_TX_ACK;
            s->slave_bits = 0;
            rp2350_i2c_drive(s, 1, false);
        } else {
            rp2350_i2c_drive(s, 1,
                             !(s->slave_byte & (0x80 >> s->slave_bits)));
        }
        break;
    case SLAVE_TX_ACK:
        if (high) {
            if (s->line_in[1]) {
                s->sticky |= IRQ_RX_DONE;
                s->slave_phase = SLAVE_TX_DONE;
                if (s->tx_count) {
                    /* The leftover-NACK abort cause is not established.
                     * Do not assign the new-read flush cause to this event.
                     */
                    qemu_log_mask(LOG_UNIMP,
                                  "rp2350-i2c: slave NACK with excess TX data\n");
                }
            } else {
                s->slave_bits = 1;
            }
        } else if (s->slave_bits) {
            if (s->tx_count) {
                s->slave_phase = SLAVE_TX_WAIT;
                rp2350_i2c_slave_transmit(s);
            } else {
                rp2350_i2c_slave_request(s);
            }
        }
        break;
    case SLAVE_IDLE:
    case SLAVE_TX_WAIT:
    case SLAVE_TX_DONE:
        break;
    }
    rp2350_i2c_update_irq(s);
}

static int64_t rp2350_i2c_wire_phase_ns(RP2350I2C *s, bool high)
{
    unsigned index = ((s->con & 6) == 2 ? 0 : 2) + !high;

    /*
     * Quick functional profile keeps every wire phase/peer edge, but queues
     * its finite progress at the current virtual time, without recursion.
     * A held SCL/busy bus/RX backpressure still waits for the real input.
     */
    if (s->quick_mode) {
        return 0;
    }
    /* Ideal phase convention only, not synchronizer/filter/pad latency. */
    return MAX(1, clock_ticks_to_ns(s->clk_sys, MAX(1, s->scl_count[index])));
}

static void rp2350_i2c_wire_delay(RP2350I2C *s, bool high)
{
    timer_mod_ns(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                 rp2350_i2c_wire_phase_ns(s, high));
}

static void rp2350_i2c_wire_stop(RP2350I2C *s)
{
    s->wire_phase = WIRE_STOP_LOW;
    s->pending = true;
    rp2350_i2c_drive(s, 0, true);
    rp2350_i2c_drive(s, 1, true);
    rp2350_i2c_wire_delay(s, false);
}

static void rp2350_i2c_wire_abort(RP2350I2C *s, uint32_t reason)
{
    s->abort_source = reason | (s->tx_count << 23);
    s->tx_count = s->rx_count = 0;
    s->sticky |= IRQ_TX_ABRT;
    s->enable &= ~2u;
    if (s->active) {
        rp2350_i2c_wire_stop(s);
    } else {
        s->pending = false;
        s->wire_phase = WIRE_IDLE;
    }
}

static void rp2350_i2c_wire_lost(RP2350I2C *s)
{
    /* Arbitration is not software ABORT: never synthesize a loser STOP. */
    timer_del(s->timer);
    s->wire_phase = WIRE_IDLE;
    s->active = s->pending = false;
    s->abort_source = (1u << 12) | (s->tx_count << 23);
    s->tx_count = s->rx_count = 0;
    s->sticky |= IRQ_TX_ABRT;
    s->enable &= ~2u;
    rp2350_i2c_drive(s, 0, false);
    rp2350_i2c_drive(s, 1, false);
    rp2350_i2c_disable_idle(s);
    rp2350_i2c_update_irq(s);
}

static void rp2350_i2c_wire_high(RP2350I2C *s)
{
    if (!s->line_in[0]) {
        return;
    }
    if (s->wire_phase == WIRE_BIT_WAIT_HIGH) {
        s->wire_phase = WIRE_BIT_HIGH;
        if (s->wire_bit < 8) {
            if (!s->wire_address && s->reading) {
                s->wire_byte = (s->wire_byte << 1) | s->line_in[1];
            } else if (!s->drive_state[1] && !s->line_in[1]) {
                rp2350_i2c_wire_lost(s);
                return;
            }
        } else if (s->wire_address || !s->reading) {
            /* The ninth bit belongs to the receiver, not arbitration. */
            s->wire_ack = !s->line_in[1];
        }
        rp2350_i2c_wire_delay(s, true);
    } else if (s->wire_phase == WIRE_RESTART_WAIT_HIGH) {
        s->wire_phase = WIRE_RESTART_HIGH;
        rp2350_i2c_wire_delay(s, true);
    } else if (s->wire_phase == WIRE_STOP_WAIT_HIGH) {
        s->wire_phase = WIRE_STOP_HIGH;
        rp2350_i2c_wire_delay(s, true);
    }
}

static void rp2350_i2c_wire_bit(RP2350I2C *s)
{
    bool receive = !s->wire_address && s->reading;

    s->wire_phase = WIRE_BIT_LOW;
    rp2350_i2c_drive(s, 0, true);
    rp2350_i2c_drive(s, 1, receive ? s->wire_bit == 8 && s->wire_ack :
                        s->wire_bit < 8 &&
                        !(s->wire_byte & (0x80 >> s->wire_bit)));
    rp2350_i2c_wire_delay(s, false);
}

static void rp2350_i2c_wire_start(RP2350I2C *s)
{
    if (s->wire_bus_busy || !s->line_in[0] || !s->line_in[1]) {
        s->wire_phase = WIRE_BUS_WAIT;
        return;
    }
    if (qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) < s->wire_start_after) {
        s->wire_phase = WIRE_BUS_WAIT;
        timer_mod_ns(s->timer, s->wire_start_after);
        return;
    }
    s->active = true;
    s->wire_phase = WIRE_START_HOLD;
    rp2350_i2c_drive(s, 1, true);
    rp2350_i2c_wire_delay(s, true);
}

static void rp2350_i2c_wire_rx_ack(RP2350I2C *s)
{
    bool last = (s->command & CMD_STOP) || (s->enable & 2);

    if (!last && !s->tx_count) {
        /* The next command decides ACK versus NACK-before-repeated-START. */
        s->wire_phase = WIRE_RX_ACK_WAIT;
        return;
    }
    s->wire_ack = !last && (s->tx[s->tx_head] & CMD_READ) &&
                  !(s->tx[s->tx_head] & CMD_RESTART);
    rp2350_i2c_wire_bit(s);
}

static void rp2350_i2c_wire_schedule(RP2350I2C *s)
{
    uint16_t command = s->tx[s->tx_head];
    bool reading = command & CMD_READ;
    bool ten_bit = s->con & 0x10;
    bool restart = s->active && ((command & CMD_RESTART) ||
                                reading != s->reading);

    if (s->wire_phase == WIRE_RX_ACK_WAIT) {
        rp2350_i2c_wire_rx_ack(s);
        rp2350_i2c_update_irq(s);
        return;
    }
    if (reading && s->rx_count == FIFO_DEPTH && (s->con & (1u << 9))) {
        return;
    }
    /* Unsupported wire modes cannot silently become successful writes. */
    if (!(s->con & 1) || (s->tar & ~(ten_bit ? 0x3ff : 0x7f)) ||
        ((s->con & 6) != 2 && (s->con & 6) != 4)) {
        qemu_log_mask(LOG_UNIMP, "rp2350-i2c: unsupported wire mode\n");
        return;
    }
    if (ten_bit && reading && !(s->con & 0x20)) {
        rp2350_i2c_wire_abort(s, 1u << 10); /* ABRT_10B_RD_NORSTRT */
        return;
    }
    if (restart && !(s->con & 0x20) && !reading && !s->reading) {
        /* Preserve the queued command across same-direction STOP/START. */
        rp2350_i2c_wire_stop(s);
        return;
    }

    if (restart && !(s->con & 0x20)) {
        qemu_log_mask(LOG_UNIMP, "rp2350-i2c: unsupported direction change\n");
        return;
    }
    s->command = command;
    s->tx_head = (s->tx_head + 1) % FIFO_DEPTH;
    s->tx_count--;
    s->pending = true;
    s->wire_bit = 0;
    s->wire_address = !s->active || restart ?
                      (ten_bit ? WIRE_ADDR_10_FIRST : WIRE_ADDR_7) :
                      WIRE_ADDR_NONE;
    s->reading = reading;
    if (s->wire_address) {
        s->wire_tar = s->tar;
        s->first_rx = reading;
        s->wire_byte = ten_bit ? 0xf0 | ((s->tar >> 7) & 6) :
                       (s->tar << 1) | reading;
    } else {
        s->wire_byte = reading ? 0 : command & 0xff;
    }
    if (restart) {
        s->wire_phase = WIRE_RESTART_LOW;
        rp2350_i2c_drive(s, 0, true);
        rp2350_i2c_drive(s, 1, false);
        rp2350_i2c_wire_delay(s, false);
    } else if (s->active) {
        rp2350_i2c_wire_bit(s);
    } else {
        rp2350_i2c_wire_start(s);
    }
    rp2350_i2c_update_irq(s);
}

static void rp2350_i2c_wire_tick(RP2350I2C *s)
{
    switch (s->wire_phase) {
    case WIRE_BUS_WAIT:
        rp2350_i2c_wire_start(s);
        break;
    case WIRE_RESTART_LOW:
        s->wire_phase = WIRE_RESTART_WAIT_HIGH;
        rp2350_i2c_drive(s, 0, false);
        rp2350_i2c_wire_high(s);
        break;
    case WIRE_RESTART_HIGH:
        s->wire_phase = WIRE_START_HOLD;
        rp2350_i2c_drive(s, 1, true);
        rp2350_i2c_wire_delay(s, true);
        break;
    case WIRE_START_HOLD:
        rp2350_i2c_wire_bit(s);
        break;
    case WIRE_BIT_LOW:
        s->wire_phase = WIRE_BIT_WAIT_HIGH;
        rp2350_i2c_drive(s, 0, false);
        rp2350_i2c_wire_high(s);
        break;
    case WIRE_BIT_HIGH:
        rp2350_i2c_drive(s, 0, true);
        if (++s->wire_bit <= 8) {
            if (s->wire_bit == 8 && !s->wire_address && s->reading) {
                uint16_t value = s->wire_byte;

                if (s->first_rx) {
                    value |= 1u << 11;
                    s->first_rx = false;
                }
                if (s->rx_count < FIFO_DEPTH) {
                    s->rx[(s->rx_head + s->rx_count++) % FIFO_DEPTH] = value;
                } else {
                    s->sticky |= IRQ_RX_OVER;
                }
                rp2350_i2c_wire_rx_ack(s);
            } else {
                rp2350_i2c_wire_bit(s);
            }
        } else if (!s->wire_ack && (s->wire_address || !s->reading)) {
            uint32_t reason;

            if (s->wire_address == WIRE_ADDR_10_READ) {
                /* A3 NACK cause is not established by the pinned sources. */
                qemu_log_mask(LOG_UNIMP,
                              "rp2350-i2c: ten-bit read-header NACK\n");
                break;
            }
            reason = s->wire_address == WIRE_ADDR_7 ? 1 :
                     s->wire_address == WIRE_ADDR_10_SECOND ? 1u << 2 :
                     s->wire_address ? 1u << 1 : 1u << 3;

            rp2350_i2c_wire_abort(s, reason);
        } else if (s->wire_address) {
            s->wire_bit = 0;
            if (s->wire_address == WIRE_ADDR_10_FIRST) {
                s->wire_address = WIRE_ADDR_10_SECOND;
                s->wire_byte = s->wire_tar & 0xff;
                rp2350_i2c_wire_bit(s);
            } else if (s->wire_address == WIRE_ADDR_10_SECOND && s->reading) {
                s->wire_address = WIRE_ADDR_10_READ;
                s->wire_byte = 0xf1 | ((s->wire_tar >> 7) & 6);
                s->wire_phase = WIRE_RESTART_LOW;
                rp2350_i2c_drive(s, 1, false);
                rp2350_i2c_wire_delay(s, false);
            } else {
                s->wire_address = WIRE_ADDR_NONE;
                s->wire_byte = s->reading ? 0 : s->command & 0xff;
                rp2350_i2c_wire_bit(s);
            }
        } else if (s->enable & 2) {
            rp2350_i2c_wire_abort(s, 1u << 16);
        } else if (s->command & CMD_STOP) {
            rp2350_i2c_wire_stop(s);
        } else {
            s->pending = false;
            s->wire_phase = WIRE_IDLE;
            /* Empty TX retains ownership and SCL low, not an implicit STOP. */
            rp2350_i2c_schedule(s);
        }
        break;
    case WIRE_STOP_LOW:
        s->wire_phase = WIRE_STOP_WAIT_HIGH;
        rp2350_i2c_drive(s, 0, false);
        rp2350_i2c_wire_high(s);
        break;
    case WIRE_STOP_HIGH:
        s->wire_phase = WIRE_IDLE;
        s->active = s->pending = false;
        rp2350_i2c_drive(s, 1, false);
        rp2350_i2c_disable_idle(s);
        rp2350_i2c_schedule(s);
        break;
    default:
        break;
    }
    rp2350_i2c_update_irq(s);
}

static void rp2350_i2c_schedule(RP2350I2C *s)
{
    uint16_t command;
    unsigned clocks, index;
    int64_t delay;
    bool restart;
    bool ack_wait = s->wire_mode && s->wire_phase == WIRE_RX_ACK_WAIT;

    if (!s->enabled || (s->pending && !ack_wait) ||
        (!s->tx_count && !(ack_wait && (s->enable & 2))) ||
        (s->enable & 4) || (s->sticky & IRQ_TX_ABRT) ||
        !clock_get(s->clk_sys)) {
        return;
    }
    if (s->wire_mode) {
        rp2350_i2c_wire_schedule(s);
        return;
    }
    command = s->tx[s->tx_head];
    /* Retain the read command until software makes RX space available. */
    if ((command & CMD_READ) && s->rx_count == FIFO_DEPTH &&
        (s->con & (1u << 9))) {
        return;
    }
    restart = s->active && ((command & CMD_RESTART) ||
                           !!(command & CMD_READ) != s->reading);
    /* Do not turn unsupported modes into successful 7-bit transactions. */
    if (!(s->con & 1) || (s->con & 0x10) || (s->tar & ~0x7f) ||
        ((s->con & 6) != 2 && (s->con & 6) != 4) ||
        (restart && !(s->con & 0x20))) {
        qemu_log_mask(LOG_UNIMP, "rp2350-i2c: unsupported transaction mode\n");
        return;
    }
    s->command = command;
    s->tx_head = (s->tx_head + 1) % FIFO_DEPTH;
    s->tx_count--;
    s->pending = true;
    index = (s->con & 6) == 2 ? 0 : 2;
    clocks = s->scl_count[index] + s->scl_count[index + 1];
    /*
     * Transaction-level scheduling only. Address/data take virtual time,
     * never MMIO call count. This is not the digital latency/filter model.
     */
    delay = s->quick_mode ? 0 :
        MAX(1, clock_ticks_to_ns(s->clk_sys, (uint64_t)MAX(1, clocks) *
                                ((!s->active || restart) ? 18 : 9)));
    timer_mod_ns(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + delay);
    rp2350_i2c_update_irq(s);
}

static void rp2350_i2c_complete(void *opaque)
{
    RP2350I2C *s = opaque;
    uint16_t command = s->command;
    bool reading = command & CMD_READ;
    bool restart = s->active && ((command & CMD_RESTART) ||
                                reading != s->reading);

    if (s->wire_mode) {
        rp2350_i2c_wire_tick(s);
        return;
    }
    s->pending = false;
    if (!s->active || restart) {
        if (s->rx_ack_pending) {
            i2c_nack(s->bus);
            s->rx_ack_pending = false;
        }
        s->sticky |= IRQ_START | IRQ_ACTIVITY;
        if (i2c_start_transfer(s->bus, s->tar, reading)) {
            rp2350_i2c_abort(s, 1); /* ABRT_7B_ADDR_NOACK */
            goto done;
        }
        s->active = true;
        s->reading = reading;
        s->first_rx = reading;
    }
    if (reading) {
        uint16_t value = i2c_recv(s->bus);

        if (s->first_rx) {
            value |= 1u << 11;
            s->first_rx = false;
        }
        s->rx_ack_pending = true;
        if (s->rx_count < FIFO_DEPTH) {
            s->rx[(s->rx_head + s->rx_count++) % FIFO_DEPTH] = value;
        } else {
            s->sticky |= IRQ_RX_OVER;
        }
    } else if (i2c_send(s->bus, command & 0xff)) {
        rp2350_i2c_abort(s, 1u << 3); /* ABRT_TXDATA_NOACK */
        goto done;
    }
    if (command & CMD_STOP) {
        rp2350_i2c_stop(s);
    }
    /* No STOP on an empty command FIFO: retain the active transaction. */
done:
    if (s->enable & 2) {
        rp2350_i2c_abort(s, 1u << 16); /* ABRT_USER_ABRT */
        s->enable &= ~2u;
    }
    rp2350_i2c_disable_idle(s);
    rp2350_i2c_schedule(s);
    rp2350_i2c_update_irq(s);
}

static uint64_t rp2350_i2c_read(void *opaque, hwaddr addr, unsigned size)
{
    RP2350I2C *s = opaque;
    uint32_t value;

    addr &= 0xfff; /* The atomic addresses read the same register. */
    /* Integration policy: held action reads must not mutate cold state. */
    if (device_is_in_reset(DEVICE(s)) &&
        (addr == 0x10 || (addr >= 0x40 && addr <= 0x68))) {
        return 0;
    }
    switch (addr) {
    case 0x00: return s->con;
    case 0x04: return s->tar;
    case 0x08: return s->sar;
    case 0x10:
        if (!s->rx_count) {
            s->sticky |= IRQ_RX_UNDER;
            value = 0;
        } else {
            value = s->rx[s->rx_head];
            s->rx_head = (s->rx_head + 1) % FIFO_DEPTH;
            s->rx_count--;
            if (s->slave_phase == SLAVE_RX_ACK && s->drive_state[0]) {
                /* The ACK is already prepared. Releasing SCL may immediately
                 * feed its rising edge back through the synchronous resolver.
                 */
                rp2350_i2c_drive(s, 0, false);
            }
        }
        rp2350_i2c_schedule(s);
        rp2350_i2c_update_irq(s);
        return value;
    case 0x14: case 0x18: case 0x1c: case 0x20:
        return s->scl_count[(addr - 0x14) / 4];
    case 0x2c: return rp2350_i2c_raw(s) & s->mask;
    case 0x30: return s->mask;
    case 0x34: return rp2350_i2c_raw(s);
    case 0x38: return s->rx_tl;
    case 0x3c: return s->tx_tl;
    case 0x40:
        value = s->sticky != 0;
        s->sticky = s->active ? IRQ_ACTIVITY : 0;
        s->abort_source = 0;
        rp2350_i2c_slave_transmit(s);
        rp2350_i2c_update_irq(s);
        return value;
    case 0x44: case 0x48: case 0x4c: case 0x50: case 0x54:
    case 0x58: case 0x5c: case 0x60: case 0x64: case 0x68: {
        unsigned bit = (addr - 0x44) / 4;
        static const unsigned bits[] = { 0, 1, 3, 5, 6, 7, 8, 9, 10, 11 };

        value = !!(s->sticky & (1u << bits[bit]));
        s->sticky &= ~(1u << bits[bit]);
        if (addr == 0x54) {
            s->abort_source = 0;
        }
        if (s->active) {
            s->sticky |= IRQ_ACTIVITY;
        }
        rp2350_i2c_slave_transmit(s);
        rp2350_i2c_update_irq(s);
        return value;
    }
    case 0x6c: return s->enable;
    case 0x70:
        return (s->tx_count < FIFO_DEPTH ? 2 : 0) |
               (!s->tx_count ? 4 : 0) | (s->rx_count ? 8 : 0) |
               (s->rx_count == FIFO_DEPTH ? 16 : 0) |
               (s->active || s->pending ? 0x21 : 0) |
               (s->slave_phase != SLAVE_IDLE ? 0x41 : 0);
    case 0x74: return s->tx_count;
    case 0x78: return s->rx_count;
    case 0x80: return s->abort_source;
    case 0x84: return s->slave_data_nack_only;
    case 0x88: return s->dma_cr;
    case 0x8c: return s->dma_tdlr;
    case 0x90: return s->dma_rdlr;
    case 0x98: return s->ack_general_call;
    case 0x9c: return s->enabled ? 1 : s->slave_disable_status;
    case 0xf4: return 0;
    case 0xf8: return 0x3230312a;
    case 0xfc: return 0x44570140;
    default:
        qemu_log_mask(LOG_UNIMP, "rp2350-i2c: unimplemented read 0x%"
                      HWADDR_PRIx "\n", addr);
        return 0;
    }
}

static void rp2350_i2c_write(void *opaque, hwaddr addr, uint64_t value,
                             unsigned size)
{
    RP2350I2C *s = opaque;

    /* Held bus-access disposition is emulator policy, not a silicon claim. */
    if (device_is_in_reset(DEVICE(s))) {
        return;
    }
    /*
     * Datasheet 2.1.3: a bus interposer turns a write to an XOR, SET or CLR
     * address into a read and a write, so the read has its usual side effects.
     */
    if (addr >> 12) {
        uint32_t old = rp2350_i2c_read(s, addr, size);

        value = addr < 0x2000 ? old ^ value :
                addr < 0x3000 ? old | value : old & ~value;
        addr &= 0xfff;
    }
    /*
     * Configuration is writable while IC_ENABLE[0] is 0, even if the last
     * transfer still has to finish: software need not wait for its STOP.
     */
    switch (addr) {
    case 0x00:
        if (!(s->enable & 1)) {
            s->con = value & 0x3ff;
        }
        break;
    case 0x04:
        if (!(s->enable & 1)) {
            s->tar = value & 0x1fff;
        }
        break;
    case 0x08:
        if (!(s->enable & 1)) {
            s->sar = value & 0x3ff;
        }
        break;
    case 0x10:
        if (s->enabled && !(s->sticky & IRQ_TX_ABRT)) {
            if (s->tx_count == FIFO_DEPTH) {
                s->sticky |= IRQ_TX_OVER;
            } else {
                unsigned tail = (s->tx_head + s->tx_count++) % FIFO_DEPTH;

                s->tx[tail] = value & 0x7ff;
            }
        }
        break;
    case 0x14: case 0x18: case 0x1c: case 0x20:
        if (!(s->enable & 1)) {
            s->scl_count[(addr - 0x14) / 4] = value & 0xffff;
        }
        break;
    case 0x30:
        s->mask = value & 0xfff;
        break;
    case 0x38:
        s->rx_tl = MIN(value & 0xff, FIFO_DEPTH - 1);
        break;
    case 0x3c:
        s->tx_tl = MIN(value & 0xff, FIFO_DEPTH - 1);
        break;
    case 0x6c: {
        bool request_abort = (s->enable & 1) && (value & 2) && (s->con & 1);

        /* Capability refusal, not a guest abort or silicon clock-gate model.
         * Held accesses returned above; reject before enable-side effects.
         */
        if ((value & 1) && !clock_get(s->clk_sys)) {
            fprintf(stderr, "rp2350-i2c: unsupported clk_sys enable at zero clock\n");
            exit(EXIT_FAILURE);
        }
        if (!(value & 1) && s->enabled &&
            (s->slave_phase == SLAVE_ADDRESS ||
             (s->slave_phase == SLAVE_RX && s->slave_addressed)) &&
            s->slave_bits) {
            /* Tables 1133/1145: finish receiving the current address or
             * payload byte, then NACK. Address reception is potentially busy
             * regardless of matching, but has not entered the data phase.
             * The post-address transmitter diagnostic is not derived here.
             */
            s->slave_rx_disable_pending = true;
            s->slave_disable_status = s->slave_phase == SLAVE_ADDRESS ? 2 : 6;
        }
        /* If the last transfer kept the controller busy, flush it only now. */
        if ((value & 1) && !(s->enable & 1)) {
            s->tx_count = s->rx_count = 0;
        }
        /* Software cannot clear an abort while the current command finishes. */
        s->enable = (value & 5) | (s->enable & 2);
        if (request_abort) {
            s->enable |= 2;
        }
        if (value & 1) {
            s->enabled = true;
            s->slave_rx_disable_pending = false;
            s->slave_disable_status = 0;
        }
        if ((s->enable & 2) && !s->pending) {
            rp2350_i2c_abort(s, 1u << 16); /* ABRT_USER_ABRT */
            s->enable &= ~2u;
        }
        rp2350_i2c_disable_idle(s);
        break;
    }
    case 0x84:
        if (!(s->enable & 1) && s->slave_phase == SLAVE_IDLE) {
            s->slave_data_nack_only = value & 1;
        }
        break;
    case 0x88:
        s->dma_cr = value & 3;
        break;
    case 0x8c:
        s->dma_tdlr = value & 15;
        break;
    case 0x90:
        s->dma_rdlr = value & 15;
        break;
    case 0x98:
        s->ack_general_call = value & 1;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "rp2350-i2c: unimplemented write 0x%"
                      HWADDR_PRIx "\n", addr);
    }
    rp2350_i2c_slave_transmit(s);
    rp2350_i2c_schedule(s);
    rp2350_i2c_update_irq(s);
}

static const MemoryRegionOps rp2350_i2c_ops = {
    .read = rp2350_i2c_read,
    .write = rp2350_i2c_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void rp2350_i2c_reset(DeviceState *dev)
{
    RP2350I2C *s = RP2350_I2C(dev);

    timer_del(s->timer);
    if (s->active && !s->wire_mode) {
        i2c_end_transfer(s->bus);
    }
    s->con = 0x65;
    s->tar = 0x55;
    s->sar = 0x55;
    s->mask = 0x8ff;
    s->enable = 0;
    s->sticky = s->abort_source = 0;
    s->dma_cr = s->dma_tdlr = s->dma_rdlr = 0;
    s->scl_count[0] = 0x28;
    s->scl_count[1] = 0x2f;
    s->scl_count[2] = 6;
    s->scl_count[3] = 0x0d;
    s->tx_head = s->tx_count = s->rx_head = s->rx_count = 0;
    s->tx_tl = s->rx_tl = 0;
    s->enabled = s->active = s->pending = s->reading = false;
    s->first_rx = s->rx_ack_pending = false;
    s->wire_address = WIRE_ADDR_NONE;
    s->wire_phase = WIRE_IDLE;
    s->wire_bus_busy = false;
    s->wire_start_after = 0;
    s->slave_phase = SLAVE_IDLE;
    s->slave_bits = s->slave_byte = 0;
    s->slave_addressed = s->slave_read = false;
    s->slave_general_call = false;
    s->slave_10_selected = false;
    s->ack_general_call = true;
    s->slave_data_nack_only = false;
    s->slave_rx_disable_pending = false;
    s->slave_disable_status = 0;
    for (unsigned i = 0; i < 2; i++) {
        s->drive_state[i] = false;
        qemu_set_irq(s->drive_low[i], 0);
        qemu_set_irq(s->dma_request[i], 0);
    }
    qemu_set_irq(s->irq, 0);
}

static void rp2350_i2c_line_in(void *opaque, int line, int level)
{
    RP2350I2C *s = opaque;
    bool old = s->line_in[line];

    s->line_in[line] = !!level;
    /*
     * device_is_in_reset() resolves the Resettable interface by name on each
     * call, and this runs for every published pin change. Read the same
     * DeviceState reset count directly (device_get_reset_state()).
     */
    if (!s->wire_mode || s->parent_obj.parent_obj.reset.count > 0) {
        return;
    }
    if (line == 1 && old != !!level && s->line_in[0]) {
        /*
         * A data-one high is not idle. Software cause clear cannot release
         * another master's ownership; only an observed STOP does so.
         */
        s->wire_bus_busy = !level;
        if (level) {
            s->wire_start_after = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                  rp2350_i2c_wire_phase_ns(s, false);
        }
        if (s->enabled) {
            if (!level) {
                s->sticky |= IRQ_START | IRQ_ACTIVITY;
            } else if ((s->con & 1) || !(s->con & 0x80) ||
                       (s->slave_addressed && !s->slave_general_call)) {
                /* Addressed-only STOP explicitly excludes ACKed general call. */
                s->sticky |= IRQ_STOP;
            }
            if (!(s->con & 0x41)) {
                if (level) {
                    s->slave_10_selected = false;
                }
                s->slave_phase = level ? SLAVE_IDLE : SLAVE_ADDRESS;
                s->slave_bits = s->slave_byte = 0;
                s->slave_addressed = s->slave_read = false;
                s->slave_general_call = false;
                s->first_rx = true;
                rp2350_i2c_drive(s, 0, false);
                rp2350_i2c_drive(s, 1, false);
                if (level && s->slave_rx_disable_pending) {
                    /* Table 1145 also covers STOP before the pending NACK.
                     * The external STOP must not strand the pending state.
                     */
                    s->slave_rx_disable_pending = false;
                    rp2350_i2c_disable_idle(s);
                }
            }
            rp2350_i2c_update_irq(s);
        }
    }
    if (!s->enabled) {
        return;
    }
    if (!(s->con & 1)) {
        if (!(s->con & 0x40) && line == 0 && old != !!level) {
            rp2350_i2c_slave_edge(s, !!level);
        }
        return;
    }
    if (s->wire_phase == WIRE_BUS_WAIT) {
        rp2350_i2c_wire_start(s);
    } else if (line == 0 && level) {
        rp2350_i2c_wire_high(s);
    } else if (s->wire_phase == WIRE_BIT_HIGH && s->wire_bit < 8 &&
               (s->wire_address || !s->reading) &&
               s->line_in[0] && !s->drive_state[1] && !s->line_in[1]) {
        rp2350_i2c_wire_lost(s);
    }
}

static void rp2350_i2c_reset_in(void *opaque, int line, int level)
{
    RP2350I2C *s = opaque;
    bool asserted = !!level;

    if (s->reset_asserted == asserted) {
        return;
    }
    /* Do not clear this source level in the cold reset callback: another
     * reset source may pulse while the external input remains asserted.
     */
    s->reset_asserted = asserted;
    if (asserted) {
        resettable_assert_reset(OBJECT(s), RESET_TYPE_COLD);
    } else {
        resettable_release_reset(OBJECT(s), RESET_TYPE_COLD);
    }
}

static void rp2350_i2c_finalize(Object *obj)
{
    timer_free(RP2350_I2C(obj)->timer);
}

static void rp2350_i2c_clock_update(void *opaque, ClockEvent event)
{
    RP2350I2C *s = opaque;

    /* ClockUpdate is delivered only for a changed effective input period.
     * Construction has no protocol work; held reset admits inert changes.
     * Runtime clock propagation must be serialized outside device callbacks.
     */
    if (!qdev_is_realized(DEVICE(s)) || device_is_in_reset(DEVICE(s))) {
        return;
    }
    if (!s->enabled && !(s->enable & 3) && !s->tx_count && !s->rx_count &&
        !s->active && !s->pending && !s->rx_ack_pending &&
        s->wire_phase == WIRE_IDLE && s->slave_phase == SLAVE_IDLE &&
        !s->slave_rx_disable_pending && !s->slave_addressed &&
        !s->slave_10_selected && !s->drive_state[0] && !s->drive_state[1] &&
        !timer_pending(s->timer) &&
        (s->wire_mode ? s->wire_start_after <=
                       qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) :
                       !i2c_bus_busy(s->bus))) {
        return;
    }
    /* No rollback, STOP, output release, abort bit or in-process recovery. */
    fprintf(stderr, "rp2350-i2c: unsupported clk_sys transition outside reset "
            "or disabled-empty boundary\n");
    exit(EXIT_FAILURE);
}

static void rp2350_i2c_init(Object *obj)
{
    RP2350I2C *s = RP2350_I2C(obj);

    memory_region_init_io(&s->mmio, obj, &rp2350_i2c_ops, s,
                          TYPE_RP2350_I2C, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    qdev_init_gpio_in_named(DEVICE(obj), rp2350_i2c_reset_in, "reset-in", 1);
    qdev_init_gpio_in_named(DEVICE(obj), rp2350_i2c_line_in, "line-in", 2);
    qdev_init_gpio_out_named(DEVICE(obj), s->drive_low, "drive-low", 2);
    qdev_init_gpio_out_named(DEVICE(obj), s->dma_request, "dma-request", 2);
    s->line_in[0] = s->line_in[1] = true;
    s->clk_sys = qdev_init_clock_in(DEVICE(obj), "clk_sys",
                                   rp2350_i2c_clock_update, s, ClockUpdate);
    s->bus = i2c_init_bus(DEVICE(obj), "i2c");
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, rp2350_i2c_complete, s);
}

static const VMStateDescription rp2350_i2c_vmstate = {
    .name = TYPE_RP2350_I2C,
    .unmigratable = true,
};

static const Property rp2350_i2c_properties[] = {
    DEFINE_PROP_BOOL("wire-mode", RP2350I2C, wire_mode, false),
    DEFINE_PROP_BOOL("quick-mode", RP2350I2C, quick_mode, false),
};

static void rp2350_i2c_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    device_class_set_legacy_reset(dc, rp2350_i2c_reset);
    device_class_set_props(dc, rp2350_i2c_properties);
    dc->vmsd = &rp2350_i2c_vmstate;
    dc->desc = "RP2350 I2C transaction component (partial)";
}

static const TypeInfo rp2350_i2c_info = {
    .name = TYPE_RP2350_I2C,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350I2C),
    .instance_init = rp2350_i2c_init,
    .instance_finalize = rp2350_i2c_finalize,
    .class_init = rp2350_i2c_class_init,
};

static void rp2350_i2c_register_types(void)
{
    type_register_static(&rp2350_i2c_info);
}
type_init(rp2350_i2c_register_types)
