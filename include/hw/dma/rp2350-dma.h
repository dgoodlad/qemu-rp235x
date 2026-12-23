/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_DMA_RP2350_DMA_H
#define HW_DMA_RP2350_DMA_H

#include "hw/core/qdev.h"
#include "exec/memattrs.h"

/* Synchronized exclusive ordinary aligned32 RX/TX only. All callbacks run
 * under BQL. Binding/reconcile callbacks must not synchronously offer.
 * Producer owns available/offered/issued; DMA alone owns channel credits.
 * No callback supplies transfer data or substitutes for checked MMIO. */
typedef struct RP2350DMARequestOps {
    void (*bind)(void *opaque, int channel, uint64_t generation);
    bool (*issue)(void *opaque, uint64_t generation, uint64_t token,
                  MemTxAttrs attrs);
    void (*end_issue)(void *opaque, uint64_t generation, uint64_t token);
    /* Success retires unspent offers after canonical DBG_CTDREQ clear.
     * False must not mutate producer state. Issued reservations survive. */
    bool (*reconcile)(void *opaque, uint64_t generation,
                      unsigned outstanding_issued);
    void (*reset)(void *opaque, uint64_t old_generation, bool outstanding);
} RP2350DMARequestOps;

/* Board-time registration; source0..23, one producer and selected channel.
 * Starts disconnected until set_access; registration/binding create no credit.
 * The ops/opaque outlive DMA. */
bool rp2350_dma_register_request(DeviceState *dev, unsigned source,
                                 uint32_t fifo_address, bool tx,
                                 const RP2350DMARequestOps *ops, void *opaque);
/* Board-owned live peripheral policy. Disconnect requests below the least
 * effective SP/SU/NSP/NSU level, independently of checked MMIO admission.
 * Does not clear credits, settle issues or change binding/generation. */
void rp2350_dma_request_set_access(DeviceState *dev, unsigned source,
                                  uint8_t access);
bool rp2350_dma_request_offer(DeviceState *dev, unsigned source,
                              uint64_t generation);
/* Called by the producer ONLY after the real admitted RX pop/TX push.
 * Returns false for stale, unreserved, duplicate or wrong-context access;
 * the producer must exclude such access in this exclusive profile before
 * consuming. This notification itself never pops/pushes or completes DMA. */
bool rp2350_dma_request_access(DeviceState *dev, unsigned source,
                               uint64_t generation, uint64_t token,
                               MemTxAttrs attrs);
/* Flush/mode/producer reset invalidation never clears channel credits.
 * Outstanding-entitlement invalidation blocks this unsupported lifecycle. */
void rp2350_dma_request_invalidated(DeviceState *dev, unsigned source,
                                   uint64_t generation);

/* Only after resetting DMA together with all its DREQ producers. */
void rp2350_dma_retire_dreq(DeviceState *dev);

#endif
