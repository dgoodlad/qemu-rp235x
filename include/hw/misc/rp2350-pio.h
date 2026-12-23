/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_RP2350_PIO_H
#define HW_RP2350_PIO_H

#include "hw/core/sysbus.h"
#include "hw/core/clock.h"
#include "qapi/qapi-types-common.h"
#include "hw/dma/rp2350-dma.h"
#include "qemu/notify.h"
#include "qemu/timer.h"

#define TYPE_RP2350_PIO "rp2350-pio"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350PIO, RP2350_PIO)
#define TYPE_RP2350_PIO_FABRIC "rp2350-pio-fabric"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350PIOFabric, RP2350_PIO_FABRIC)

/* Sink indirection keeps the component usable without the native DMA device.
 * Signatures match the DMA entry points; no data travels here. */
typedef struct RP2350PIODREQSink {
    bool (*offer)(DeviceState *, unsigned, uint64_t);
    bool (*access)(DeviceState *, unsigned, uint64_t, uint64_t, MemTxAttrs);
    void (*invalidated)(DeviceState *, unsigned, uint64_t);
} RP2350PIODREQSink;

typedef struct RP2350PIODREQ {
    RP2350PIO *pio;
    DeviceState *sink;
    const RP2350PIODREQSink *sink_ops;
    unsigned sm, source, offered;
    int channel;
    uint64_t generation, token;
    MemTxAttrs attrs;
    bool tx, bound, blocked, issued, accessed;
    bool offering, accessing, end_pending;
} RP2350PIODREQ;

extern const RP2350DMARequestOps rp2350_pio_request_ops;
/* Board-time attachment, before guest selection. Returns registration opaque. */
RP2350PIODREQ *rp2350_pio_request_attach(RP2350PIO *pio, unsigned sm,
    bool tx, DeviceState *sink, const RP2350PIODREQSink *ops);
/* Only when PIO and its DMA sink reset together. */
void rp2350_pio_retire_dreq(RP2350PIO *pio);
/* BQL-owned live input/cross-PIO partition; native owns mux/DREQ policy. */
void rp2350_pio_set_security(RP2350PIO *pio, bool nonsecure,
                            uint64_t gpio_nonsecure_mask);

typedef struct RP2350PIOSM {
    uint32_t clkdiv, execctrl, shiftctrl, pinctrl;
    uint32_t x, y;
    uint32_t isr, osr, rx[8], tx[8];
    uint32_t sticky_mask, sticky_value;
    uint32_t div_remaining;
    uint16_t div_fraction;
    uint16_t instruction, forced_instruction, exec_instruction;
    uint8_t pc, delay, in_count, out_count, rx_head, rx_count, tx_head, tx_count;
    bool active, pending_push, forced_active;
    bool forced_enter;
    bool exec_pending, exec_active;
    bool sticky_pindirs;
} RP2350PIOSM;

struct RP2350PIO {
    SysBusDevice parent_obj;
    RP2350PIOFabric *fabric;
    unsigned block_index;
    bool in_edge;
    bool in_tick;
    /* A pulse is being tried and may be undone (idle fast path). */
    bool probing;
    bool held_reset;
    /* Diagnostic sequence survives guest reset; never drives device work. */
    uint64_t rx_trace_sequence, rx_trace_reads;
    Notifier rx_trace_exit;
    /* Externally supplied live policy; PIO reset does not own ACCESSCTRL. */
    bool nonsecure;
    uint64_t gpio_nonsecure_mask;
    MemoryRegion mmio;
    Clock *clk_sys;
    QEMUTimer *timer;
    int64_t clock_epoch_ns;
    uint64_t clock_cycles;
    uint32_t clock_phase; /* Fractional cycle numerator, denominator 1e9. */
    uint64_t input;
    uint32_t ctrl, pins, oe, sync_bypass, gpiobase;
    uint64_t published_pins, published_oe;
    uint32_t fdebug;
    uint32_t inte[2], intf[2];
    uint8_t irq, irq_set, irq_clear;
    bool irq_level[2]; /* Last level driven on irq_out. */
    uint32_t sync[2];
    uint16_t instr[32];
    RP2350PIOSM sm[4];
    RP2350PIODREQ dreq[8];
    qemu_irq pin_out[48], oe_out[48];
    qemu_irq irq_out[2];
    qemu_irq hstx_source[8];
};

/*
 * Fast profile only: a receiver of a bit-serial output (data plus clock pin)
 * that can take the bits without pad, IO or other-peripheral propagation.
 * qualify() reports whether nothing else observes the two pins now; pin()
 * receives each level change of those pins in publication order.
 */
typedef struct RP2350PIOSerialSink {
    bool (*qualify)(void *opaque);
    void (*pin)(void *opaque, unsigned gpio, bool level);
} RP2350PIOSerialSink;

void rp2350_pio_set_serial_sink(RP2350PIOFabric *fabric, unsigned clock_gpio,
                                unsigned data_gpio,
                                const RP2350PIOSerialSink *ops, void *opaque);

/*
 * Opt-in deadline coalescing (docs/specs/rp2350-pio.rst). Off keeps the
 * reference schedule. Shadow keeps it too: it predicts, at each cycle, which
 * later cycles a coalescing build would defer, then checks every prediction,
 * entry horizon and timer event against what the reference actually does.
 */
enum {
    PIO_COALESCE_OFF,
    PIO_COALESCE_SHADOW,
    PIO_COALESCE_SKIP, /* Exploratory: defers predicted silent cycles. */
    PIO_COALESCE_LOOKAHEAD, /* Skip, running quiet stretches in one step. */
    PIO_COALESCE_LOOKAHEAD_CHECK, /* Also replay and compare every cycle. */
    PIO_COALESCE_MODES
};
extern const char *const rp2350_pio_coalesce_names[PIO_COALESCE_MODES];

/* Entry kinds, for telemetry. */
enum {
    PIO_ENTRY_MMIO_READ, PIO_ENTRY_MMIO_WRITE, PIO_ENTRY_DMA_READ,
    PIO_ENTRY_DMA_WRITE, PIO_ENTRY_INPUT, PIO_ENTRY_DREQ, PIO_ENTRY_SECURITY,
    PIO_ENTRY_RESET, PIO_ENTRY_CLOCK, PIO_ENTRY_PSM, PIO_ENTRY_TIMER_ARM,
    PIO_ENTRY_OTHER, PIO_ENTRY_ACCESS, PIO_ENTRY_STOP, PIO_ENTRY_KINDS
};

/*
 * Where a device access comes from: the executing CPU, a virtual-clock timer
 * callback, a bottom half, another clock's timer callback, the vCPU thread
 * outside all of these, or none of them (a host thread's own work).
 */
enum {
    PIO_ACCESS_CPU, PIO_ACCESS_VTIMER, PIO_ACCESS_BH, PIO_ACCESS_HTIMER,
    PIO_ACCESS_VCPU, PIO_ACCESS_NONE, PIO_ACCESS_CLASSES
};

/*
 * Entry contexts, all holding the BQL: executing CPU, vCPU thread outside
 * execution, any other thread, and the VM stopping.
 */
enum { PIO_CTX_CPU, PIO_CTX_VCPU, PIO_CTX_HOST, PIO_CTX_STOP, PIO_CTX_COUNT };

/* Horizon rules compared at every checked entry. */
enum { PIO_RULE_LE_NOW, PIO_RULE_LT_NOW, PIO_RULE_LE_NOW_INSN, PIO_RULES };

/* Why a predicted span ends. */
enum {
    PIO_END_EFFECT, PIO_END_STALL, PIO_END_CAP, PIO_END_DEADLINE,
    PIO_END_UNREPRESENTABLE, PIO_ENDS
};

/* Guards that keep the reference schedule. */
enum {
    PIO_GUARD_PROFILE, PIO_GUARD_ICOUNT, PIO_GUARD_PEER, PIO_GUARDS
};

typedef struct RP2350PIOHorizonStats {
    uint64_t checks, match[PIO_RULES], ok, late, early, discriminating;
    /* Checks where a deferred deadline equals now, or now - instruction. */
    uint64_t eq_now, eq_insn;
} RP2350PIOHorizonStats;

typedef struct RP2350PIOCoalesceStats {
    uint64_t ticks, opens, open_ends[PIO_ENDS], guard_fail[PIO_GUARDS];
    uint64_t deferred_ok, spans_completed, spans_closed;
    uint64_t end_effect_silent, end_stall_running;
    uint64_t false_silent, false_continue, overrun;
    uint64_t entries[PIO_ENTRY_KINDS], entry_in_deferred;
    uint64_t fire_in_span, noio, nobql_spans;
    uint64_t scratch_cycles, scratch_ns;
    uint64_t peer[4];
    RP2350PIOHorizonStats horizon[PIO_CTX_COUNT][2];
    uint64_t span_hist[18];
    uint64_t epoch_changed, errors_logged;
    /* Skip mode: fabric timer callbacks, all cycles run, and how spans end. */
    uint64_t callbacks, cycles_run, skip_armed, skip_fired, catchup_cycles;
    /* Lookahead: cycles skipped predicting and catching up, and replayed. */
    uint64_t predict_skipped, catchup_skipped, checked_cycles;
    uint64_t skip_closed[PIO_CTX_COUNT][2];
    /*
     * Device accesses while the VM runs, by origin and whether a span was
     * open; accesses while stopped; observer drains and the cycles they ran.
     */
    uint64_t access[PIO_ACCESS_CLASSES][2], access_stopped;
    uint64_t drains, drain_cycles;
    uint64_t stops_in_span;
    /* Host accesses and entries during a span; skip stops at the first. */
    uint64_t host_refusals;
} RP2350PIOCoalesceStats;

typedef struct RP2350PIOSpan {
    bool open;
    uint8_t end;
    uint64_t base, n; /* Cycles base+1..base+n-1 deferred, base+n armed. */
    int64_t epoch, bias;
    uint64_t nobql; /* No-BQL event count when the span opened. */
    uint64_t done;  /* Skip: last cycle run on the real state. */
    uint32_t phase;
} RP2350PIOSpan;

/* Machine-supplied power state of every CPU other than core 0. */
enum {
    PIO_PEER_OFF,        /* Powered off with no pending transition. */
    PIO_PEER_PENDING,    /* Off, but release, reset or work is queued. */
    PIO_PEER_HALTED,     /* Powered and halted; SEV can wake it. */
    PIO_PEER_RUNNABLE,
};
typedef unsigned (*RP2350PIOPeerState)(void *opaque);

/*
 * Every entry into the fabric from outside it, including the machine's PSM
 * transitions, calls this first.
 */
void rp2350_pio_coalesce_enter(RP2350PIOFabric *fabric, unsigned kind);
void rp2350_pio_set_peer_state(RP2350PIOFabric *fabric,
                               RP2350PIOPeerState peer, void *opaque);

struct RP2350PIOFabric {
    DeviceState parent_obj;
    RP2350PIO pio[3];
    Clock *clk_sys;
    Clock *clk_pio[3];
    QEMUTimer *timer;
    int64_t clock_epoch_ns;
    uint64_t clock_cycles;
    uint32_t clock_phase;
    /* Edges per timer callback while work remains; 1 is cycle-exact. */
    uint32_t burst_cycles;
    /*
     * Inside a burst, advance edges on which nothing is observable in one
     * step (pio_skip). Auto enables it with bursts, so accurate without
     * coalescing stays the reference the fast path is checked against. The
     * lookahead modes use the same step whatever this says.
     */
    OnOffAuto idle_skip;
    /*
     * After skip attempts keep failing or gaining little, run some cycles
     * without trying (pio_backoff_try). Lookahead always does; this opts the
     * burst fast path in. It changes host work only.
     */
    bool skip_backoff;
    uint32_t skip_misses, skip_hold;
    bool in_tick;
    /* Fast profile: fast-forward a qualified serial loop to its sink. */
    bool serial_fast_forward;
    const RP2350PIOSerialSink *serial_ops;
    void *serial_opaque;
    unsigned serial_clock, serial_data;
    uint64_t serial_bits;
    /* Opt-in coalescing; see PIO_COALESCE_*. Startup-only. */
    uint8_t coalesce;
    uint32_t coalesce_cap;
    uint32_t coalesce_mutant; /* Test-only oracle sensitivity checks. */
    RP2350PIOPeerState peer_state;
    void *peer_opaque;
    bool scratch;       /* This copy only predicts; it never calls out. */
    bool catchup;       /* Skip: running deferred cycles that must be silent. */
    uint8_t effects;    /* Outside effects of the current edge. */
    uint64_t tick_cycle;
    RP2350PIOFabric *predictor, *checker;
    RP2350PIOSpan span;
    RP2350PIOCoalesceStats stats;
    Notifier coalesce_exit;
};

#endif
