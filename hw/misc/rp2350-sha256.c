/*
 * RP2350 SHA-256 programmed-I/O subset.
 * Contract: RP2350 datasheet release 8, section 12.13; FIPS 180-4, 6.2.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/host-utils.h"
#include "hw/core/sysbus.h"
#include "hw/core/resettable.h"
#include "hw/core/qdev-clock.h"

#define TYPE_RP2350_SHA256 "rp2350-sha256"
OBJECT_DECLARE_SIMPLE_TYPE(RP2350SHA256, RP2350_SHA256)

struct RP2350SHA256 {
    SysBusDevice parent;
    MemoryRegion mmio;
    Clock *clk;
    QEMUTimer *timer;
    uint32_t csr, sum[8], block[16], partial;
    unsigned words, bytes, width;
    uint64_t remaining; /* Q32 cycles in the existing 57-cycle model. */
    int64_t last_ns;
    bool held;
};

/* FIPS 180-4 section 4.2.2 constants, not a host padded-final hash API. */
static const uint32_t k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
    0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
    0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static void sha_complete(void *opaque)
{
    RP2350SHA256 *s = opaque;
    uint32_t w[64], v[8];
    unsigned i;

    s->remaining = 0;
    memcpy(w, s->block, sizeof(s->block));
    memcpy(v, s->sum, sizeof(v));
    for (i = 16; i < 64; i++) {
        uint32_t x = w[i - 15], y = w[i - 2];
        uint32_t a = ror32(x, 7) ^ ror32(x, 18) ^ (x >> 3);
        uint32_t b = ror32(y, 17) ^ ror32(y, 19) ^ (y >> 10);

        w[i] = w[i - 16] + a + w[i - 7] + b;
    }
    for (i = 0; i < 64; i++) {
        uint32_t a = ror32(v[0], 2) ^ ror32(v[0], 13) ^ ror32(v[0], 22);
        uint32_t b = ror32(v[4], 6) ^ ror32(v[4], 11) ^ ror32(v[4], 25);
        uint32_t t1 = v[7] + b + ((v[4] & v[5]) ^ (~v[4] & v[6])) +
                      k[i] + w[i];
        uint32_t t2 = a + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));

        memmove(&v[1], &v[0], 7 * sizeof(v[0]));
        v[4] += t1;
        v[0] = t1 + t2;
    }
    for (i = 0; i < 8; i++) {
        s->sum[i] += v[i];
    }
    s->words = s->bytes = s->width = 0;
    s->csr |= 6; /* WDATA_RDY and SUM_VLD */
}

static void sha_schedule(RP2350SHA256 *s)
{
    uint64_t lo, hi;

    timer_del(s->timer);
    s->last_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (s->remaining && clock_is_enabled(s->clk)) {
        /* Q32 cycles times Q32 ns/cycle: ceil the Q64 product to ns. */
        mulu64(&lo, &hi, s->remaining, clock_get(s->clk));
        timer_mod(s->timer, s->last_ns + hi + (lo != 0));
    }
}

static void sha_clock(void *opaque, ClockEvent event)
{
    RP2350SHA256 *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (event == ClockPreUpdate && s->remaining && clock_is_enabled(s->clk)) {
        if (timer_expire_time_ns(s->timer) <= now) {
            timer_del(s->timer);
            sha_complete(s);
        } else {
            /* Account elapsed work using the OLD period. The pending deadline
             * bounds this quotient below remaining (at most57 Q32 cycles). */
            uint64_t lo = 0, hi = now - s->last_ns;

            divu128(&lo, &hi, clock_get(s->clk));
            s->remaining -= MIN(lo, s->remaining);
        }
    } else if (event == ClockUpdate) {
        sha_schedule(s);
    }
}

static void sha_start(RP2350SHA256 *s)
{
    static const uint32_t iv[8] = {
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
    };

    timer_del(s->timer);
    s->remaining = 0;
    memcpy(s->sum, iv, sizeof(iv));
    s->words = s->bytes = s->width = s->partial = 0;
    s->csr |= 6;
}

static void sha_reset(Object *obj, ResetType type)
{
    RP2350SHA256 *s = RP2350_SHA256(obj);

    timer_del(s->timer);
    s->remaining = 0;
    s->csr = 0x1206;
    memset(s->sum, 0, sizeof(s->sum));
    memset(s->block, 0, sizeof(s->block));
    s->words = s->bytes = s->width = s->partial = 0;
}

static void sha_reset_input(void *opaque, int n, int level)
{
    RP2350SHA256 *s = opaque;

    if (level) {
        sha_reset(OBJECT(s), RESET_TYPE_COLD);
    }
    s->held = level;
}

static MemTxResult sha_read(void *opaque, hwaddr offset, uint64_t *data,
                           unsigned size, MemTxAttrs attrs)
{
    RP2350SHA256 *s = opaque;

    if (s->held || size != 4) {
        return MEMTX_ACCESS_ERROR;
    }
    if (offset == 0) {
        *data = s->csr;
    } else if (offset >= 8 && offset <= 0x24) {
        /* Previous complete chaining state while SUM_VLD=0 is undefined. */
        *data = s->sum[(offset - 8) / 4];
    } else {
        return MEMTX_DECODE_ERROR;
    }
    return MEMTX_OK;
}

static MemTxResult sha_write(void *opaque, hwaddr offset, uint64_t data,
                            unsigned size, MemTxAttrs attrs)
{
    RP2350SHA256 *s = opaque;

    if (s->held) {
        return MEMTX_ACCESS_ERROR;
    }
    if (offset == 0 && size == 4) {
        s->csr = (s->csr & ~0x1300) | (data & 0x1300);
        s->csr &= ~(data & 0x10); /* ERR_WDATA_NOT_RDY is W1C. */
        if (data & 1) {
            sha_start(s);
        }
    } else if (offset == 4) {
        if (!(s->csr & 2)) {
            s->csr |= 0x10;
            return MEMTX_OK; /* Discard a write while the core is busy. */
        }
        if (s->width && s->width != size && s->bytes) {
            /*
             * Mixed widths within one word are outside this subset. At a
             * word boundary they are not: the A4 ROM's sb_sha256_finish
             * writes the padding as bytes, then the length as words.
             */
            return MEMTX_DECODE_ERROR;
        }
        s->width = size;
        s->csr &= ~4u;
        s->partial |= (uint32_t)data << (s->bytes * 8);
        s->bytes += size;
        if (s->bytes == 4) {
            s->block[s->words++] = s->csr & 0x1000 ?
                                   bswap32(s->partial) : s->partial;
            s->partial = s->bytes = 0;
            if (s->words == 16) {
                s->csr &= ~2u;
                s->remaining = 57ull << 32;
                sha_schedule(s);
            }
        }
    } else if (offset >= 8 && offset <= 0x24 && size == 4) {
        return MEMTX_OK; /* Read-only SUM registers. */
    } else {
        qemu_log_mask(LOG_UNIMP, "rp2350-sha256: unsupported write at 0x%"
                      HWADDR_PRIx "\n", offset);
        return MEMTX_DECODE_ERROR;
    }
    return MEMTX_OK;
}

static const MemoryRegionOps sha_ops = {
    .read_with_attrs = sha_read,
    .write_with_attrs = sha_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void sha_init(Object *obj)
{
    RP2350SHA256 *s = RP2350_SHA256(obj);

    s->held = true;
    s->clk = qdev_init_clock_in(DEVICE(s), "clk", sha_clock, s,
                               ClockPreUpdate | ClockUpdate);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sha_complete, s);
    qdev_init_gpio_in_named(DEVICE(s), sha_reset_input, "reset", 1);
    memory_region_init_io(&s->mmio, obj, &sha_ops, s, TYPE_RP2350_SHA256, 0x4000);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void sha_finalize(Object *obj)
{
    timer_free(RP2350_SHA256(obj)->timer);
}

static void sha_class_init(ObjectClass *oc, const void *data)
{
    RESETTABLE_CLASS(oc)->phases.hold = sha_reset;
}

static const TypeInfo sha_info = {
    .name = TYPE_RP2350_SHA256,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(RP2350SHA256),
    .instance_init = sha_init,
    .instance_finalize = sha_finalize,
    .class_init = sha_class_init,
};

static void sha_register_types(void)
{
    type_register_static(&sha_info);
}

type_init(sha_register_types)
